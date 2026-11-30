// SPDX-License-Identifier: GPL-2.0-or-later
// PianoIR: piano's IR transmitter (QUP2 serial engine 7 "SE15", spi@89c000; the LED is GPIO29/MOSI, active high) for macOS 27,
// native at EL1. Design and the tablet checklist: docs/drivers/ir.md. Facts and sources: IrBus.h; the waveform: IrWave.h.
//   piano-ir=1  the only level (a bigger one clamps to 1 with a note): a survey of the pins, the votes and the five QUP2 wrapper
//               branches, the s7 RCG and its DFS table, SE15's registers once clocked and the SMMU entry of stream 0x423; then
//               the transmitter: the votes under PianoA830's lock word (tag "IR01") - the owner's power policy is
//               nothing-stays-on, so every send takes the votes and the branch polling around itself and gives the votes back
//               when it finishes, and bring-up leaves nothing on either - the s7 RCG programmed to XO 19.2 MHz (no divider),
//               GENI init in FIFO PIO always (the transmit mode, irUseFifo in IrBus.h: no SE-internal DMA master and no SMMU
//               bypass - IF_DISABLE is logged and does not switch modes; Linux's/Android's own GPI DMA on stream 0x423
//               translated stays a later gate; host-checks/20261201-pianoir/TX-RESET.md), the 1.92 MS/s clock pick, the pins
//               handed to the engine and put back to the DT's idle state (MOSI a GPIO output driven low: the IR-off state).
//   piano-ir=0: the kext is inert - probe() declines, no MMIO map, no thread.
//   piano-ir-gpi: the GPI-DMA lane's opt-in, DEFAULT OFF (absent or 0, and only an explicit 1 enables): a FIFO-
//               disabled engine (IF_DISABLE=1, pad2's SE15) then stays on the proven survey-only refusal shape -
//               the pad2 early-death (C175-EARLY-DEATH-RCA 2026-12-02: gpiUp's first write into the gpi window,
//               PA 0x817010, reset the SoC) must be unreachable by default; an opted-in bring-up additionally
//               refuses a window whose GSI_HW_PARAM_0 reads 0 (orphaned/clamped) before any store.
// Sends: ONE IOUserClient method, selector 0 (PianoIrUc.h, PianoIrMsg.h): a durations list with carrier and duty; the kext checks
// it (IrValidate.h), synthesizes the waveform (IrWave.h) and splits it into back-to-back segments when it is longer than one
// 32768-byte segment (the documented deviation from Linux, which refuses instead), capped at kMaxSegments = 8 segments
// (-EINVAL beyond). One send at a time: a second caller waiting longer than 50 ms gets -EBUSY (try-lock, documented). The pins
// go to the engine for the send and back to the idle state after it, always; the votes are taken at the start of the send
// (with the branch polling and the s7 RCG re-program) and released at its end, on every exit, so nothing stays on between
// sends; on an engine error the segment's snap registers are logged and the send stops. machdep.piano_ir_state (a runtime
// OID, never a static SYSCTL_* macro) is the level, readiness and the send statistics.
// Documented deviations: the transmit result crosses as data (out.err, errno-style) and not as an IOReturn; a send is never
// aborted by a system signal (a sleep waits for the wire; the kOff power state parks MOSI after the in-flight send restores
// the idle pins).
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOLocks.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <PianoPowerContract.h>
#include "IrBus.h"
#include "GpiDma.h"
#include "IrWave.h"
#include "IrValidate.h"
#include "PianoIrMsg.h"
#include "SmmuStream.h"

extern "C" {
#include "GeniSpi.h"
}

using namespace pianoir;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_ir_stage = 0;
// PianoA830's lock word of the GCC branch vote registers; PianoA830 links first and is a library of PianoIR.json.
extern volatile uint32_t sm8750_gcc_vote_owner;
}

class PianoIR;   // defined below; the sysctl and the user client reference it

namespace {

struct Args {
  uint32_t level;
  uint64_t rawLevel;
  uint64_t gpiRaw;   // piano-ir-gpi as passed (0 when absent)
  bool gpi;          // the GPI-DMA opt-in: ONLY an explicit piano-ir-gpi=1 (default off, C175-EARLY-DEATH-RCA §7)
};
Args gArgs;
PianoIR *gService = nullptr;
struct sysctl_oid gOidPianoIr;
int sysctlPianoIrState(struct sysctl_oid *, void *, int, struct sysctl_req *);   // defined after the service class

void readArgs()
{
  uint64_t level = 0;
  if (!PE_parse_boot_argn("piano-ir", &level, sizeof level)) level = 2;
  uint64_t gpi = 0;
  if (!PE_parse_boot_argn("piano-ir-gpi", &gpi, sizeof gpi)) gpi = 0;
  gArgs.rawLevel = level;
  gArgs.gpiRaw = gpi;
  gArgs.gpi = gpi == 1;   // ONLY an explicit 1 opts in (absent, 0 and any other value keep the lane off)
  gArgs.level = irGateOpen(level) ? irLevelClamped(level) : 0u;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoIR: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_ir_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Builds a log list piecewise (PianoTouch's append).
void append(char *line, size_t size, size_t &used, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void append(char *line, size_t size, size_t &used, const char *fmt, ...)
{
  va_list ap;
  va_start(ap, fmt);
  const int n = vsnprintf(line + used, size - used, fmt, ap);
  va_end(ap);
  if (n > 0) used += size_t(n);
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

// Explicit ldr/str, as PianoTouch does: every store from a general register (Qualcomm's trapped SMMU registers need that).
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// The GPI DMA block's cache maintenance (kernel only; the host builds of this TU never reach the code path and the
// instruction is kept out of them). Write back and drop every line after the one-time zeroing: the CPU works through
// the write-combine mapping from then on, the engine reads the physical addresses (PianoDwc3's dmaAlloc pattern).
#ifdef PIANO_KEXT_NAME
void dmaCacheClean(uint8_t *p, uint64_t bytes)
{
  for (uint64_t off = 0; off < bytes; off += 64) __asm__ volatile("dc civac, %0" ::"r"(p + off) : "memory");
  dsb();
}
#else
inline void dmaCacheClean(uint8_t *, uint64_t) {}
#endif

struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
bool mapRegion(Region &r, uint64_t pa, uint64_t bytes)
{
  if (r.va) return true;
  const uint64_t base = pa & ~0xfffull, length = ((pa + bytes + 0xfff) & ~0xfffull) - base;
  IODeviceMemory *m = IODeviceMemory::withRange(base, length);
  r.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  r.va = r.map ? uintptr_t(r.map->getVirtualAddress()) + uintptr_t(pa - base) : 0;
  return r.va != 0;
}
void unmapRegion(Region &r)
{
  if (r.map) r.map->release();
  r = {};
}

// ------------------------------------------------------------------------------------------------------------- the pins (TLMM)
// Pin n at kTlmm + n * kTlmmStride: CTL (pull 1:0, function 5:2, drive 8:6, output enable 9, eGPIO present 11 / ours 12) and
// IO (bit 0 the pad's level, bit 1 the output latch), the layout PianoTouch.cpp's pinCfg uses.
struct Pin {
  const char *name;
  Region page;
  uint32_t ctl, io;   // as found
};
Pin gPin[kPins] = {{"MISO", {}, 0, 0}, {"MOSI", {}, 0, 0}, {"CLK", {}, 0, 0}, {"CS", {}, 0, 0}};
uintptr_t pinVa(unsigned p) { return gPin[p].page.va; }
// pinsIdle() writes through all four pin pages: only when every one of them is mapped (GCC can map while the TLMM pages
// did not, and the thread's teardown unmaps the pages again: a guard on gGcc alone would write through a null VA).
bool pinsMapped()
{
  for (unsigned p = 0; p < kPins; ++p)
    if (!gPin[p].page.va) return false;
  return true;
}
uint32_t pinCfgFound(unsigned p, uint32_t function, uint32_t drive, uint32_t pull, bool output)
{
  return pinCfg(gPin[p].ctl, function, drive, pull, output);   // IrBus.h's formula, on the ctl as found
}
void setCtl(unsigned p, uint32_t v)
{
  wr32(pinVa(p) + kCtl, v);
  dsb();
}

Region gGcc, gSe, gQup, gSmmu;
uint32_t gcc(uint32_t off) { return rd32(gGcc.va + off); }

// The engine's register callbacks. The FIFO path spins every poll (the FIFO needs each refill), so poll_limit is
// microseconds (irFifoPollLimitUs, IrValidate.h): twice the segment's wire time, plus a margin - never a hang.
uint32_t seRd(void *ctx, uint32_t reg) { return rd32(static_cast<Region *>(ctx)->va + reg); }
void seWr(void *ctx, uint32_t reg, uint32_t v)
{
  wr32(static_cast<Region *>(ctx)->va + reg, v);
  dsb();
}
void seDelay(void *, unsigned us) { IODelay(us); }
uint32_t smmuRead(uint32_t off) { return rd32(gSmmu.va + off); }
void smmuWrite(uint32_t off, uint32_t v) { wr32(gSmmu.va + off, v); dsb(); }

// -------------------------------------------------------------------------------------------------------------- the engine
struct geni_spi gSpi;
uint32_t gSourceHz = 0;                     // the s7 RCG's output (what the GENI engine divides; no further divider on s7)
void *gFifoStaging = nullptr;               // FIFO mode's segment staging (kMaxSegmentBytes)
uint32_t gSynthWords[kMaxSegmentBytes / 4u];   // irSynthSegment's word scratch (under gLock)
IrStream gStream;                              // irStreamBuild's scratch (4124 B, kept off the 16 KiB kernel stack; under gLock)

// The engine is not running a command (M_ACTIVE clear), within 2 ms.
bool engineIdle()
{
  for (unsigned n = 0; n < 2000; ++n) {
    if (!(seRd(&gSe, SE_GENI_STATUS) & GENI_STATUS_M_ACTIVE)) return true;
    IODelay(1);
  }
  return false;
}

// The bounded wait per segment: irFifoPollLimitUs (IrValidate.h). The wire is 8-bit words at kSampleHz.

// ------------------------------------------------------------------------------------------------------- the votes and clocks
struct GccVoteResult {
  uint32_t before, after, waits;
  bool needed, locked;
};
// The QUP2 wrapper + s7 votes under PianoA830's lock word (tag "IR01"): take the lock with an ACQUIRE compare-exchange, add the
// votes, free the lock with a RELEASE compare-exchange. Votes already set by another driver stay as they are; ours are added
// on top of them. The owner's power policy is nothing-stays-on: releaseVotes() gives them back when the send is done (the
// next send re-votes here and re-polls the branches, which are off again after the release). PianoIR owns ONLY kOwnVoteBits
// (the s7 bit): the four wrapper bits are the other owners' and are never added here - geniClocks's poll refuses when one
// of THEM drops a bit, PianoIR forces nobody else's clock.
GccVoteResult voteS7Clocks()
{
  GccVoteResult r = {0, 0, 0, (gcc(kGccVote) & kOwnVoteBits) != kOwnVoteBits, false};
  for (; r.needed && r.waits < 5000 && !r.locked; ++r.waits) {
    uint32_t expected = 0;
    r.locked = __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccVoteTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    if (!r.locked) IODelay(10);
  }
  r.before = gcc(kGccVote);
  if (r.locked && (r.before & kOwnVoteBits) != kOwnVoteBits) {
    wr32(gGcc.va + kGccVote, r.before | kOwnVoteBits);
    dsb();
  }
  r.after = gcc(kGccVote);
  if (r.needed && r.locked) {
    uint32_t expected = kGccVoteTag;
    __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  return r;
}

// Give our own vote back (the owner's nothing-stays-on policy): the same lock word as the vote-set path (tag IR01).
// If the lock cannot be taken within ~50 ms the clear is done without the lock anyway (documented: a concurrent
// adder re-reads the word after its own wait and re-adds what it needs; the read-back is what the next vote sees).
// ONLY kOwnVoteBits (the s7 bit) goes - the four wrapper bits belong to their owners (PianoBluetooth's SE6 UART
// holds them for its whole session): clearing them stole the QUP2 votes at bring-up (run-c173dp-1652, console
// `votes 00f3009f -> 00f10090`), killed BT's engine mid-stream and left the wrapper one gated-bring-up away from
// the port jam that froze the machine (ANALYSIS-4). The old "all five bits go" note was the defect, not the policy.
void releaseVotes()
{
  bool locked = false;
  unsigned waits = 0;
  for (; waits < 5000 && !locked; ++waits) {
    uint32_t expected = 0;
    locked = __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, kGccVoteTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
    if (!locked) IODelay(10);
  }
  if (!locked) note("votes: the lock is held elsewhere after %u waits: clearing without the lock", waits);
  const uint32_t before = gcc(kGccVote);
  if (before & kOwnVoteBits) {
    wr32(gGcc.va + kGccVote, before & ~kOwnVoteBits);
    dsb();
  }
  const uint32_t after = gcc(kGccVote);
  if (locked) {
    uint32_t expected = kGccVoteTag;
    __atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
  }
  note("votes %08x -> %08x (released %s, %u waits)", before, after, locked ? "under the lock" : "without the lock", waits);
}

// The votes, then every branch polled (the clock tree can take tens of us to come up after a vote).
bool geniClocks()
{
  // Our votes even when the clocks already run (on someone else's vote they could stop later and stall the next SE access).
  const GccVoteResult r = voteS7Clocks();
  char line[200];
  size_t used = 0;
  bool on = true;
  for (const Branch &b : kBranches) {
    uint32_t v = 0;
    for (unsigned n = 0; n < 200; ++n) {
      v = gcc(b.cbcr);
      if (branchOn(v)) break;
      IODelay(10);
    }
    on = on && branchOn(v);
    append(line, sizeof line, used, "%s%s %08x", used ? ", " : "", b.name, v);
  }
  note("geni: votes %08x -> %08x (%s, %u lock waits); branches %s: %s", r.before, r.after,
       !r.needed ? "already set" : r.locked ? "set under the lock" : "lock held elsewhere", r.waits, on ? "on" : "NOT all on", line);
  // The four wrapper bits are the owners' (they were set before PianoIR ever ran: `votes as found 00f1009f`):
  // all five must read set for the branches to be trusted - if an owner dropped one, the send refuses (-EIO,
  // the state string names the word) and PianoIR forces nobody else's clock. PianoIR sets/clears only
  // kOwnVoteBits around it.
  return on && (r.after & kVoteBits) == kVoteBits;
}

// The s7 RCG programmed to XO 19.2 MHz, no divider, no M/N (the task-specified program path). With DFS on, performance level 0
// is what GENI's CLK_SEL 0 gets, so the DFS level-0 registers are programmed the same way (its UPDATE is bit 0 of CMD_RCGR too).
uint32_t programS7Clock()
{
  wr32(gGcc.va + kS7Rcg + kRcgCfg, 0);
  wr32(gGcc.va + kS7Rcg + kRcgM, 0);
  wr32(gGcc.va + kS7Rcg + kRcgN, 0);
  wr32(gGcc.va + kS7Rcg + kRcgDfsCfg, 0);
  wr32(gGcc.va + kS7Rcg + kRcgDfsM, 0);
  wr32(gGcc.va + kS7Rcg + kRcgDfsN, 0);
  dsb();
  wr32(gGcc.va + kS7Rcg, gcc(kS7Rcg) | kRcgUpdate);
  dsb();
  bool updated = false;
  for (unsigned n = 0; n < 2000; ++n) {
    if (!(gcc(kS7Rcg) & kRcgUpdate)) { updated = true; break; }
    IODelay(10);
  }
  const IrClock c = irClock([](uint32_t off) { return gcc(off); });
  note("clock: s7 rcg programmed to XO 19.2 MHz (DFS %s, UPDATE %s): cmd %08x cfg %08x m %08x n %08x -> %u Hz at CLK_SEL 0",
       c.dfs & 1u ? "on" : "off", updated ? "cleared" : "STUCK", c.cmd, c.cfg, c.m, c.n, c.sourceHz);
  return c.sourceHz;
}

// The pins to the engine: function 1 (qup2_se7), 6 mA, no bias, as the DT's qup-spi7 states.
void pinsToEngine()
{
  for (unsigned p = 0; p < kPins; ++p) setCtl(p, pinCfgFound(p, kFunctionQup, kDrive6mA, kNoPull, false));
  note("geni: pins qup2_se7: gpio28 %08x gpio29 %08x gpio30 %08x gpio31 %08x", rd32(pinVa(kMiso)), rd32(pinVa(kMosi)),
       rd32(pinVa(kClk)), rd32(pinVa(kCs)));
}

// The DT's idle state: gpio28/30/31 plain GPIO inputs at 2 mA bias-disable; gpio29 (the LED) a GPIO output driven low - the
// IR-off state. The latch is written low first, then the output enable (so the pad never glows on the way).
void pinsIdle()
{
  setCtl(kMiso, pinCfgFound(kMiso, kFunctionGpio, kDrive2mA, kNoPull, false));
  setCtl(kClk, pinCfgFound(kClk, kFunctionGpio, kDrive2mA, kNoPull, false));
  setCtl(kCs, pinCfgFound(kCs, kFunctionGpio, kDrive2mA, kNoPull, false));
  wr32(pinVa(kMosi) + kIo, 0);
  dsb();
  setCtl(kMosi, pinCfgFound(kMosi, kFunctionGpio, kDrive2mA, kNoPull, true));
  dsb();
  const uint32_t ctl = rd32(pinVa(kMosi) + kCtl), io = rd32(pinVa(kMosi) + kIo);
  note("pins idle: gpio28 %08x gpio29 %08x io %08x (%s) gpio30 %08x gpio31 %08x", rd32(pinVa(kMiso)), ctl, io,
       mosiDark(ctl, io) ? "dark: GPIO output, driven low" : "NOT dark", rd32(pinVa(kClk)), rd32(pinVa(kCs)));
}

void surveyPins()
{
  for (unsigned p = 0; p < kPins; ++p) {
    gPin[p].ctl = rd32(pinVa(p) + kCtl);
    gPin[p].io = rd32(pinVa(p) + kIo);
  }
  note("pins as found: gpio28 %08x io %08x (function %u, %u mA%s) gpio29 %08x io %08x (function %u, %u mA%s%s) gpio30 %08x io %08x "
       "(function %u, %u mA%s) gpio31 %08x io %08x (function %u, %u mA%s)",
       gPin[kMiso].ctl, gPin[kMiso].io, pinFunction(gPin[kMiso].ctl), pinDriveMa(gPin[kMiso].ctl),
       pinOutput(gPin[kMiso].ctl) ? ", output" : "",
       gPin[kMosi].ctl, gPin[kMosi].io, pinFunction(gPin[kMosi].ctl), pinDriveMa(gPin[kMosi].ctl),
       pinOutput(gPin[kMosi].ctl) ? ", output" : "", mosiDark(gPin[kMosi].ctl, gPin[kMosi].io) ? ", dark (the IR-off state)" : "",
       gPin[kClk].ctl, gPin[kClk].io, pinFunction(gPin[kClk].ctl), pinDriveMa(gPin[kClk].ctl),
       pinOutput(gPin[kClk].ctl) ? ", output" : "",
       gPin[kCs].ctl, gPin[kCs].io, pinFunction(gPin[kCs].ctl), pinDriveMa(gPin[kCs].ctl),
       pinOutput(gPin[kCs].ctl) ? ", output" : "");
}

// Read-only survey of stream 0x423's SMMU entry (the bring-up log keeps it). PianoIR writes no SMMU entry: the
// translated stream is Linux's GPI-DMA path, not ours (irUseFifo; TX-RESET 2026-12-01).
void surveySmmu()
{
  if (!mapRegion(gSmmu, kSmmu, kSmmuBytes)) {
    note("smmu: cannot map %#llx", (unsigned long long)kSmmu);
    return;
  }
  const pianousb::SmmuPlan p = pianousb::planSmmuStream(kQup2Stream, kSmmuBytes, smmuRead);
  note("smmu: stream %#x (read only): groups %u banks %u pages %u; %s slot %u (smr %08x s2cr %08x; bank sctlr %08x cbar %08x cba2r %08x) -> %s bank %u%s%s",
       kQup2Stream, p.groups, p.banks, p.pages, p.reuse ? "existing entry" : "free", p.slot, p.smr, p.s2cr, p.sctlr, p.cbar,
       p.cba2r, p.keep ? "keep" : "bypass", p.bank, p.error ? ": " : "", p.error ? p.error : "");
}

// ------------------------------------------------------------------------------------------------------------ the GPI DMA lane
// SE15's FIFO interface is firmware-disabled (IF_DISABLE=1): the firmware serves only GPI DMA, QUP2's own DMA engine
// (gpi_dma2, IrBus.h kGpi2; host-checks/20261201-pianoir/ANALYSIS-GPI.md 2026-12-01). gpiUp() is the §7 bring-up: survey
// the GPII states (read only - the survey-only refusal stays unless every read-back is green), bypass the engine's fetch
// stream 0x436 (the board-proven SmmuStream pattern; 0x423 stays read only), allocate the uncached rings + staging,
// allocate and start the event and TX channels with a read-back after each step, then the SE-side GPI switch.
// gpiTransmit() is the per-send §7 steps 8-11; gpiDown() the teardown. IOLog-at-once breadcrumbs land BEFORE every risky
// register access (the ANALYSIS-3 §6 discipline), and the doorbell convention is one 32-bit store (gpi.c:717-735).
Region gGpi;
uintptr_t gGpiBase;                     // the register block top: gGpi.va - kGpiEeOffset (every access >= +0x20000)
bool gGpiUp = false;                    // channels allocated, SE in GPI mode; the send gate for IF_DISABLE=1 engines
uint32_t gGpii = ~0u;                   // the claimed GPII (only while gGpiUp)
IOBufferMemoryDescriptor *gGpiBlock = nullptr;
IOMemoryMap *gGpiBlockMap = nullptr;
uint8_t *gGpiVa = nullptr;              // rings + staging through the write-combine mapping
uint64_t gGpiPa = 0;                    // the block's physical base: the DMA address under the bypass
uint64_t gEvPa, gChPa, gStagePa;        // the carved ring/staging physical bases
uint32_t gEvCons, gEvRecycle, gChRp, gChWp;   // the event consume/recycle cursors and the CH ring RP/WP, as offsets
char gGpiWhy[160] = "";                 // why gpiUp() refused (the state line carries it)
constexpr uint64_t kGpiBlockBytes = uint64_t(pianogpi::kEvRingBytes) + pianogpi::kChRingBytes + kMaxSegmentBytes;
constexpr pianogpi::SpiTxCfg kGpiTx;    // 8-bit words (4), div 10, src 0, cs 0, no frag: the §5 TRE values

uint32_t gpiRd(uint32_t off) { return rd32(gGpiBase + off); }
void gpiWr(uint32_t off, uint32_t v) { wr32(gGpiBase + off, v); dsb(); }

// Bounded poll in IODelay(10) steps (gLock is a plain mutex, never a masked interrupt - the FIFO path polls the same way).
template <class F>
bool gpiPoll(F &&f, uint32_t limitUs)
{
  for (uint32_t waited = 0; waited <= limitUs; waited += 10) {
    if (f()) return true;
    IODelay(10);
  }
  return false;
}

// The failure breadcrumb: CHSTATE, the event state/RP and ERROR_LOG, read and logged at once.
void gpiSnap(const char *why)
{
  if (!gGpi.va || gGpii == ~0u) return;
  note("gpi snap (%s): CHSTATE %u ev state %u ev rp %08x error_log %08x", why, pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(gGpii, 0))),
       pianogpi::stateOf(gpiRd(pianogpi::evCntxt0(gGpii))), gpiRd(pianogpi::evCntxt0(gGpii) + pianogpi::cRingRpLsb),
       gpiRd(pianogpi::errorLog(gGpii)));
}

// One bounded channel/event command; true when the CHSTATE the command should produce is read back.
bool gpiChCmd(uint32_t opcode, uint32_t wantState)
{
  gpiWr(pianogpi::chCmd(gGpii), pianogpi::chCmdWord(opcode, 0));
  return gpiPoll([&] { return pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(gGpii, 0))) == wantState; }, pianogpi::kCmdTimeoutUs);
}
bool gpiEvCmd(uint32_t opcode, uint32_t wantState)
{
  gpiWr(pianogpi::evCmd(gGpii), pianogpi::chCmdWord(opcode, 0));
  return gpiPoll([&] { return pianogpi::stateOf(gpiRd(pianogpi::evCntxt0(gGpii))) == wantState; }, pianogpi::kCmdTimeoutUs);
}

// The §7 teardown: CH STOP (poll 3) + DE_ALLOC, EV RESET (poll 0) + DE_ALLOC, SE_GSI_EVENT_EN 0
// (qcom-geni-se.c:1365-1372), free the block, unmap. Bounded everywhere; a stuck state is snapped, never waited out.
// DE_ALLOC never changes CHSTATE (gpi.c:768-775: "always successful"), so its poll only bounds the command itself.
void gpiDown()
{
  if (gGpiUp) {
    note("gpi: teardown (gpii %u)", gGpii);
    if (!gpiChCmd(pianogpi::chStop, pianogpi::stateStopped)) gpiSnap("ch stop");
    gpiChCmd(pianogpi::chDealloc, pianogpi::stateStopped);
    if (!gpiEvCmd(pianogpi::chReset, pianogpi::stateNotAllocated)) gpiSnap("ev reset");
    gpiEvCmd(pianogpi::chDealloc, pianogpi::stateNotAllocated);
    seWr(&gSe, SE_GSI_EVENT_EN, 0);
    note("gpi: down; SE_GSI_EVENT_EN %08x", seRd(&gSe, SE_GSI_EVENT_EN));
    gGpiUp = false;
    gGpii = ~0u;
  }
  if (gGpiBlockMap) {
    gGpiBlockMap->release();
    gGpiBlockMap = nullptr;
  }
  if (gGpiBlock) {
    gGpiBlock->release();
    gGpiBlock = nullptr;
  }
  gGpiVa = nullptr;
  gGpiPa = gEvPa = gChPa = gStagePa = 0;
  gEvCons = gEvRecycle = gChRp = gChWp = 0;
  unmapRegion(gGpi);
}

// The §7 bring-up (steps 1-7), once per boot for IF_DISABLE=1 engines, under the geniUp votes. Every step read-backs;
// on the first miss the partial state is torn down and the survey-only refusal stays (sends refuse through gBusUp).
bool gpiUp()
{
  gGpiWhy[0] = 0;
  auto refuse = [&](const char *why) {
    strlcpy(gGpiWhy, why, sizeof gGpiWhy);
    note("gpi: refused: %s", why);
    if (gGpiBlock || gGpiUp) gpiDown();   // a claim past step 3 tears down; steps 1-2 wrote nothing: the survey-only
    gGpii = ~0u;                          // state keeps the window (mapped, untouched) and refuses from gBusUp
    return false;
  };
  // 1. the gpi window and the GPII survey - read only; nothing is written until every CHSTATE is green.
  if (!mapRegion(gGpi, kGpi2, kGpi2Bytes)) return refuse("the gpi window does not map");
  gGpiBase = gGpi.va - kGpiEeOffset;   // the sm6350-class register pages: window - 0x10000, accesses >= +0x20000
  // 1b. the read-only life check (C175-EARLY-DEATH-RCA §7 fix 2): a live engine reports its topology in
  // GSI_EE_n_GSI_HW_PARAM_0 (gGpiBase + kHwParam0 = PA 0x810000); an orphaned or clamped window reads 0. Refusing
  // HERE - before any store anywhere - is what the CHSTATE survey cannot do: its zero reads pass a dead window
  // (orphaned reads return 0), and step 4's ALLOCATE store was the pad2 early-death instruction (PA 0x817010).
  if (!gpiRd(pianogpi::kHwParam0)) return refuse("GSI_HW_PARAM_0 reads 0 (the gpi window is orphaned or clamped)");
  const uint32_t gpii = pianogpi::gpiiFromMask(kGpiiMask, [](uint32_t n, uint32_t k) {
    return pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(n, k)));
  });
  if (gpii == ~0u) return refuse("no free GPII in mask 0x1e (the CHSTATE survey)");
  gGpii = gpii;
  note("gpi: gpii %u free (CHSTATE %u/%u)", gGpii, pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(gGpii, 0))),
       pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(gGpii, 1))));
  // 2. the engine's fetch stream 0x436 through a bypass context bank (its own readbacks + TLB sync are the read-back);
  //    the wrapper's 0x423 survey above stays read only.
  if (!gSmmu.va && !mapRegion(gSmmu, kSmmu, kSmmuBytes)) return refuse("the SMMU does not map");
  const pianousb::SmmuPlan p = pianousb::planSmmuStream(kGpi2Stream, kSmmuBytes, smmuRead);
  if (p.error) return refuse(p.error);
  note("gpi: smmu 0x436 %s (slot %u bank %u): applying", p.keep ? "keep" : "bypass", p.slot, p.bank);
  unsigned tlbWaits = 0;
  const char *err = pianousb::applySmmuStream(p, kGpi2Stream, smmuRead, smmuWrite, [&] { return ++tlbWaits > 5000; });
  if (err) return refuse(err);
  // 3. one uncached block: the EV ring 4096 (len-aligned), the CH ring 1024 (len-aligned), the staging 32 KiB
  //    (PianoDwc3's dmaAlloc shape: physically contiguous, page-aligned, cleaned once, CPU side write-combine).
  gGpiBlock = IOBufferMemoryDescriptor::inTaskWithOptions(
      kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous) |
                       IOOptionBits(kIOMemoryMapperNone),
      kGpiBlockBytes, 0x1000);
  IOByteCount contiguous = 0;
  if (gGpiBlock) gGpiPa = gGpiBlock->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
  uint8_t *cached = gGpiBlock ? static_cast<uint8_t *>(gGpiBlock->getBytesNoCopy()) : nullptr;
  if (!gGpiPa || (gGpiPa & 0xfff) || contiguous < kGpiBlockBytes || !cached)
    return refuse("the DMA block is not one contiguous page-aligned range");
  bzero(cached, kGpiBlockBytes);
  dmaCacheClean(cached, kGpiBlockBytes);
  gGpiBlockMap = gGpiBlock->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
  gGpiVa = gGpiBlockMap ? reinterpret_cast<uint8_t *>(gGpiBlockMap->getVirtualAddress()) : nullptr;
  if (!gGpiVa) return refuse("the DMA block does not map write-combine");
  gEvPa = gGpiPa;
  gChPa = gGpiPa + pianogpi::kEvRingBytes;
  gStagePa = gChPa + pianogpi::kChRingBytes;
  note("gpi: block %llx +%llu: ev %llx ch %llx staging %llx", (unsigned long long)gGpiPa,
       (unsigned long long)kGpiBlockBytes, (unsigned long long)gEvPa, (unsigned long long)gChPa,
       (unsigned long long)gStagePa);
  // 4. the event ring (gpi_alloc_ev_chan, gpi.c:1291-1332): ALLOCATE -> poll state -> context -> the initial grant.
  gpiWr(pianogpi::evCmd(gGpii), pianogpi::chCmdWord(pianogpi::chAlloc, 0));
  if (!gpiPoll([&] { return pianogpi::stateOf(gpiRd(pianogpi::evCntxt0(gGpii))) == pianogpi::stateAllocated; },
               pianogpi::kCmdTimeoutUs)) {
    gpiSnap("ev alloc");
    return refuse("the event channel did not allocate (CHSTATE stuck 0)");
  }
  const uintptr_t evCtx = pianogpi::evCntxt0(gGpii);
  gpiWr(evCtx, (16u << 24) | pianogpi::ev0IntType | 0x2u);   // EL_SIZE 16, INTYPE IRQ, CHTYPE GPI_EV
  gpiWr(evCtx + pianogpi::cRLength, pianogpi::kEvRingBytes);
  gpiWr(evCtx + pianogpi::cRingBaseLsb, uint32_t(gEvPa));
  gpiWr(evCtx + pianogpi::cRingBaseMsb, uint32_t(gEvPa >> 32));
  gpiWr(pianogpi::evDoorbell(gGpii) + 4, uint32_t(gEvPa >> 32));   // the RP MSB latch (doorbell+4, gpi.c:1310)
  gpiWr(evCtx + pianogpi::cIntMod, 0);
  gpiWr(evCtx + pianogpi::cMsiLsb, 0);
  gpiWr(evCtx + pianogpi::cMsiMsb, 0);
  gpiWr(evCtx + pianogpi::cIntMod, 0);
  gpiWr(evCtx + pianogpi::cRpUpdateLsb, 0);
  gpiWr(evCtx + pianogpi::cRpUpdateMsb, 0);
  gEvCons = 0;                                                 // the engine writes its first element at the ring base
  gEvRecycle = pianogpi::kEvRingBytes - pianogpi::kElBytes;    // the initial grant: base + len - one element (gpi.c:1320)
  dsb();
  gpiWr(pianogpi::evDoorbell(gGpii), uint32_t(gEvPa + gEvRecycle));   // one 32-bit store (gpi.c:717-735)
  if ((gpiRd(evCtx) & (pianogpi::ev0IntType | pianogpi::ev0ChType)) != (pianogpi::ev0IntType | 0x2u) ||
      gpiRd(evCtx + pianogpi::cRLength) != pianogpi::kEvRingBytes ||
      gpiRd(evCtx + pianogpi::cRingBaseLsb) != uint32_t(gEvPa)) {
    gpiSnap("ev readback");
    return refuse("the event ring context read-back");
  }
  note("gpi: ev ring %llx (chtype %u)", (unsigned long long)gEvPa, gpiRd(evCtx) & pianogpi::ev0ChType);
  // 5. the TX channel (gpi_alloc_chan, gpi.c:1252-1288): ALLOCATE -> poll state -> context + scratch + QOS.
  gpiWr(pianogpi::chCmd(gGpii), pianogpi::chCmdWord(pianogpi::chAlloc, 0));
  if (!gpiPoll([&] { return pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(gGpii, 0))) == pianogpi::stateAllocated; },
               pianogpi::kCmdTimeoutUs)) {
    gpiSnap("ch alloc");
    return refuse("the TX channel did not allocate (CHSTATE stuck 0)");
  }
  const uintptr_t chCtx = pianogpi::chCntxt0(gGpii, 0);
  gpiWr(chCtx, (16u << 24) | pianogpi::c0Dir | 0x2u);   // EL_SIZE 16, ERIDX 0, DIR out, PROTO GPI
  gpiWr(chCtx + pianogpi::cRLength, pianogpi::kChRingBytes);
  gpiWr(chCtx + pianogpi::cRingBaseLsb, uint32_t(gChPa));
  gpiWr(chCtx + pianogpi::cRingBaseMsb, uint32_t(gChPa >> 32));
  gpiWr(pianogpi::chDoorbell(gGpii, 0) + 4, uint32_t(gChPa >> 32));
  gpiWr(pianogpi::chScratch0(gGpii, 0), pianogpi::scratch0(1, 1, kSe15GpiSeid));   // pair 1, SPI, SE15's seid 7
  gpiWr(pianogpi::chScratch0(gGpii, 0) + 0x4, 0);   // SCRATCH_1
  gpiWr(pianogpi::chScratch0(gGpii, 0) + 0x8, 0);   // SCRATCH_2
  gpiWr(pianogpi::chScratch0(gGpii, 0) + 0xc, 0);   // SCRATCH_3
  gpiWr(pianogpi::chQos(gGpii, 0), 1);
  gChRp = 0;
  gChWp = 0;
  dsb();
  if ((gpiRd(chCtx) & (pianogpi::c0ErIdx | pianogpi::c0Dir | pianogpi::c0Proto)) != (pianogpi::c0Dir | 0x2u) ||
      gpiRd(chCtx + pianogpi::cRLength) != pianogpi::kChRingBytes ||
      gpiRd(chCtx + pianogpi::cRingBaseLsb) != uint32_t(gChPa) ||
      gpiRd(pianogpi::chScratch0(gGpii, 0)) != pianogpi::scratch0(1, 1, kSe15GpiSeid)) {
    gpiSnap("ch readback");
    return refuse("the TX channel context read-back");
  }
  note("gpi: ch0 tx alloc (seid %u scratch %08x)", kSe15GpiSeid, gpiRd(pianogpi::chScratch0(gGpii, 0)));
  // 6. START, then the state read-back (the states above are the read-backs, gpi.c's own model).
  note("gpi: ch0 start: commanding");
  gpiWr(pianogpi::chCmd(gGpii), pianogpi::chCmdWord(pianogpi::chStart, 0));
  if (!gpiPoll([&] { return pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(gGpii, 0))) == pianogpi::stateStarted; },
               pianogpi::kCmdTimeoutUs)) {
    gpiSnap("ch start");
    return refuse("the TX channel did not start (CHSTATE stuck 1)");
  }
  note("gpi: ch0 started (CHSTATE %u)", pianogpi::stateOf(gpiRd(pianogpi::chCntxt0(gGpii, 0))));
  // 7. the SE side: geni_se_select_gpi_mode (qcom-geni-se.c:431-449) - SE_IRQ_EN 0, the FIFO M_IRQ sources masked,
  //    DMA_MODE_EN, SE_GSI_EVENT_EN 0xf - read back; M_CLK_CFG divider 10 stays from the existing set_clock.
  seWr(&gSe, SE_IRQ_EN, 0);
  seWr(&gSe, SE_GENI_M_IRQ_EN,
       seRd(&gSe, SE_GENI_M_IRQ_EN) & ~(GENI_M_CMD_DONE | GENI_M_TX_FIFO_WATERMARK | GENI_M_RX_FIFO_WATERMARK | GENI_M_RX_FIFO_LAST));
  seWr(&gSe, SE_GENI_DMA_MODE_EN, seRd(&gSe, SE_GENI_DMA_MODE_EN) | GENI_DMA_MODE_EN);
  seWr(&gSe, SE_GSI_EVENT_EN, seRd(&gSe, SE_GSI_EVENT_EN) | 0xfu);
  if (seRd(&gSe, SE_GSI_EVENT_EN) != 0xfu || !(seRd(&gSe, SE_GENI_DMA_MODE_EN) & GENI_DMA_MODE_EN)) {
    gpiSnap("se gpi");
    return refuse("the SE GPI switch read-back (SE_GSI_EVENT_EN/DMA_MODE_EN)");
  }
  gGpiUp = true;
  note("gpi: up (gpii %u): SE_GSI_EVENT_EN %08x DMA_MODE_EN %08x M_CLK_CFG %08x", gGpii, seRd(&gSe, SE_GSI_EVENT_EN),
       seRd(&gSe, SE_GENI_DMA_MODE_EN), seRd(&gSe, GENI_SER_M_CLK_CFG));
  return true;
}

// One consumed event element: the consume and recycle cursors advance (gpi_ring_recycle_ev_element, gpi.c:1365-1379).
void gpiEventConsumed()
{
  gEvCons = unsigned(pianogpi::ringNext(uintptr_t(gGpiVa) + gEvCons, uintptr_t(gGpiVa), pianogpi::kEvRingBytes) - uintptr_t(gGpiVa));
  gEvRecycle = (gEvRecycle + pianogpi::kElBytes) % pianogpi::kEvRingBytes;
}

// The per-send §7 steps 8-11 for one segment (already synthesized into the uncached staging): queue CONFIG0+GO+DMA at
// the CH ring WP, one doorbell, then the bounded event-ring poll with the ptr==DMA-TRE discriminator, then engineIdle
// (the R6 silent-wire guard). errno-style; votes and pins are the caller's (transmitLocked's chain is unchanged).
int gpiTransmit(uint32_t bytes, unsigned seg)
{
  const uintptr_t chVa = uintptr_t(gGpiVa) + pianogpi::kEvRingBytes;
  const uint32_t treOff = gChWp;
  const uint64_t dmaTrePa = gChPa + treOff + 2 * pianogpi::kElBytes;   // the DMA TRE's ring address: the event's ptr
  // 8. the breadcrumb names the segment before the burst's hardware gets anything.
  note("tx: seg %u %u bytes staging %llx (wp %u, dma tre %llx)", seg, bytes, (unsigned long long)gStagePa, treOff,
       (unsigned long long)dmaTrePa);
  if (pianogpi::ringAvail(chVa + gChWp, chVa + gChRp, chVa, pianogpi::kChRingBytes) < pianogpi::kBurstTres) {
    gpiSnap("ring full");
    return kErrIo;
  }
  const pianogpi::Tre tres[pianogpi::kBurstTres] = {pianogpi::config0(kGpiTx), pianogpi::go(kGpiTx),
                                                    pianogpi::dma(gStagePa, bytes)};   // the DMA fetches the staging PA
  for (unsigned i = 0; i < pianogpi::kBurstTres; ++i)
    memcpy(reinterpret_cast<void *>(chVa + treOff + i * pianogpi::kElBytes), &tres[i], sizeof tres[i]);
  gChWp = (treOff + pianogpi::kBurstTres * pianogpi::kElBytes) % pianogpi::kChRingBytes;
  dsb();
  // 9. the only "go" the hardware gets: one 32-bit doorbell store of the new WP's low 32 bits (queue-then-doorbell,
  //    gpi_issue_pending, gpi.c:1890-1896).
  note("tx: TREs db %08x", uint32_t(gChPa + gChWp));
  gpiWr(pianogpi::chDoorbell(gGpii, 0), uint32_t(gChPa + gChWp));
  // 10. the completion: bounded by the FIFO formula (the margin + twice the wire: ~0.25 s for a full segment; the
  //     driver's own CMD_TIMEOUT_MS is 250 ms). XFER_COMPLETE for this burst's DMA TRE wins; the other types are
  //     logged and skipped; our channel completing for another TRE is a ring-accounting failure.
  const uint32_t evCtx = pianogpi::evCntxt0(gGpii);
  pianogpi::Event ev = {};
  bool done = false, bad = false;
  const bool arrived = gpiPoll(
      [&] {
        while (uint32_t(gEvPa + gEvCons) != gpiRd(evCtx + pianogpi::cRingRpLsb)) {
          memcpy(&ev, gGpiVa + gEvCons, sizeof ev);
          note("tx: ev type %02x code %u len %u ptr %llx chid %u", ev.type, ev.code, unsigned(ev.length),
               (unsigned long long)ev.ptr, ev.chid);
          gpiEventConsumed();
          if (ev.type == pianogpi::evTypeXferComplete && pianogpi::eventMatches(ev, dmaTrePa)) {
            gChRp = unsigned((ev.ptr - gChPa + pianogpi::kElBytes) % pianogpi::kChRingBytes);
            done = true;
            return true;
          }
          if (ev.type == pianogpi::evTypeXferComplete && ev.chid == 0) {
            gpiSnap("foreign TRE completion");
            bad = true;
            return true;
          }
          ev = {};   // stale (0xFF) / QUP notif (0x31) / immediate data (0x30): logged above, consumed, skipped
        }
        return false;
      },
      irFifoPollLimitUs(bytes));
  dsb();
  gpiWr(pianogpi::evDoorbell(gGpii), uint32_t(gEvPa + gEvRecycle));   // one recycle doorbell per batch (gpi.c:1120-1122)
  if (bad) return kErrIo;
  if (!arrived) {
    // bounded: the event never came (the R3 stall shape); snap, then the clean STOP/DE_ALLOC teardown
    gpiSnap("ev timeout");
    gpiDown();
    return kErrTimeout;
  }
  if (ev.code == pianogpi::tceUnexpErr) {
    note("gpi: completion code UNEXP_ERR: error log %08x", gpiRd(pianogpi::errorLog(gGpii)));
    return kErrIo;
  }
  if (!pianogpi::eventOk(ev)) {
    note("gpi: completion code %u is neither SUCCESS nor EOT", ev.code);
    return kErrIo;
  }
  if (ev.length != bytes) {
    note("gpi: the engine moved %u of %u bytes", unsigned(ev.length), bytes);
    return kErrIo;
  }
  // 11. the SE actually finished (guards the R6 silent-wire case: GPI done but M_ACTIVE stuck).
  if (!engineIdle()) {
    note("gpi: the completion arrived but M_ACTIVE is stuck: STATUS %08x", seRd(&gSe, SE_GENI_STATUS));
    return kErrIo;
  }
  return kErrOk;
}

// The engine bring-up: votes, branches, the s7 clock, read_info, the SMMU survey (read only), init/setup/clock in
// FIFO PIO. True when the engine can take sends.
bool geniUp()
{
  if (!gGcc.va || !gPin[kCs].page.va) {
    note("geni: GCC or the pins did not map");
    return false;
  }
  if (!geniClocks()) { releaseVotes(); return false; }   // the votes may already be set with the branches still off: give them back
  // Votes are taken from here on: every failure exit below gives them back (the owner's nothing-stays-on policy).
  auto fail = [] { releaseVotes(); return false; };
  gSourceHz = programS7Clock();
  if (!gSourceHz) {
    note("geni: the s7 clock rate is unknown (source not decoded)");
    return fail();
  }
  if (gSourceHz != 19200000u)
    note("clock: the rate GENI gets is %u Hz, not 19.2 MHz: the sample rate will be close to 1.92 MS/s (the divider rounds)",
         gSourceHz);
  if (!mapRegion(gSe, kSe15, kSe15Bytes) || !mapRegion(gQup, kQup2, kQup2Bytes)) {
    note("geni: SE15 or QUP2 does not map");
    return fail();
  }
  gSpi.se = {&gSe, seRd, seWr, seDelay};
  gSpi.wrapper = {&gQup, seRd, seWr, seDelay};
  if (int rc = geni_spi_read_info(&gSpi)) {
    note("geni: read_info %d", rc);
    return fail();
  }
  const geni_spi_info &in = gSpi.info;
  note("geni: FW %08x (protocol %u), IF_DISABLE %08x (FIFO %s), STATUS %08x, HW_PARAM_0 %08x (TX FIFO %u words of %u bits), QUP %08x",
       in.fw_revision, in.protocol, in.if_disable, in.fifo_disabled ? "disabled" : "enabled", in.geni_status, in.hw_param0,
       in.tx_fifo_depth, in.fifo_width_bits, in.qup_hw_version);
  if (in.protocol != GENI_PROTO_SPI) {
    note("geni: the engine holds no SPI firmware");
    return fail();
  }
  if (in.geni_status & (GENI_STATUS_M_ACTIVE | (1u << 12))) {
    note("geni: a command is running on the engine (not ours): left alone");
    return fail();
  }
  gSpi.use_dma = 0;
  // The mode is irUseFifo/irUseGpi (the spi-geni-qcom table, IrBus.h): a FIFO-capable engine runs FIFO PIO; a
  // FIFO-disabled engine (IF_DISABLE=1) selects the GPI lane through gpiUp() below ONLY when the boot argument
  // piano-ir-gpi=1 opts in - by default (absent or 0) it stays off and the bring-up is the c17.4b-proven
  // survey-only shape (C175-EARLY-DEATH-RCA §7 fix 1). init/setup/clock are the config-only writes
  // proven safe on this engine across every boot (ANALYSIS-3 §2/§4), so they run on both paths - allow_fifo_disabled
  // only gates init's refusal, and a GPI send never touches GeniSpi. No SE-internal DMA master is ever armed (use_dma
  // 0); the only SMMU entry written is gpiUp's 0x436 bypass (the engine's own fetch stream) - the 0x423 survey stays
  // read only, and no FIFO command is ever issued to a FIFO-disabled engine (the ANALYSIS-3 wedge vectors are gone).
  gSpi.allow_fifo_disabled = 1;
  if (in.fifo_disabled && !gArgs.gpi)
    note("gpi: disabled by default (set piano-ir-gpi=1 to opt in)");
  if (!irUseGpi(in.fifo_disabled, gArgs.gpi)) {
    gFifoStaging = IOMallocData(kMaxSegmentBytes);
    if (!gFifoStaging) {
      note("geni: no staging buffer for FIFO mode");
      return fail();
    }
  }
  surveySmmu();
  gSpi.poll_only = 1;   // polled: the engine's interrupt outputs are switched off after init (nothing reaches the GIC)
  int rc = geni_spi_init(&gSpi);
  if (!rc) rc = geni_spi_setup(&gSpi, 0, 0);
  if (!rc) rc = geni_spi_set_clock(&gSpi, kSampleHz, gSourceHz, 0);
  // No chip-select or inter-word delays (what the boot chain left would slow every byte).
  if (!rc) seWr(&gSe, 0x278, 0);
  note("geni: init (%s, polled): %d; M_CLK_CFG %08x DMA_MODE %08x SE_IRQ_EN %08x DELAY %08x; sample %u Hz from %u Hz (divider %u)",
       irUseGpi(in.fifo_disabled, gArgs.gpi) ? "GPI target" : "FIFO", rc, seRd(&gSe, GENI_SER_M_CLK_CFG), seRd(&gSe, SE_GENI_DMA_MODE_EN),
       seRd(&gSe, SE_IRQ_EN), seRd(&gSe, 0x278), gSpi.cur_speed_hz, gSourceHz,
       (seRd(&gSe, GENI_SER_M_CLK_CFG) >> GENI_CLK_DIV_SHIFT) & GENI_CLK_DIV_MAX);
  if (rc) return fail();
  if (gSpi.cur_speed_hz != kSampleHz)
    note("geni: the engine runs at %u Hz, not %u: the divider rounds (the waveform assumes 1.92 MS/s)", gSpi.cur_speed_hz, kSampleHz);
  // The GPI lane (IF_DISABLE=1, ANALYSIS-GPI §7 steps 1-7): every step read-backs; on the first miss the partial state
  // is torn down and the survey-only refusal stays - the bring-up itself still succeeds (config-only, the engine left
  // alone otherwise) and sends refuse through gBusUp.
  if (irUseGpi(in.fifo_disabled, gArgs.gpi) && !gpiUp())
    note("geni: the GPI bring-up refused (%s); the survey-only refusal stays", gGpiWhy);
  // The owner's nothing-stays-on policy: the bring-up leaves no vote behind. The SE keeps its GENI configuration across the
  // s7 branch gating; every send re-takes the votes, re-polls the branches and re-programs the s7 RCG (transmitLocked).
  releaseVotes();
  return true;
}

// ------------------------------------------------------------------------------------------------------------ the send state
IOLock *gLock = nullptr;
bool gStopping, gWorker, gBusUp;   // under gLock
bool gVotesRefused;                // under gLock: the send was refused at the votes gate - gState carries the reason
uint32_t gTransmits, gLastErr, gLastBytes, gLastWireUs, gLastMode, gCmdDone;   // under gLock
char gState[220] = "starting";
void stateLine(char *out, size_t size)
{
  IOLockLock(gLock);
  strlcpy(out, gState, size);
  IOLockUnlock(gLock);
}

void publishState();   // defined after the service class: it calls PianoIR::setProperty

void refuseState(const char *why)
{
  IOLockLock(gLock);
  strlcpy(gState, why, sizeof gState);
  IOLockUnlock(gLock);
  publishState();
}

// One transmit under gLock: checks the list, builds the stream, splits the segments, synthesizes and sends each, always
// restoring the idle pins. errno-style result; the caller's PianoIrTxOut is filled (bytes, wireUs, mode, cmdDone, carrier).
int transmitLocked(const PianoIrTxIn *in, PianoIrTxOut *out)
{
  uint32_t carrier = 0, duty = 0;
  if (int e = irCheckTxIn(in, &carrier, &duty)) return e;
  IrStream &st = gStream;
  if (int e = irStreamBuild(in->durationsUs, in->count, carrier, duty, &st)) return e;
  IrSegment segs[kMaxSegments];
  unsigned nSegs = 0;
  if (int e = irSplitSegments(st, segs, kMaxSegments, &nSegs)) return e;

  if (!gBusUp) return kErrNodev;
  // Votes and branch polling around this send (the owner's nothing-stays-on policy): after the previous send's release the
  // branches are off, so every send re-votes and re-polls here (a re-vote without the polling would wrongly refuse every
  // second send) and re-programs the s7 RCG before touching the engine. releaseVotes() runs on every exit past this gate.
  if (!geniClocks()) {
    releaseVotes();
    gVotesRefused = true;   // transmit() keeps this reason in gState instead of the generic ready line
    snprintf(gState, sizeof gState,
             "ready: sends refused - the QUP2 vote word reads %08x, not all five bits are held (an owner dropped "
             "a wrapper vote); PianoIR forces nobody else's clock",
             gcc(kGccVote));
    return kErrIo;
  }
  gSourceHz = programS7Clock();
  if (!gSourceHz) { releaseVotes(); return kErrIo; }
  if (!engineIdle()) { releaseVotes(); return kErrBusy; }   // the engine still shifts the previous send (or someone else's command)
  if (int rc = geni_spi_set_clock(&gSpi, kSampleHz, gSourceHz, 0)) { releaseVotes(); return irErrnoFromGeni(rc); }   // idempotent re-program
  pinsToEngine();

  const bool gpi = gGpiUp;   // the send's mode, captured under gLock: IF_DISABLE=1 engines run the GPI lane
  out->carrierHz = st.carrierHz;
  out->period = st.period;
  out->high = st.high;
  out->wireUs = st.wireUs;
  out->mode = gpi ? kPianoIrModeDma : kPianoIrModeFifo;
  uint8_t *staging = gpi ? gGpiVa + pianogpi::kEvRingBytes + pianogpi::kChRingBytes : static_cast<uint8_t *>(gFifoStaging);
  uint32_t bytesTotal = 0;
  int result = kErrOk;
  for (unsigned s = 0; s < nSegs; ++s) {
    const int synth = irSynthSegment(st, segs[s], gSynthWords, sizeof gSynthWords / sizeof gSynthWords[0]);
    if (synth <= 0) { result = kErrInval; break; }
    irWireBytes(gSynthWords, unsigned(synth) / 4u, staging);
    const uint64_t t0 = nowUs();
    int rc;
    if (gpi) {
      rc = gpiTransmit(unsigned(synth), s);   // §7 steps 8-11, bounded, breadcrumbs inside
    } else {
      gSpi.snap_valid = 0;
      gSpi.poll_limit = irFifoPollLimitUs(unsigned(synth));   // bounded: a wedged FIFO times out, it never hangs
      rc = geni_spi_transfer(&gSpi, staging, nullptr, unsigned(synth), 0);
    }
    const uint64_t us = nowUs() - t0;
    if (rc) {
      if (gpi)
        note("gpi: segment %u (%d bytes, %llu us) failed: %d", s, synth, (unsigned long long)us, rc);
      else
        note("geni: segment %u (%d bytes, %llu us) %d; M_IRQ %08x STATUS %08x TX_FIFO %08x RX_FIFO %08x DMA tx %08x rx %08x, moved %u/%u",
             s, synth, (unsigned long long)us, rc, gSpi.snap_irq, gSpi.snap_status, gSpi.snap_txfs, gSpi.snap_rxfs, gSpi.snap_dma_tx,
             gSpi.snap_dma_rx, gSpi.snap_dma_txin, gSpi.snap_dma_rxin);
      result = gpi ? rc : irErrnoFromGeni(rc);
      break;
    }
    if (gpi)
      note("gpi: segment %u sent: %d bytes in %llu us (mode 2)", s, synth, (unsigned long long)us);
    else
      note("geni: segment %u sent: %d bytes in %llu us, moved %u of %d", s, synth, (unsigned long long)us, gSpi.last_tx_in, synth);
    bytesTotal += unsigned(synth);
  }
  if (result == kErrTimeout && gpi && !gGpiUp) {
    // the lane tore itself down after the bounded timeout (gpiDown: STOP, DE_ALLOC, EV RESET/DE_ALLOC, SE_GSI_EVENT_EN 0).
    // gLock is held here - the refusal reason goes straight into gState (refuseState would self-deadlock); transmit()'s
    // publishState after the unlock propagates it.
    gBusUp = false;
    snprintf(gState, sizeof gState,
             "GPI send timed out: the lane tore down (bounded stop, de-alloc, SE_GSI_EVENT_EN 0); sends refuse until reboot");
  }
  out->bytes = bytesTotal;
  // cmdDone: the engine's command completed - M_ACTIVE clear after the transfer.
  out->cmdDone = !result && engineIdle() ? 1u : 0u;
  pinsIdle();
  releaseVotes();   // the send is done: nothing stays on (every exit past the gBusUp gate releases exactly once)
  return result;
}

// machdep.piano_ir_state: a runtime OID (the pattern PianoTouch's registerOid uses; never a static SYSCTL_* macro).
void registerOid(struct sysctl_oid &oid, const char *name, int kind, int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *),
                 const char *descr)
{
  oid.oid_parent = &sysctl__machdep_children;
  oid.oid_number = OID_AUTO;
  oid.oid_kind = kind;
  oid.oid_arg1 = nullptr;
  oid.oid_arg2 = 0;
  oid.oid_name = name;
  oid.oid_handler = handler;
  oid.oid_fmt = "A";
  oid.oid_descr = descr;
  oid.oid_version = SYSCTL_OID_VERSION;
  oid.oid_refcnt = 0;
  sysctl_register_oid(&oid);
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoIR : public IOService {
  OSDeclareDefaultStructors(PianoIR)
  bool ownsLock_ = false;
  bool powerJoined_ = false;
  void run();
  static void thread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  void free() override;
  IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;

  // PianoIrUc.h's client calls these.
  int transmit(const PianoIrTxIn *in, PianoIrTxOut *out);
  void noteUserClient(const char *what, task_t task, uint32_t type, uint64_t calls);
  void noteSelector(uint32_t selector, uint32_t inBytes, uint32_t outBytes, uint32_t scalarCount, int err, IOReturn result,
                    uint64_t calls);
};

OSDefineMetaClassAndStructors(PianoIR, IOService)
#include "PianoIrUc.h"   // after the class: the client's bodies call PianoIR's methods

int PianoIR::transmit(const PianoIrTxIn *in, PianoIrTxOut *out)
{
  unsigned waits = 0;
  while (!IOLockTryLock(gLock)) {
    if (++waits > 5000) {   // one send at a time (documented): the wire is at most ~1.09 s
      out->err = kErrBusy;
      return out->err;
    }
    IODelay(10);
  }
  int e = irTransmitDecision(gArgs.level);
  gVotesRefused = false;
  if (!e) e = transmitLocked(in, out);   // gLock is held from here to the unlock below
  ++gTransmits;
  gLastErr = uint32_t(e);
  gLastBytes = out->bytes;
  gLastWireUs = out->wireUs;
  gLastMode = out->mode;
  gCmdDone = out->cmdDone;
  if (gBusUp && !gVotesRefused)
    snprintf(gState, sizeof gState,
             "ready: GENI SE15 at %u Hz (%s); sends %u, last: %s (%u bytes, %u us wire, mode %u, cmd_done %u)", gSpi.cur_speed_hz,
             gGpiUp ? "GPI DMA" : "FIFO PIO", gTransmits, e ? "error" : "ok", gLastBytes, gLastWireUs, gLastMode, gCmdDone);
  // a gate-refused send (gBusUp false: the survey-only guard or sleep) keeps the readiness reason in gState -
  // the state line is why sends refuse ('piano-ir status' shows it after the refusal too)
  IOLockUnlock(gLock);
  publishState();
  out->err = e;
  return e;
}

void PianoIR::noteUserClient(const char *what, task_t task, uint32_t type, uint64_t calls)
{
  note("user client %s (task %p, type %u, %llu methods)", what, (void *)task, type, (unsigned long long)calls);
}

void PianoIR::noteSelector(uint32_t selector, uint32_t inBytes, uint32_t outBytes, uint32_t scalarCount, int err, IOReturn result,
                           uint64_t calls)
{
  note("method %u: in %u bytes, out %u bytes, %u scalars, err %d -> 0x%x (%llu methods)", selector, inBytes, outBytes, scalarCount,
       err, result, (unsigned long long)calls);
}

IOService *PianoIR::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!irGateOpen(gArgs.level) || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoIR::start(IOService *provider)
{
  if (gLock || !IOService::start(provider)) return false;
  note("start: piano-ir=%u (boot argument %llu)%s%s", gArgs.level, (unsigned long long)gArgs.rawLevel,
       gArgs.rawLevel > 1 ? "; level clamped to 1 (PianoIR has one level: survey and transmit)" : "",
       gArgs.gpi ? "; piano-ir-gpi=1 (the GPI-DMA opt-in)" : "");
  setProperty("piano-ir", gArgs.level, 32);
  gLock = IOLockAlloc();
  if (!gLock) {
    stage(-1, "no lock; nothing done");
    return false;
  }
  ownsLock_ = true;
  gStopping = false;
  gWorker = false;
  gBusUp = false;
  gVotesRefused = false;
  gTransmits = gLastErr = gLastBytes = gLastWireUs = gLastMode = gCmdDone = 0;
  strlcpy(gState, "starting", sizeof gState);
  powerJoined_ = pianopower::join(this) == kIOReturnSuccess;
  if (!powerJoined_) note("power: could not register for synchronous power-off (sleep and shutdown will not park MOSI)");
  gService = this;
  publishState();

  registerOid(gOidPianoIr, "piano_ir_state", int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2), sysctlPianoIrState,
              "PianoIR's IR transmitter (piano-ir): the level, readiness and the send statistics (read only)");
  note("sysctl: machdep.piano_ir_state (read only)");

  thread_t t = nullptr;
  gWorker = true;
  retain();
  if (kernel_thread_start(&PianoIR::thread, this, &t) != KERN_SUCCESS) {
    release();
    gWorker = false;
    if (powerJoined_) {
      PMstop();
      powerJoined_ = false;
    }
    stage(-1, "no thread; nothing done");
    return false;
  }
  thread_deallocate(t);
  registerService();
  return true;
}

void PianoIR::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-ir");
  auto *driver = static_cast<PianoIR *>(self);
  driver->run();
  IOLockLock(gLock);
  gBusUp = false;
  gpiDown();                     // CH STOP + DE_ALLOC, EV RESET/DE_ALLOC, SE_GSI_EVENT_EN 0, the block freed, unmapped
  if (gGcc.va) releaseVotes();   // nothing stays on across unload, and it writes through the GCC map: before the unmap
  unmapRegion(gSe);
  unmapRegion(gQup);
  unmapRegion(gSmmu);
  unmapRegion(gGcc);
  for (unsigned p = 0; p < kPins; ++p) unmapRegion(gPin[p].page);
  gWorker = false;
  IOLockWakeup(gLock, &gWorker, false);
  IOLockUnlock(gLock);
  driver->release();
  thread_terminate(current_thread());
}

void PianoIR::run()
{
  stage(1, "survey: the pins, the votes and the branches, the s7 clock (read only before the votes)");
  if (!mapRegion(gGcc, kGcc, kGccBytes)) {
    stage(-1, "GCC does not map");
    refuseState("unavailable: GCC does not map");
    return;
  }
  bool pinsMapped = true;
  for (unsigned p = 0; p < kPins; ++p)
    pinsMapped = mapRegion(gPin[p].page, kTlmm + uint64_t(kGpio[p]) * kTlmmStride, kTlmmStride) && pinsMapped;
  if (!pinsMapped) {
    stage(-1, "the TLMM pages do not map");
    refuseState("unavailable: the TLMM pages do not map");
    return;
  }
  surveyPins();
  // The s7 RCG as found (before the votes: reading GCC is always safe; the SE itself is read only once its clocks run).
  const IrClock found = irClock([](uint32_t off) { return gcc(off); });
  note("clock as found: s7 rcg %08x (DFS %s): cfg %08x m %08x n %08x -> %u Hz at CLK_SEL 0", found.cmd,
       found.dfs & 1u ? "on" : "off", found.cfg, found.m, found.n, found.sourceHz);
  char line[200];
  size_t used = 0;
  for (const Branch &b : kBranches)
    append(line, sizeof line, used, "%s%s %08x (%s)", used ? ", " : "", b.name, gcc(b.cbcr),
           branchOn(gcc(b.cbcr)) ? "on" : "off");
  note("votes as found: %08x; branches %s", gcc(kGccVote), line);

  stage(2, "transmitter: the votes under PianoA830's lock word (tag IR01), the s7 RCG to XO 19.2 MHz");
  stage(3, "SE15: read_info, init, setup, the 1.92 MS/s clock");
  bool up = false;
  {
    IOLockLock(gLock);
    if (!gStopping) up = geniUp();
    IOLockUnlock(gLock);
  }
  if (!up) {
    stage(-3, "the GENI engine is not usable (the survey above is all this boot does)");
    refuseState("unavailable: the SE15 engine is not usable");
    pinsIdle();
    return;
  }

  stage(4, "pins: handed to the engine, then the DT's idle state (MOSI low: the IR-off state)");
  pinsToEngine();
  pinsIdle();
  IOLockLock(gLock);
  // IF_DISABLE=1: the SE15 firmware serves only the GPI-DMA data interface (Linux's own mode table,
  // spi-geni-qcom.c:716-737: FIFO-disabled -> GPI DMA). The GPI lane (gpiUp, ANALYSIS-GPI §7 steps 1-7) ran inside
  // geniUp: gGpiUp is true only when every read-back was green, and the survey-only refusal stays when it was not
  // (a FIFO command on this engine wedges the machine, ANALYSIS-3: c17.1 2/2, c17.2 1/1, run-c172dp-1347). A GPI
  // send that times out tears the lane down and refuses until reboot (transmitLocked).
  gBusUp = gGpiUp || !gSpi.info.fifo_disabled;
  if (gGpiUp) {
    snprintf(gState, sizeof gState, "ready (GPI DMA, gpii %u, stream %#x bypass)", gGpii, kGpi2Stream);
  } else if (gSpi.info.fifo_disabled && !gArgs.gpi) {
    snprintf(gState, sizeof gState,
             "ready (survey only): SE15's FIFO interface is firmware-disabled (IF_DISABLE=1) and the GPI lane is "
             "disabled by default (set piano-ir-gpi=1 to opt in); sends refuse");
  } else if (gSpi.info.fifo_disabled) {
    snprintf(gState, sizeof gState,
             "ready (survey only): SE15's FIFO interface is firmware-disabled (IF_DISABLE=1) and the GPI bring-up "
             "refused (%s); sends refuse (TX-RESET branch C)",
             gGpiWhy);
  } else {
    snprintf(gState, sizeof gState, "ready: GENI SE15 at %u Hz (FIFO PIO)", gSpi.cur_speed_hz);
  }
  IOLockUnlock(gLock);
  publishState();
  note("stage 4: ready; at most %u segments per send (kMaxSegments), the %u-byte segment cap, the wire splits at space-to-pulse "
       "boundaries and the clocks stay up for the whole call", kMaxSegments, kMaxSegmentBytes);

  // The thread's only job after bring-up is to be joinable by stop(); sends run on the callers' threads.
  for (;;) {
    IOLockLock(gLock);
    if (gStopping) {
      IOLockUnlock(gLock);
      return;
    }
    IOLockSleep(gLock, &gStopping, THREAD_UNINT);
    IOLockUnlock(gLock);
  }
}

// Only an administrator's task is offered a client (the tool runs with sudo); any other type is refused.
IOReturn PianoIR::newUserClient(task_t owningTask, void *securityID, UInt32 type, OSDictionary *properties, IOUserClient **handler)
{
  if (!handler) return kIOReturnBadArgument;
  *handler = nullptr;
  if (type != 0) return kIOReturnBadArgument;
  if (IOUserClient::clientHasPrivilege(owningTask, kIOClientPrivilegeAdministrator) != kIOReturnSuccess) {
    note("open refused: not an administrator (run with sudo)");
    return kIOReturnNotPrivileged;
  }
  PianoIrUc *client = OSTypeAlloc(PianoIrUc);
  if (!client) return kIOReturnNoMemory;
  if (!client->initWithOwner(this, owningTask, type)) {
    client->release();
    return kIOReturnBadArgument;
  }
  if (!client->attach(this)) {
    client->release();
    return kIOReturnError;
  }
  if (!client->start(this)) {
    client->detach(this);
    client->release();
    return kIOReturnError;
  }
  *handler = client;
  noteUserClient("open", owningTask, type, 0);
  return kIOReturnSuccess;
}

// kOff: MOSI parked low (the IR-off state) and the votes given back before acknowledging - nothing stays on across the
// sleep; sends are refused across it (-ENODEV). kOn re-takes the votes, re-polls the branches and re-programs the s7 RCG
// (the policy: votes live only around an action) and lets sends through again if the clock tree came up.
IOReturn PianoIR::setPowerState(unsigned long state, IOService *)
{
  if (state == pianopower::kOff) {
    IOLockLock(gLock);
    gBusUp = false;
    IOLockUnlock(gLock);
    if (pinsMapped()) pinsIdle();   // the pin VAs, not GCC: the TLMM pages may not have mapped (run()'s bail) or are unmapped again
    if (gGcc.va) releaseVotes();
    publishState();
  } else if (state == pianopower::kOn) {
    IOLockLock(gLock);
    gSourceHz = 0;
    // The GCC map is run()'s (and the thread's teardown unmaps it again): kOn can arrive before the map exists (the power
    // tree's initial change races the worker) or after run()'s bail-unmap, so this path must not touch the bus through it -
    // mirror the kOff guard above. With the map absent kOn acknowledges with gBusUp = false: sends refuse through gBusUp.
    const bool clocks = gGcc.va && geniClocks();
    const bool up = clocks && (gSourceHz = programS7Clock()) != 0;
    if (gGcc.va && !up) releaseVotes();   // the votes geniClocks wrote must not survive a failed wake (nothing stays on)
    if (gGcc.va && !clocks)               // an owner dropped a wrapper vote: the state string is why the bus stays down
      snprintf(gState, sizeof gState,
               "unavailable: the QUP2 vote word reads %08x - an owner dropped a wrapper vote; PianoIR forces nobody else's clock",
               gcc(kGccVote));
    // the run() guard again, GPI-aware: a wake must not re-arm an engine whose lane is not up. A FIFO-capable engine
    // re-arms with the clock tree; a FIFO-disabled one only if the GPI lane came up at bring-up (the channels and the
    // 0x436 bypass survive the wrapper clock gating, the Linux runtime-suspend state, gpi.c pm_state handling).
    gBusUp = up && (gGpiUp || !gSpi.info.fifo_disabled);
    IOLockUnlock(gLock);
    publishState();
  }
  return pianopower::kAckNow;
}

void PianoIR::systemWillShutdown(IOOptionBits specifier)
{
  if (pinsMapped()) pinsIdle();   // the pin VAs, not GCC: the TLMM pages may not have mapped or are unmapped again
  IOService::systemWillShutdown(specifier);
}

void PianoIR::stop(IOService *provider)
{
  if (!ownsLock_) {
    IOService::stop(provider);
    return;
  }
  IOLockLock(gLock);
  gStopping = true;
  IOLockWakeup(gLock, &gStopping, false);
  while (gWorker) IOLockSleep(gLock, &gWorker, THREAD_UNINT);
  IOLockUnlock(gLock);
  if (powerJoined_) {
    PMstop();
    powerJoined_ = false;
  }
  if (gFifoStaging) IOFreeData(gFifoStaging, kMaxSegmentBytes);
  gFifoStaging = nullptr;
  IOService::stop(provider);
}

void PianoIR::free()
{
  if (ownsLock_) {
    IOLockFree(gLock);
    gLock = nullptr;
    gService = nullptr;
  }
  IOService::free();
}

namespace {   // after the service class: publishState uses its setProperty, and the sysctl handler reads gState under gLock
void publishState()
{
  if (gService) {
    char state[sizeof gState];
    stateLine(state, sizeof state);
    gService->setProperty("piano-ir-state", state);
  }
}

int sysctlPianoIrState(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  PianoIR *d = gService;
  if (!d) return ENOENT;
  char line[256];
  stateLine(line, sizeof line);
  return SYSCTL_OUT(req, line, strlen(line) + 1);
}
}  // namespace
