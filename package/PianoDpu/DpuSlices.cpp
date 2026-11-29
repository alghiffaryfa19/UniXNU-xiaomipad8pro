// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu's writing slices in the kernel: B1c refresh (DpuRefresh.h), B1d Night Light (DpuPcc.h), B1e panel sleep (DpuPanel.h);
// docs/drivers/dpu.md §4.3-4.5 (design), §6 (arguments), §8 (test images and expected lines). Each slice is inert without its own
// argument, and all of them need piano-dpu >= 1: the read-only survey (PianoDpu.cpp) runs first and is waited for, so every boot
// that writes also logs what it found. The worker owns the writing slices between mode calls. A synchronous mode caller
// takes exclusive ownership before it touches hardware and retains it through verification or rollback.
//   piano-dpu-refresh=plan|60|120|auto   plan: the verdict and the stores a switch would make, nothing written; 60 / 120: switch
//                                        once at the start and stay; auto: the idle policy (DpuRefresh.h) fed by NativeGopDisplay's
//                                        swaps (it calls PianoDpuSwap when it has the same argument)
//   piano-dpu-modes=1|120|144            M3 fixed 60/120 Hz or the 144 Hz bandwidth qualification profile
//                         (absent default 120, the installed rate; 0: no mode switching)
//   piano-dpu-dyn-refresh=1             opt in to the hardware M3 pair when the panel is presented as external
//   piano-dpu-refresh-db=0|1|2           the DSI timing shadow: 1 SunUEFI's place (default), 2 downstream's, 0 none (TOTAL directly)
//   piano-dpu-refresh-test=N             first N round trips 120 -> 60 -> 120, one second at each rate (stops at an anomaly)
//   piano-dpu-refresh-idle=MS, -burst=N, -window=MS, -dwell=MS   the policy (1000, 2, 250, 200)
//   piano-dpu-pcc=1|2                    1: the PCC as found (the identity, normally) written once at the start, then macOS's colour
//                                        matrices (NativeGopDisplay forwards swap_set_color_matrix); 2: also its gamma tables, fitted
//   piano-dpu-pcc-encode=0               a diagonal as macOS sends it (default: from linear light to the encoded values)
//   piano-dpu-pcc-negative=1             negative coefficients as two's complement S3.15 (default: clamped to 0)
//   piano-dpu-pcc-test=R,G,B             a diagonal in thousandths written as the PCC's values after the start (e.g. 1000,1000,500)
//   native-gop-display-night-shift=1      the location-9 matrix and correction through DSPP0/1
//   piano-dpu-panel=1                    the panel's light sleep with display sleep (NativeGopDisplay calls PianoDpuPanel);
//                         absent default 1 (installed, with the m5 trace); 0: off, 2+: on without the trace
//   piano-dpu-panel-engines=0            DCS only: the timing engines keep running
//   piano-dpu-panel-hs=1                 DCS in high speed (default: low power, the panel's MIPI_DSI_MODE_LPM)
//   piano-dpu-panel-video-only=0         keep CMD_MODE_EN when restoring video after a stopped-host wake (default 1: cleared, m5ab1)
//   piano-dpu-panel-mode=N               machdep.piano_dpu_panel's boot value (default 1): bit 0 sleep with the display, only with
//                                        piano-dark-idle bit 0 too (else backlight only); bit 1 the INTF-only wake flush (the dark
//                                        control of y12s..m5ab1; default: the whole pixel path); bit 2 DCS 0x0a power-mode reads in the
//                                        stopped command window; bit 3 0x29 again in video mode after the restart. Root changes it live;
//                                        machdep.piano_dpu_panel_state reads the gate, the counts and the last transition
//   piano-dpu-panel-test=N               standalone level-1 DCS test, 5 s asleep and 5 s awake each
//   piano-dpu-idle-refresh=N             idle refresh (DpuIdle.h) at boot: bit 0 display off -> dark Hz, bit 1 lit static -> idle Hz,
//                                        bit 2 burst rule, bit 3 content rate (60 Hz while frames arrive at <= 60/s and no input
//                                        for idle-ms; back to 120 at once on input or > 65 frames/s); default 0. machdep.piano_dpu_idle_refresh / _idle_hz / _idle_dark_hz /
//                                        _idle_ms / _idle_deep_ms change them live (root), machdep.piano_dpu_idle_state reads them
//   piano-dpu-idle-hz=HZ, -idle-dark-hz=HZ, -idle-ms=MS, -idle-deep-ms=MS   its parameters (60, 30, 1100, 0)
// Platform functions (IOService::callPlatformFunction on the PianoDpu service, registered when a slice is on; no link dependency):
//   "PianoDpuSwap"          no parameters: a frame was shown (also the idle refresh's frame event)
//   "PianoDpuInput"         p1 = the source (PianoPerfInput.h): an input report; raises the idle refresh to 120 Hz
//   "PianoDpuIdleDisplay"   p1 = on (0 / 1): the display power for the idle refresh; on waits (150 ms, longer from a dark rate
//                           below 30 Hz: idle::displayOnWaitMs) for 120 Hz, so the caller
//                           lights the backlight only after the panel is back at the published rate
//   "PianoDpuMode"          p1 = requested Hz, p2 = optional unsigned * for verified Hz, p3 = optional modes::ModeCall *
//                           returns Aborted for a verified restore or Offline if recovery failed
//   "PianoDpuColorMatrix"   p1 = the 72 bytes of an IOMFBColorFixedMatrix (9 uint64_t), p2 = its IOMFBColorMatrixFunction, p3 = the
//                           call's third argument (logged)
//   "PianoDpuGammaTable"    p1 = the table's 32-bit words, p2 = how many (fitted when piano-dpu-pcc=2 and 771 words)
//   "PianoDpuPanel"         p1 = on (0 / 1): with piano-dpu-panel=1 synchronous, from NativeGopDisplay's copy thread (M5a: display
//                           sleep, then the PCC / Night Shift replay inside the wake); Night Shift alone: a notify (M4). A sleep the
//                           gate does not want (machdep.piano_dpu_panel, piano-dark-idle bit 0) answers NotReady at once
//   "PianoDpuPanelWanted"   no parameters: Success when a display-off now would sleep the panel, NotReady when not
//   "PianoDpuNightShiftMatrix"     p1 = nine S31.32 matrix words copied synchronously
//   "PianoDpuNightShiftCorrection" p1 = the unsigned Q16.16 gain
//   "PianoDpuNightShiftModeSet"    replay the colour after a display mode change
// Display stores go through DpuSlices.h's guard. The 144 Hz MM0 vote uses the shared RPMh transaction on its own mapping.
// Nothing is mapped while interrupts are off.
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "DpuSliceArgs.h"
#include "DpuIdle.h"
#include "DpuPcc.h"
#include "DpuNightShift.h"
#include "DpuPanel.h"
#include "DpuBandwidth.h"
#include "DpuModeSwitch.h"
#include "DpuFlipKernel.h"
#include <PianoPowerContract.h>   // piano-dark-idle bit 0 (pianopower::DarkIdle) and the scan-out the GPU's DDR vote follows
#include <PianoGpuDisplayActivity.h>

using namespace pianodpu;
using namespace pianodpu::slices;

extern "C" {
extern volatile int32_t piano_dpu_stage;          // PianoDpu.cpp's survey: 5 when done (B1b's steps 6..8 follow), negative when failed
volatile int32_t piano_dpu_slices_stage = 0;      // this file's breadcrumb: the step reached, negative when it failed there
}

// The interface PianoDpu.cpp calls (declared there).
bool dpuSlicesWanted();
void dpuSlicesStart(IOService *dpu);
bool dpuSlicesPlatformFunction(const OSSymbol *name, void *p1, void *p2, void *p3, IOReturn *result);

namespace {

SliceArgs gA;
// The M5 trace ring, allocated once at the argument read when piano-dpu-panel=1: the 2048-row ring is ~131 KB, and in __DATA PianoDpu
// no longer fits the kext collection's native-kext data gaps (the y12o KC link: no room for a 0x432b0-byte __DATA, largest gap 0x29f9c).
panel::TraceRing *gPanelTrace = nullptr;
bool gArgsRead;

void readSliceArgs()
{
  if (gArgsRead) return;
  gA = readStartupArgs(PE_parse_boot_argn, PE_parse_boot_arg_str);
  if (gA.panelTrace && !gPanelTrace) {   // zero-filled = an empty ring (total 0)
    gPanelTrace = static_cast<panel::TraceRing *>(IOMallocZero(sizeof(panel::TraceRing)));
    if (!gPanelTrace) {
      gA.panelTrace = false;
      IOLog("PianoDpu: m5: the trace ring (%lu bytes) could not be allocated: tracing off\n", (unsigned long)sizeof(panel::TraceRing));
    }
  }
  gArgsRead = true;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDpu: %s\n", line);
}

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}
uint64_t nowMs() { return nowUs() / 1000; }

// --------------------------------------------------------------------------------------- MMIO: this file's own page maps
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]\n dsb sy" ::"r"(v), "r"(a) : "memory"); }

struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 40;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures, gRefused, gIrqOffMisses;
uint64_t gLoads, gStores;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (!ml_get_interrupts_enabled()) {   // never map with interrupts off (premap() made every page the slices touch)
    ++gIrqOffMisses;
    return 0;
  }
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

IOMemoryMap *mapVoteRange(uint64_t base, uint32_t size)
{
  IODeviceMemory *memory = IODeviceMemory::withRange(base, size);
  IOMemoryMap *map = memory ? memory->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (memory) memory->release();
  return map;
}

bool voteDisplayBandwidth(const Mode &mode)
{
  // sm8750.dtsi aop-cmd-db and apps_rsc/DRV-2. Copy cmd-db once and use the
  // same validated parser and serialized ACTIVE TCS transport as PianoA830.
  IOMemoryMap *dbMap = mapVoteRange(0x81c60000, Sm8750CmdDbBytes);
  if (!dbMap) {
    note("mode: MM0 command database unavailable");
    return false;
  }
  const auto read = [](void *base, uint32_t offset) { return rd32(uintptr_t(base) + offset); };
  const Sm8750RpmhIo dbIo{reinterpret_cast<void *>(uintptr_t(dbMap->getVirtualAddress())), read, nullptr, nullptr};
  auto *db = static_cast<Sm8750CmdDb *>(IOMallocData(sizeof(Sm8750CmdDb)));
  uint32_t addr = 0, unit = 0;
  uint16_t width = 0;
  uint8_t vcd = 0;
  int rc = db ? Sm8750CmdDbCopy(&dbIo, db) : Sm8750RpmhIoError;
  if (!rc) rc = Sm8750CmdDbBcm(db, "MM0", &addr, &unit, &width, &vcd);
  if (db) IOFreeData(db, sizeof(Sm8750CmdDb));
  dbMap->release();
  const auto vote = modes::mm0Vote(mode, unit, width);
  if (rc || !vote.average || !vote.peak) {
    note("mode: MM0 missing or invalid in cmd-db (%d, unit %u, width %u)", rc, unit, unsigned(width));
    return false;
  }

  IOMemoryMap *drv = mapVoteRange(0x16520000, 0x10000);
  if (!drv) {
    note("mode: MM0 apps DRV-2 unavailable");
    return false;
  }
  const Sm8750RpmhIo rpmh{
      reinterpret_cast<void *>(uintptr_t(drv->getVirtualAddress())), read,
      [](void *base, uint32_t offset, uint32_t value) { wr32(uintptr_t(base) + offset, value); },
      [](void *, unsigned us) { if (us >= 1000) IOSleep(us / 1000); else IODelay(us); }};
  const Sm8750RpmhCmd cmd{addr, Sm8750BcmCommand(1, 1, vote.average, vote.peak)};
  Sm8750RpmhResult result;
  rc = Sm8750RpmhWriteActive(&rpmh, &cmd, 1, 1, &result);
  drv->release();
  note("mode: MM0 AB/IB %u/%u kB/s, aux %u/%u vcd %u, cmd %#x=%#x, RPMh %d step %u slot %u status %#x",
       modes::scanoutAvgKBps(mode), modes::kMm0PeakKBps, unit, unsigned(width), unsigned(vcd), addr, cmd.data,
       rc, result.step, result.tcs, result.command[0]);
  // Keep an acknowledged vote until reboot, including after a timing rollback.
  // This transaction does not save the inherited DRV-2 vote.
  return rc == Sm8750RpmhOk;
}

struct KernelIo {
  bool voteModeBandwidth(const Mode &mode) { return voteDisplayBandwidth(mode); }
  uint32_t rd(uint64_t pa)
  {
    const uintptr_t va = pa & 3u ? 0 : pageVa(pa);
    if (!va) {
      ++gMapFailures;
      return 0xffffffffu;
    }
    ++gLoads;
    return rd32(va + uintptr_t(pa & 0xfff));
  }
  bool wr(uint64_t pa, uint32_t v, int panelCtl = -1)
  {
    if (!storeAllowed(pa, v, gA.modesEnabled(), gA.panel && gA.panelEngines ? panelCtl : -1)) {
      if (++gRefused <= 8) note("REFUSED store %#llx = %08x (not a register of the slices)", (unsigned long long)pa, v);
      return false;
    }
    const uintptr_t va = pageVa(pa);
    if (!va) {
      ++gMapFailures;
      return false;
    }
    ++gStores;
    wr32(va + uintptr_t(pa & 0xfff), v);
    return true;
  }
  uint32_t modeUnderruns()
  {
    const uint32_t raw = rd(kMdp + kTopIntrStatus);
    return (raw & kUnderrunBits) | flipPendingUnderruns(false);
  }
  bool clearModeUnderruns()
  {
    flipPendingUnderruns(true);
    return wr(kMdp + kTopIntrClear, kUnderrunBits);
  }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  uint64_t pollDeadline(uint32_t us)
  {
    uint64_t deadline;
    clock_interval_to_deadline(us, kMicrosecondScale, &deadline);
    return deadline;
  }
  void pollWait(uint64_t deadline, bool sleep)
  {
    if (!sleep) {
      clock_delay_until(deadline);
    } else if (mach_absolute_time() < deadline &&
               assert_wait_deadline(reinterpret_cast<event_t>(this), THREAD_UNINT, deadline) == THREAD_WAITING) {
      thread_block(THREAD_CONTINUE_NULL);
    }
  }
  uint64_t nowUs() { return ::nowUs(); }
  uintptr_t irqOff() { return uintptr_t(ml_set_interrupts_enabled(FALSE)); }
  void irqRestore(uintptr_t s) { ml_set_interrupts_enabled(boolean_t(s)); }
  // K11 #6: one wait of the DPU's vsync (SPI 83, DpuFlip.cpp's flipVsyncWait) instead of the 50/100 us spins; false
  // keeps the spin (no live line: piano-dpu-irq=0, a storm, no flip engine). The caller holds the flip transaction
  // lock (the mode transactions do), so the enable writes are ordered with the flipper's vsyncOn/vsyncOff.
  bool waitEdge(uint32_t us) { return flipVsyncWait(us); }
};
KernelIo gIo;

// Every page the slices load from or store to, mapped once before anything is written.
bool premap()
{
  const uint64_t at[] = {kGcc + kGccDispAhb, kDispCc + kCcMdssGdsc, kDispCc + kCcAhb, kDispCc + kCcNonGdscAhb, kDispCc + kCcMdp,
                         kDispCc + kCcPclk0, kDispCc + kCcMdpRcg, kMdp, intfReg(1, 0), intfReg(2, 0), pccReg(0, 0), pccReg(1, 0),
                         pccReg(2, 0), pccReg(3, 0), dsiReg(0, 0), dsiReg(1, 0)};
  for (uint64_t pa : at)
    if (!pageVa(pa)) return false;
  for (unsigned c = 0; c < kCtlCount; ++c)
    if (!pageVa(ctlReg(c, 0))) return false;
  return true;
}

// --------------------------------------------------------------------------------------------- requests and state
IOService *gService;
IOLock *gLock;
enum class SliceOwner { idle, worker, modeCaller };
struct Shared {
  bool wake = false;
  refresh::Policy policy;
  pcc::State color;
  bool colorDirty = false;
  pcc::NightShift nightShift;
  bool nightShiftDirty = false, modeSet = false;
  uint32_t nightMatrixCalls = 0, nightCorrectionCalls = 0;
  uint32_t matrixCalls = 0, matrixRefused = 0, gammaCalls = 0, gammaFits = 0, swapCalls = 0, panelCalls = 0;
  uint64_t lastRaw[9] = {};
  uint32_t lastFunction = 0, lastArg = 0;
  const char *lastMatrixWhy = "";
  bool matrixLog = false, lastMatrixOk = false;
  const char *lastGammaWhy = "";
  uint32_t gammaWorstMilli = 0, gammaWords = 0;
  bool gammaLog = false;
  int panelWant = -1;   // -1 nothing new, 0 off, 1 on
  int nightShiftPower = -1;
  panel::RequestGate panelGate;
  bool panelBusy = false, panelDone = false;
  IOReturn panelResult = kIOReturnNotReady;
  SliceOwner owner = SliceOwner::idle;
  unsigned modeWaiters = 0;
  bool modeReady = false, dynamicReady = false;
  // The idle refresh (DpuIdle.h): its decisions, clock and statistics; the worker owns the transactions.
  idle::Controller idle;
  idle::RateClock rateClock;
  idle::Stats idleStats;
  bool idleInFlight = false;   // a transaction is running: a display-on caller waits for it too (it may commit a low rate)
} gS;

// Owned by the worker, or by the synchronous mode caller while the worker is parked.
LivePath gPath;
bool gAsleep, gEnginesStopped, gRefreshBroken, gPanelBroken, gPanelUnsafe, gPccBroken;
bool gNightShiftVerified;
pcc::Replay gNightShiftReplay;
IOReturn gModeFailure = kIOReturnSuccess;
bool gBoe;
panel::Fetch gPanelFetch;
unsigned gHz = 120;
uint32_t gInitialWindowRetries;
uint32_t gSwitches, gSwitchFailures, gSleeps, gPccApplies, gPccFailures;
pcc::Matrix gPccBase = pcc::identity(), gPccLast = pcc::identity();
bool gPccLastValid;
pcc::PanelPcc gNightShiftBase, gNightShiftLast;
bool gDisplayOff;
uint64_t gRefreshRetryMs;
refresh::Options gRefreshOptions;
panel::Options gPanelOptions;
// The worker fills the preallocated ring (gPanelTrace, allocated with the arguments), then publishes a separate copy.
struct PanelTraceReport {
  bool pending = false, on = false, ok = false, restored = false;
  unsigned serial = 0, ctl = 0, step = 0;
  panel::Sent dcs[2];
  uint32_t dsiBeforeReset[2] = {};
  panel::PowerRead power[2];
  panel::PixelLatch latch;
  int32_t pixelUs = -1;
  unsigned mode = 0;
  panel::Replay replay;
  panel::Sent pps;
} gPanelReport;
// machdep.piano_dpu_panel (root, live; piano-dpu-panel-mode sets it at boot, default 1): bit 0 sleep the panel with the display
// (needs piano-dark-idle bit 0 too: machdep.piano_dark_idle), bit 1 the INTF-only wake flush (the dark control), bit 2 the DCS 0x0a
// power-mode reads at the wake, bit 3 0x29 once more in video mode after the restart, bit 4 the M5 grey wake replay (the panel's
// on-command before 0x11 — the reference order, M5-GREY2.md — and the PPS after 0x29; M5-GREY.md). Read by the worker at each transition.
constexpr unsigned kPanelModeSleep = 1, kPanelModeLegacyLatch = 2, kPanelModeRead = 4, kPanelModeVideoOn = 8,
                   kPanelModeReplay = 16, kPanelModeBits = 31;
uint32_t gPanelMode;
uint32_t gPanelWakes, gPanelWakeFails, gPanelDeclines;
const char *gPanelDeclineWhy = "";
const char *panelSleepDecline();   // B1e below: nullptr when the panel sleeps with the display now

void milliHz(uint64_t mhz, unsigned *whole, unsigned *frac)
{
  *whole = unsigned(mhz / 1000);
  *frac = unsigned(mhz % 1000);
}

pianopower::DarkIdle gDarkIdle;   // piano-dark-idle bit 0 (include/PianoDarkIdle.h): the slot, and the scan-out rate it publishes

void publish()
{
  if (!gService) return;
  gService->setProperty("piano-dpu-refresh-hz", gHz, 32);
  // piano-dark-idle (2026-11-29): the scan-out for the power contract (PianoPowerContract.h displayScanout: true while an engine fetches)
  // and its rate; the GPU's DDR vote follows the rate published in the slot (raised first before a faster one: doIdleSwitch).
  gService->setProperty("piano-display-scanout", !gEnginesStopped);
  gService->setProperty("piano-display-scanout-hz", gEnginesStopped ? 0u : gHz, 32);
  gDarkIdle.value(gEnginesStopped ? 0u : gHz);
  if (gA.panel) gService->setProperty("piano-dpu-panel", gPanelUnsafe ? "fault" : gAsleep ? "asleep" : "awake");
  if (gA.pcc && gPccLastValid) {
    char s[96];
    snprintf(s, sizeof s, "%d %d %d", pcc::milli(gPccLast.m[0][0]), pcc::milli(gPccLast.m[1][1]), pcc::milli(gPccLast.m[2][2]));
    gService->setProperty("piano-dpu-pcc", s);
  }
}

// ------------------------------------------------------------------------------------------------------------- B1c
void nightShiftUpdate(bool replay, const char *why);

bool reread(const char *after)
{
  const LivePath p = readPath(gIo, gA.ahbVote == 1);
  if (!p.ok) {
    note("path after %s: %s", after, p.why);
    return false;
  }
  gPath = p;
  if (!gA.modesEnabled()) gHz = p.link[0].vtotal == kVtotal60 ? 60 : 120;
  return true;
}

bool doSwitch(unsigned hz, const char *why)
{
  IOLock *flipLock = flipTransactionLock();
  if (!flipLock) {
    gRefreshBroken = true;
    return false;
  }
  if (gA.directScanout) {
    if (!IOLockTryLock(flipLock)) {
      gRefreshRetryMs = nowMs() + 25;
      return false;
    }
    if (flipDirectBusy()) {
      IOLockUnlock(flipLock);
      gRefreshRetryMs = nowMs() + 25;
      return false;
    }
  } else {
    IOLockLock(flipLock);
  }
  if (flipPresentationQuarantined() || !flipClearCursor()) {
    IOLockUnlock(flipLock);
    gRefreshBroken = true;
    return false;
  }
  gRefreshRetryMs = 0;
  const unsigned vt = hz == 60 ? kVtotal60 : kVtotal120;
  const uint64_t t0 = nowUs();
  const refresh::Switch s = refresh::switchTo(gIo, gPath, vt, gRefreshOptions);
  const bool pathOk = reread("a switch");
  IOLockUnlock(flipLock);
  const uint32_t us = uint32_t(nowUs() - t0);
  unsigned w, f;
  milliHz(s.rate.milliHz, &w, &f);
  ++gSwitches;
  if (s.ok) {
    if (gSwitches <= 50 || gSwitches % 100 == 0)
      note("refresh: %u -> %u lines (%u Hz, %s): ok in %u us: latched in %d us, %u stores, line window %u of 3; measured %u.%03u Hz (frames "
           "%u/%u in %llu us, lockstep); periods %08x/%08x dsi totals %08x/%08x; switch %u",
           s.from, s.to, hz, why, us, s.latchUs, s.stores, s.tries - 1, w, f, s.rate.frames[0], s.rate.frames[1],
           (unsigned long long)s.rate.us, s.period[0], s.period[1], s.dsiTotal[0], s.dsiTotal[1], gSwitches);
  } else {
    ++gSwitchFailures;
    note("refresh: %u -> %u lines (%u Hz, %s): %s: %s%s; latched %d us, %u stores (%u refused), measured %u.%03u Hz (frames %u/%u), "
         "underrun %08x, periods %08x/%08x dsi totals %08x/%08x",
         s.from, s.to, hz, why, s.reverted ? "ANOMALY" : "refused", s.why,
         s.reverted ? (s.revertOk ? "; switched back, verified" : "; SWITCHED BACK BUT THAT FAILED TOO (a reset brings the boot state)") : "",
         s.latchUs, s.stores, s.refused, w, f, s.rate.frames[0], s.rate.frames[1], s.underrun, s.period[0], s.period[1], s.dsiTotal[0],
         s.dsiTotal[1]);
    {   // any failure: no more switches this boot
      gRefreshBroken = true;
      IOLockLock(gLock);
      gS.policy.disable();
      IOLockUnlock(gLock);
      note("refresh: off for this boot");
    }
  }
  if (pathOk && s.ok && gA.nightShift) nightShiftUpdate(true, "refresh mode set");
  publish();
  return s.ok;
}

void refreshStart()
{
  gRefreshOptions.db = refresh::Db(gA.refreshDb);
  const char *why = refresh::refuse(gPath);
  note("refresh: %s; now %u lines (%u Hz); DSI timing shadow: %s (mode +%#x, flush +%#x); policy idle %u ms, burst %u in %u ms, dwell "
       "%u ms; %s",
       gA.refresh == kRefreshPlan ? "plan only (nothing written)" : gA.refresh == kRefreshAuto ? "auto" : gA.refresh == 60 ? "60 Hz" : "120 Hz",
       gPath.link[0].vtotal, gHz, refresh::dbName(gRefreshOptions.db), refresh::dbWords(gRefreshOptions.db).mode,
       refresh::dbWords(gRefreshOptions.db).flush, gA.policy.idleMs, gA.policy.burstSwaps, gA.policy.burstWindowMs, gA.policy.dwellMs,
       why ? why : "the path takes a VFP switch");
  for (unsigned l = 0; l < 2; ++l)
    note("refresh: link %u: intf%u config %08x hsync %08x period %08x (htotal %u vtotal %u) counters %x; dsi%u total %08x (vtotal %u) "
         "shadow words %08x %08x %08x",
         l, l + 1, gPath.link[l].config, gPath.link[l].hsyncCtl, gPath.link[l].period, gPath.link[l].htotal, gPath.link[l].vtotal,
         gPath.link[l].countEn, l, gPath.link[l].dsiTotal, gPath.link[l].dsiVtotal(), gIo.rd(dsiReg(l, kDsiShadow[0])),
         gIo.rd(dsiReg(l, kDsiShadow[1])), gIo.rd(dsiReg(l, kDsiShadow[2])));
  if (why) {
    gRefreshBroken = true;
    return;
  }
  if (gA.refresh == kRefreshPlan) {
    const refresh::Plan pl = refresh::plan(gPath, gHz == 60 ? kVtotal120 : kVtotal60, gRefreshOptions.db);
    char s[400];
    size_t n = 0;
    for (unsigned k = 0; k < pl.frameCount && n < sizeof s; ++k)
      n += size_t(snprintf(s + n, sizeof s - n, "%s%#llx=%08x", k ? " " : "", (unsigned long long)pl.frame[k].pa, pl.frame[k].v));
    for (unsigned k = 0; k < pl.afterCount && n < sizeof s; ++k)
      n += size_t(snprintf(s + n, sizeof s - n, "%s%#llx=%08x", k ? " " : "; after the latch ", (unsigned long long)pl.after[k].pa, pl.after[k].v));
    note("refresh: plan to %u Hz, inside INTF1 lines %u..%u of one frame: %s", gHz == 60 ? 120 : 60, refresh::kWindowLo,
         refresh::kWindowHi, s);
    gRefreshBroken = true;   // nothing more: plan only
    return;
  }
  if (gA.refreshTest) {
    unsigned ok = 0;
    const uint64_t t0 = nowUs();
    for (unsigned k = 0; k < gA.refreshTest && !gRefreshBroken; ++k) {
      if (doSwitch(60, "test")) ++ok;
      IOSleep(1000);
      if (!gRefreshBroken && doSwitch(120, "test")) ++ok;
      IOSleep(1000);
    }
    note("refresh: test: %u of %u switches ok in %llu s%s", ok, 2 * gA.refreshTest, (unsigned long long)((nowUs() - t0) / 1000000),
         gRefreshBroken ? " (stopped at an anomaly)" : "");
  }
  if (gRefreshBroken) return;
  if (gA.refresh == 60 && gHz != 60) doSwitch(60, "piano-dpu-refresh=60");
  else if (gA.refresh == 120 && gHz != 120) doSwitch(120, "piano-dpu-refresh=120");
  else if (gA.refresh == 60 || gA.refresh == 120) note("refresh: already %u Hz", gHz);
  IOLockLock(gLock);
  gS.policy.applied(gHz, nowMs());
  if (gA.refresh != kRefreshAuto) gS.policy.disable();
  IOLockUnlock(gLock);
  publish();
}

// ------------------------------------------------------------------------------------------------------------- B1d
void logMatrix(const char *what, const pcc::Matrix &m)
{
  note("pcc: %s [%d %d %d | %d %d %d | %d %d %d] (thousandths, [output][input])", what, pcc::milli(m.m[0][0]), pcc::milli(m.m[0][1]),
       pcc::milli(m.m[0][2]), pcc::milli(m.m[1][0]), pcc::milli(m.m[1][1]), pcc::milli(m.m[1][2]), pcc::milli(m.m[2][0]),
       pcc::milli(m.m[2][1]), pcc::milli(m.m[2][2]));
}

bool pccApply(const pcc::Matrix &m, const char *why)
{
  IOLock *lock = flipTransactionLock();
  if (!lock) return false;
  IOLockLock(lock);
  if (flipPresentationQuarantined()) {
    IOLockUnlock(lock);
    return false;
  }
  const pcc::Apply a = pcc::apply(gIo, gPath, m, gA.pccNegative != 0);
  IOLockUnlock(lock);
  ++gPccApplies;
  if (a.ok) {
    gPccLast = m;
    gPccLastValid = true;
  } else {
    ++gPccFailures;
  }
  if (!a.ok || gPccApplies <= 50 || gPccApplies % 100 == 0) {
    note("pcc: %s -> dspp mask %x: %s; latched in %d us, %u stores (%u refused), %u negative clamped, %u saturated; words R %05x %05x %05x "
         "G %05x %05x %05x B %05x %05x %05x; apply %u",
         why, a.dspps, a.ok ? "ok" : a.why, a.latchUs, a.stores, a.refused, a.words.clampedNegative, a.words.saturated, a.words.w[0][0],
         a.words.w[0][1], a.words.w[0][2], a.words.w[1][0], a.words.w[1][1], a.words.w[1][2], a.words.w[2][0], a.words.w[2][1],
         a.words.w[2][2], gPccApplies);
  }
  if (gPccFailures >= 3 && !gPccBroken) {
    gPccBroken = true;
    note("pcc: off for this boot after %u failed writes", gPccFailures);
  }
  publish();
  return a.ok;
}

// The matrix the PCC should have now: the base (what the boot stages left, normally the identity) after macOS's.
pcc::Matrix pccWanted(bool *approximate)
{
  IOLockLock(gLock);
  const pcc::Matrix user = gS.color.pcc(gA.pccEncode != 0, approximate);
  gS.colorDirty = false;
  IOLockUnlock(gLock);
  return pcc::multiply(gPccBase, user);
}

void pccStart()
{
  // What the boot stages left: PCC enable and words on each DSPP of the path.
  pcc::Matrix found[kDsppCount];
  bool enabled[kDsppCount] = {}, sameAll = true;
  int first = -1;
  for (unsigned d = 0; d < kDsppCount; ++d) {
    if (!((gPath.dspps >> d) & 1u)) continue;
    enabled[d] = gIo.rd(pccReg(d, 0)) & 1u;
    for (unsigned o = 0; o < 3; ++o)
      for (unsigned i = 0; i < 3; ++i) {
        const int32_t v = pccSignedQ15(gIo.rd(pccReg(d, kPccCoef[o][i])));
        found[d].m[o][i] = enabled[d] ? v * 2 : (o == i ? pcc::kOne : 0);
      }
    if (first < 0) first = int(d);
    else sameAll &= enabled[d] == enabled[first] && pcc::same(found[d], found[first]);
  }
  if (first < 0) {
    note("pcc: off: the path's LMs (%02x) have no DSPP", gPath.lms);
    gPccBroken = true;
    return;
  }
  if (!sameAll) {
    note("pcc: off: the boot stages left different PCCs on the halves (left as found)");
    gPccBroken = true;
    return;
  }
  gPccBase = found[first];
  note("pcc: piano-dpu-pcc=%u, dspp mask %x (LMs %02x), found %s%s; encode %s, negative %s; macOS's matrices go %s it",
       gA.pcc, gPath.dspps, gPath.lms, enabled[first] ? "on" : "off", enabled[first] && !pcc::isIdentity(gPccBase) ? " (not the identity: kept as the base)" : "",
       gA.pccEncode ? "diagonals to the encoded space" : "as sent", gA.pccNegative ? "two's complement" : "clamped to 0",
       pcc::isIdentity(gPccBase) ? "in place of" : "before");
  logMatrix("base", gPccBase);
  if (!pccApply(gPccBase, pcc::isIdentity(gPccBase) ? "the identity (no visible change)" : "the found matrix again (no visible change)"))
    return;
  if (gA.pccTest) {
    const pcc::Matrix t = pcc::multiply(gPccBase, pcc::diagonal(pcc::fromMilli(gA.pccTestMilli[0]), pcc::fromMilli(gA.pccTestMilli[1]),
                                                                 pcc::fromMilli(gA.pccTestMilli[2])));
    logMatrix("test (piano-dpu-pcc-test)", t);
    pccApply(t, "the test diagonal");
  }
}

void pccUpdate(bool force, const char *why)
{
  if (gPccBroken || gAsleep || gPanelUnsafe || flipPresentationQuarantined()) return;
  bool approximate = false;
  const pcc::Matrix m = pccWanted(&approximate);
  if (!force && gPccLastValid && pcc::same(m, gPccLast)) return;
  if (approximate) note("pcc: the matrix is not a diagonal: applied to the encoded values as sent (an approximation)");
  logMatrix(why, m);
  pccApply(m, why);
}

// Caller holds the flip transaction lock through the PCC latch.
void nightShiftUpdateLocked(bool replay, const char *why, uint32_t timeoutUs = 60000)
{
  if (replay) gNightShiftReplay.require();
  if (gPccBroken || gDisplayOff || gAsleep || gPanelUnsafe || flipPresentationQuarantined()) return;
  IOLockLock(gLock);
  const bool blankRequested = gS.nightShiftPower == 0;
  const pcc::NightShift state = gS.nightShift;
  IOLockUnlock(gLock);
  if (blankRequested) return;
  const pcc::PanelPcc wanted = pcc::nightShiftPrograms(gNightShiftBase, state);
  const bool changed = !pcc::same(wanted, gNightShiftLast);
  replay = gNightShiftReplay.pending;
  if (!replay && !changed) return;

  const LivePath path = readPath(gIo, gA.ahbVote == 1);
  const pcc::NightShiftApply update = pcc::updateNightShift(gIo, path, wanted, gNightShiftLast, replay, timeoutUs);
  if (!update.attempted) {
    gNightShiftVerified = false;
    gNightShiftReplay.defer(nowMs());
    note("night shift: %s deferred (path %s, DSPP mask %x)", why, path.why, path.dspps);
    return;
  }

  const pcc::Apply &a = update.result;
  ++gPccApplies;
  if (a.ok) {
    gNightShiftVerified = true;
    gNightShiftReplay.verified();
    if (changed) {
      const auto &l = a.readback[0], &r = a.readback[1];
      // Ascending offsets +0x10..+0x30, grouped by input R/G/B.
      note("night shift: PCC read back apply %u, %s, en %x/%x, %d us; DSPP0 %05x %05x %05x | %05x %05x %05x | %05x %05x %05x; "
           "DSPP1 %05x %05x %05x | %05x %05x %05x | %05x %05x %05x",
           gPccApplies, why, a.enable[0], a.enable[1], a.latchUs,
           l[0][0], l[1][0], l[2][0], l[0][1], l[1][1], l[2][1], l[0][2], l[1][2], l[2][2],
           r[0][0], r[1][0], r[2][0], r[0][1], r[1][1], r[2][1], r[0][2], r[1][2], r[2][2]);
    } else if (replay) {
      note("night shift: %s, %s; DSPP0/1 read back (enable %x/%x), one CTL flush latched in %d us, apply %u",
           why, state.neutral() ? "base" : "matrix and correction", a.enable[0], a.enable[1], a.latchUs, gPccApplies);
    }
  } else {
    ++gPccFailures;
    gNightShiftVerified = update.restored;
    gPccBroken = !update.restored || gPccFailures >= 3;
    if (!gPccBroken) gNightShiftReplay.defer(nowMs());
    note("night shift: %s failed: %s; previous PCC restore %s%s", why, a.why, update.restored ? "verified" : "failed",
         gPccBroken ? "; disabled for this boot" : "");
  }
}

void nightShiftUpdate(bool replay, const char *why)
{
  IOLock *flipLock = flipTransactionLock();
  if (!flipLock) {
    note("night shift: %s deferred, no CTL lock", why);
    return;
  }
  IOLockLock(flipLock);
  nightShiftUpdateLocked(replay, why);
  IOLockUnlock(flipLock);
}

IOReturn doModeSwitch(unsigned hz, unsigned previousHz, bool preparePair)
{
  const bool runtime = previousHz != 0;
  if (flipPresentationQuarantined()) return kIOReturnOffline;
  if (gModeFailure != kIOReturnSuccess) return gModeFailure;
  const bool panelUnavailable = gAsleep || gEnginesStopped || gPanelUnsafe || gDisplayOff;
  const bool colorDeferred = gA.nightShift && !gNightShiftVerified && gNightShiftReplay.pending && !gPccBroken;
  if (runtime && !gPanelUnsafe && (panelUnavailable || colorDeferred)) return kIOReturnNotReady;
  IOLock *flipLock = flipTransactionLock();
  if (!flipLock) return kIOReturnNoResources;
  IOLockLock(flipLock);
  if (flipPresentationQuarantined()) {
    IOLockUnlock(flipLock);
    return kIOReturnOffline;
  }
  if (gA.directScanout && flipDirectBusy()) {
    IOLockUnlock(flipLock);
    return kIOReturnBusy;
  }
  if (!flipClearCursor()) {
    IOLockUnlock(flipLock);
    return kIOReturnOffline;
  }
  const uint64_t lockedAt = runtime ? nowUs() : 0;
  const modes::Options options{.db = refresh::Db(gA.refreshDb), .boe = gBoe, .hwGatedAhb = gA.ahbVote == 1,
                               .panelUnavailable = panelUnavailable, .fixedHz = gA.modeHz, .runtime = runtime, .previousHz = previousHz};
  const auto replay = [] {
    if (!gA.nightShift) return modes::ColorReplay::verified;
    return modes::replayModePcc(gIo, readPath(gIo, gA.ahbVote == 1), gNightShiftLast, modes::frameBudgetUs(60));
  };
  modes::Result r;
  if (runtime && gA.nightShift && !gNightShiftVerified) {
    r.why = "previous PCC state is unverified";
  } else if (runtime) {
    r = modes::switchRuntime(gIo, hz, options, flipInvalidateCleanEpochs, replay);
  } else {
    r = modes::switchInitial(gIo, hz, options, flipInvalidateCleanEpochs, [] {
      if (gA.nightShift) nightShiftUpdateLocked(true, "M3 mode switch");
    }, [](unsigned target, const modes::Result &sample, const char *decision) {
      if (sample.cadenceAttempts > 1) __atomic_fetch_add(&gInitialWindowRetries, sample.cadenceAttempts - 1, __ATOMIC_RELAXED);
      note("initial mode: %u -> %u Hz frames=%u/%u elapsed_us=%llu mHz=%llu attempts=%u decision=%s reason=%s",
           sample.from, target, sample.rate.frames[0], sample.rate.frames[1], (unsigned long long)sample.rate.us,
           (unsigned long long)sample.rate.milliHz, sample.cadenceAttempts, decision, sample.why ? sample.why : sample.timingOnly ? modes::kCadenceRefused : "ok");
    });
  }
  if ((runtime && modes::outcome(r) == modes::ModeOutcome::unverified) ||
      (preparePair && r.reverted && r.restoreWhy))
    flipQuarantinePresentation();
  const uint64_t heldUs = runtime ? nowUs() - lockedAt : 0;
  IOLockUnlock(flipLock);
  if (runtime && r.timingTouched) {
    const auto &a = r.runtimeEdges[0], &b = r.runtimeEdges[1];
    if (r.rate.lockstep)
      note("mode: runtime flip exclusion %llu us, observed edges %llu us (%u/%u), %llu us (%u/%u)",
           (unsigned long long)heldUs, (unsigned long long)a.us, a.f[0], a.f[1], (unsigned long long)b.us, b.f[0], b.f[1]);
    else
      note("mode: runtime flip exclusion %llu us, no complete target period observed", (unsigned long long)heldUs);
  }
  if (r.why) {
    if (!runtime && panelUnavailable) {
      note("mode: %u Hz refused: %s", hz, r.why);
      return kIOReturnNotReady;
    }
    ++gSwitchFailures;
    modes::logFailure(r, hz, note);
    if (hz == modes::kHighModeHz && r.underruns) note("mode: 144 Hz verification INTF underrun mask %#x", r.underruns);
    if (r.restoreTransitionUnderruns)
      note("mode: underrun status before restored-mode verification: %#x", r.restoreTransitionUnderruns);
    if (r.firmwareOnly && !r.restoreWhy) {
      // Restoring the inherited timing succeeded. A missing sample alone cannot
      // quarantine this surface or poison the fresh candidate's start.
      gHz = r.from;
      publish();
      return kIOReturnUnsupported;
    }
    if (runtime || r.reverted) {
      gModeFailure = modes::outcome(r) == modes::ModeOutcome::rolledBack ? kIOReturnAborted : kIOReturnOffline;
      if (gModeFailure == kIOReturnAborted) gHz = r.from;
      return gModeFailure;
    }
    return kIOReturnUnsupported;
  }
  if (runtime && !r.timingTouched) return kIOReturnSuccess;
  gHz = hz;
  if (r.timingTouched) {
    reread("M3");
    ++gSwitches;
  }
  if (r.timingOnly) {
    publish();
    return kIOReturnSuccess;
  }
  unsigned whole, frac;
  milliHz(r.rate.milliHz, &whole, &frac);
  note("mode: %u -> %u Hz verified, both links, %u.%03u Hz (%u/%u frames); switch %u",
       r.from, hz, whole, frac, r.rate.frames[0], r.rate.frames[1], gSwitches);
  publish();
  return kIOReturnSuccess;
}

// ------------------------------------------------------------------------------------------------------------- idle refresh
// DpuIdle.h: the worker lowers the rate with M3's verified runtime transaction (vfpFamily) while the picture is static (bit 1) or
// the display is off (bit 0), and raises it back to 120 Hz at a frame, an input report, display-on or a mode call. macOS keeps the
// published 120 Hz timing; the flip latch timeout follows the stretched frame (flipSetFramePeriodUs).
const char *gIdleRefusal = "the slices did not start";   // nullptr: the idle refresh can run on this boot
uint64_t gIdleRetryMs;
unsigned gIdleRecover;   // up-switch attempts left after a failure left the panel below 120 Hz
unsigned gIdleRetries;   // consecutive store-free refusals; kIdleMaxRetries of them (about a second) turn the idle refresh off
uint32_t gIdleSeenRearms;   // the worker's copy of idleStats.rearms: a re-arm resets its retry and recovery state
constexpr unsigned kIdleMaxRetries = 40;

uint32_t framePeriodUs(unsigned hz) { return hz && hz != idle::kHighHz ? (1000000u + hz / 2) / hz : 0; }

// The idle bookkeeping after the rate is known (caller holds gLock).
void idleAppliedLocked(unsigned hz, uint64_t now)
{
  gS.idle.applied(hz);
  if (gS.rateClock.current() != hz) gS.rateClock.change(hz, now);
  IOLockWakeup(gLock, &gS.idle, false);   // a display-on caller waiting for 120 Hz
}

void idleDisableLocked(const char *why)
{
  gS.idle.disable();
  gS.idleStats.lastWhy = why;
  IOLockWakeup(gLock, &gS.idle, false);
}

// rolledBack: the timing was touched, the switch failed its verification, and the old rate was restored and verified: the worker
// retries it after kIdleRollbackBackoffMs, kIdleMaxRollbacks times in a row at most (each counted in fail_counts), then gives up.
enum class IdleOutcome { switched, retry, rolledBack, failed };
constexpr unsigned kIdleMaxRollbacks = 3;
constexpr uint32_t kIdleRollbackBackoffMs = 500;
unsigned gIdleRollbacks;   // consecutive verified rollbacks (reset by a committed switch)

// One idle transaction to hz. The caller owns the slices (the worker, or a mode caller). The result is classified for the policy:
// a store-free refusal is retried (busy CTL, a missed window, the colour not verified yet); a touched timing that rolled back, an
// unverified scanout or a state that cannot change turn the idle refresh off for the boot.
IdleOutcome doIdleSwitch(unsigned hz, idle::Reason why)
{
  const unsigned from = gHz;
  const uint64_t t0 = nowUs();
  const char *refusal = nullptr;
  bool retry = false;
  if (flipPresentationQuarantined()) {
    refusal = "presentation quarantined";
  } else if (gModeFailure != kIOReturnSuccess) {
    refusal = "an M3 transaction failed earlier this boot";
  } else if (gAsleep || gEnginesStopped || gPanelUnsafe) {
    refusal = "the panel is asleep or its scanout is unsafe";
    retry = !gPanelUnsafe;
  } else if (gA.nightShift && !gNightShiftVerified) {
    refusal = "the Night Shift colour is not verified";
    retry = gNightShiftReplay.pending && !gPccBroken;
  }
  IOLock *flipLock = refusal ? nullptr : flipTransactionLock();
  if (!refusal && !flipLock) refusal = "no flip transaction lock";
  if (refusal) {
    IOLockLock(gLock);
    gS.idleStats.lastWhy = refusal;
    if (retry) {
      ++gS.idleStats.retries;
    } else {
      idle::Failure f;
      f.why = refusal;
      f.outcome = idle::Outcome::refused;
      f.reason = why;
      f.from = from;
      f.to = hz;
      f.atMs = nowMs();
      gS.idleStats.failed(f);
      idleDisableLocked(refusal);
    }
    IOLockUnlock(gLock);
    if (!retry) note("idle: %u -> %u Hz (%s) refused: %s; idle refresh off (a write of the bits re-arms)", from, hz, idle::reasonName(why), refusal);
    return retry ? IdleOutcome::retry : IdleOutcome::failed;
  }
  if (hz > from) {
    // piano-dark-idle: a faster scan-out needs the DDR for it first. Published before the GPU is asked, so its own thread never lowers
    // under it; PianoA830 raises a vote it holds at a dark floor synchronously (nothing to do without one).
    gDarkIdle.value(hz);
    const IOReturn raised = pianopower::DarkIdle::scanoutRaise(hz);
    if (raised != kIOReturnSuccess) note("idle: %u -> %u Hz: the GPU's DDR vote was not raised first (%#x); switching anyway", from, hz, raised);
  }
  IOLockLock(gLock);
  gS.idleInFlight = true;
  IOLockUnlock(gLock);
  IOLockLock(flipLock);
  if (flipPresentationQuarantined() || !flipClearCursor()) {
    IOLockUnlock(flipLock);
    IOLockLock(gLock);
    gS.idleInFlight = false;
    idle::Failure f;
    f.why = "presentation quarantined";
    f.outcome = idle::Outcome::refused;
    f.reason = why;
    f.from = from;
    f.to = hz;
    f.atMs = nowMs();
    gS.idleStats.failed(f);
    idleDisableLocked(f.why);
    IOLockUnlock(gLock);
    return IdleOutcome::failed;
  }
  const modes::Options options{.db = refresh::Db(gA.refreshDb), .boe = gBoe, .hwGatedAhb = gA.ahbVote == 1,
                               .panelUnavailable = false, .fixedHz = gA.modeHz, .runtime = true, .previousHz = from,
                               .vfpFamily = true};
  const unsigned slowest = hz < from ? hz : from;   // the PCC latch waits one frame of the slower of the two timings
  const auto replay = [slowest] {
    if (!gA.nightShift) return modes::ColorReplay::verified;
    return modes::replayModePcc(gIo, readPath(gIo, gA.ahbVote == 1), gNightShiftLast, modes::frameBudgetUs(slowest ? slowest : 10));
  };
  const modes::Result r = modes::switchRuntime(gIo, hz, options, flipInvalidateCleanEpochs, replay);
  const modes::ModeOutcome outcome = modes::outcome(r);
  if (r.timingTouched && outcome == modes::ModeOutcome::unverified) flipQuarantinePresentation();
  // An unverified outcome leaves the rate unknown: read it back from the live timing (0 when it is no family rate).
  unsigned now = !r.why ? hz : outcome == modes::ModeOutcome::rolledBack ? r.from : from;
  if (r.timingTouched && outcome == modes::ModeOutcome::unverified) {
    const LivePath live = readPath(gIo, gA.ahbVote == 1);
    const unsigned vt = live.ok ? live.link[0].vtotal : 0;
    now = vt && modes::kFamilyLinesPerSecond % vt == 0 && modes::vfpRate(modes::kFamilyLinesPerSecond / vt)
              ? modes::kFamilyLinesPerSecond / vt : from;
  }
  if (outcome != modes::ModeOutcome::unverified) flipSetFramePeriodUs(framePeriodUs(now));   // under the lock: the next latch waits
  IOLockUnlock(flipLock);
  const uint32_t us = uint32_t(nowUs() - t0);

  IdleOutcome result = IdleOutcome::switched;
  const bool storeFree = r.why && !r.timingTouched;
  const bool transient = storeFree && (r.timedOut || r.windowMissed || r.pendingFlush);
  if (r.timingTouched) {
    gHz = now;
    ++gSwitches;
    reread("idle");
  }
  if (r.why) {
    if (!transient) ++gSwitchFailures;
    modes::logFailure(r, hz, note);
    if (r.restoreTransitionUnderruns) note("idle: underrun status before restored-mode verification: %#x", r.restoreTransitionUnderruns);
    if (outcome == modes::ModeOutcome::unverified && r.timingTouched) gModeFailure = kIOReturnOffline;
    result = transient ? IdleOutcome::retry
           : r.timingTouched && outcome == modes::ModeOutcome::rolledBack ? IdleOutcome::rolledBack : IdleOutcome::failed;
  }
  IOLockLock(gLock);
  idle::Stats &st = gS.idleStats;
  st.lastUs = us;
  st.lastReason = why;
  if (!r.why) {
    if (r.timingTouched) {
      ++st.transitions;
      if (hz > from) {
        ++st.ups;
        st.lastUpUs = us;
        if (us > st.maxUpUs) st.maxUpUs = us;
      } else {
        ++st.downs;
        st.lastDownUs = us;
      }
    }
  } else if (transient) {
    st.lastWhy = r.why;
    ++st.retries;
  } else {
    idle::Failure f;
    f.why = r.why;
    f.restoreWhy = r.restoreWhy ? r.restoreWhy : "";
    f.outcome = !r.timingTouched ? idle::Outcome::storeFree
              : outcome == modes::ModeOutcome::rolledBack ? idle::Outcome::rolledBack : idle::Outcome::unverified;
    f.reason = why;
    f.from = from;
    f.to = hz;
    f.milliHz = r.rate.milliHz;
    f.frames[0] = r.rate.frames[0];
    f.frames[1] = r.rate.frames[1];
    f.periodUs = r.rate.frames[0] ? uint32_t(r.rate.us / r.rate.frames[0]) : 0;
    f.us = us;
    f.underruns = r.underruns | r.restoreTransitionUnderruns;
    f.pendingFlush = r.pendingFlush;
    f.atMs = nowMs();
    st.failed(f);
  }
  gS.idleInFlight = false;
  idleAppliedLocked(gHz, nowMs());
  if (result == IdleOutcome::failed) idleDisableLocked(r.why);
  const uint32_t transitions = st.transitions;
  IOLockUnlock(gLock);
  if (!r.why && r.timingTouched) {
    unsigned whole, frac;
    milliHz(r.rate.milliHz, &whole, &frac);
    if (transitions <= 40 || transitions % 200 == 0)
      note("idle: %u -> %u Hz (%s) verified in %u us, both links %u.%03u Hz; transition %u", from, hz, idle::reasonName(why), us, whole,
           frac, transitions);
    publish();
  } else if (r.why && !transient) {
    note("idle: %u -> %u Hz (%s): %s%s%s (%s; measured %llu mHz over %u/%u frames, %llu us; underruns %#x); now %u Hz; %s", from, hz,
         idle::reasonName(why), r.why, r.restoreWhy ? "; restore: " : "", r.restoreWhy ? r.restoreWhy : "",
         idle::outcomeName(gS.idleStats.fail.outcome), (unsigned long long)r.rate.milliHz, r.rate.frames[0], r.rate.frames[1],
         (unsigned long long)r.rate.us, r.underruns | r.restoreTransitionUnderruns, gHz,
         result == IdleOutcome::rolledBack ? "retried after a back-off (machdep.piano_dpu_idle_state fail_*)"
                                           : "idle refresh off (machdep.piano_dpu_idle_state fail_*; a write of the bits re-arms)");
    publish();
  }
  return result;
}

// piano-dark-idle bit 0 (include/PianoDarkIdle.h): the slot's transitions, on the worker. Dark: the controller's display-off mode (10 Hz
// while dark, input does not raise); lit: off again (the display-on call, PianoDpuIdleDisplay, reports it before its 120 Hz wait). With the
// idle refresh refused on this boot the slot stays lit and says why.
bool gDarkIdleRefusedSaid;
void darkIdleChanged(void *)
{
  if (!gLock) return;
  IOLockLock(gLock);
  gS.wake = true;
  IOLockWakeup(gLock, &gS, false);
  IOLockUnlock(gLock);
}
void darkIdleStep()
{
  switch (gDarkIdle.next()) {
    case pianodark::Action::enter: {
      if (gIdleRefusal && gA.panel && !gPanelBroken && !panelSleepDecline()) {
        // With piano-dpu-panel the display-off mode's scan-out branch is the panel sleep itself (NativeGopDisplay's PianoDpuPanel
        // call stops both timing engines: 0 Hz, published as the slot's value); no rate switch is wanted before it.
        if (!gDarkIdle.enterBegin()) return;
        if (!gDarkIdle.enterEnd()) {
          gDarkIdle.leaveDone();
          gDarkIdle.did("dark entry undone: the display came back first");
          return;
        }
        gDarkIdle.did("dark: the panel sleeps with the display (scan-out stops; machdep.piano_dpu_panel %u)",
                      __atomic_load_n(&gPanelMode, __ATOMIC_RELAXED));
        return;
      }
      if (gIdleRefusal) {
        if (!gDarkIdleRefusedSaid) gDarkIdle.did("not entered: the idle refresh cannot run on this boot (%s)", gIdleRefusal);
        gDarkIdleRefusedSaid = true;
        return;
      }
      if (!gDarkIdle.enterBegin()) return;
      IOLockLock(gLock);
      gS.idle.setDarkIdle(true);
      const unsigned hz = gS.idle.hz();
      const bool broken = gS.idle.broken(), armed = gS.idle.armed();
      IOLockUnlock(gLock);
      if (!gDarkIdle.enterEnd()) {
        IOLockLock(gLock);
        gS.idle.setDarkIdle(false);
        IOLockUnlock(gLock);
        gDarkIdle.leaveDone();
        gDarkIdle.did("dark entry undone: the display came back first");
        return;
      }
      gDarkIdle.did("dark: %u Hz wanted (was %u Hz)%s", idle::kDarkIdleHz, hz,
                    broken ? "; the idle refresh is off after a failure: stays at 120" : !armed ? "; not armed yet (no verified mode call): stays" : "");
      note("idle: piano-dark-idle: display off -> %u Hz while dark (machdep.piano_dark_idle bit 0)", idle::kDarkIdleHz);
      break;
    }
    case pianodark::Action::leave: {
      IOLockLock(gLock);
      gS.idle.setDarkIdle(false);
      const unsigned hz = gS.idle.hz();
      IOLockUnlock(gLock);
      gDarkIdle.leaveDone();
      gDarkIdle.did("lit: the display-off mode off (now %u Hz; the user's idle refresh rules again)", hz);
      break;
    }
    case pianodark::Action::none: break;
  }
}

// The worker's idle step: switch when the decision differs from the rate. Returns the next time to look again (0: an event).
uint64_t idleStep()
{
  darkIdleStep();
  if (gIdleRefusal) return 0;
  uint64_t now = nowMs();
  IOLockLock(gLock);
  if (!gS.idle.armed()) {
    IOLockUnlock(gLock);
    return 0;
  }
  const idle::Controller::Decision d = gS.idle.decide(now);
  const bool broken = gS.idle.broken();
  const uint32_t rearms = gS.idleStats.rearms;
  IOLockUnlock(gLock);
  if (rearms != gIdleSeenRearms) {   // re-armed by a write of the bits: a fresh start
    gIdleSeenRearms = rearms;
    gIdleRetries = gIdleRecover = gIdleRollbacks = 0;
    gIdleRetryMs = 0;
  }
  unsigned want = d.hz;
  if (broken) {   // a failure left the panel below 120 Hz: a few more tries to get back
    if (gHz == idle::kHighHz || !gIdleRecover) return 0;
    want = idle::kHighHz;
  }
  if (want == gHz) return d.nextMs;
  if (now < gIdleRetryMs) return gIdleRetryMs;
  if (broken) --gIdleRecover;
  const IdleOutcome o = doIdleSwitch(want, broken ? idle::Reason::off : d.why);
  now = nowMs();
  gIdleRetries = o == IdleOutcome::retry ? gIdleRetries + 1 : 0;
  if (o == IdleOutcome::switched) gIdleRollbacks = 0;
  if (o == IdleOutcome::rolledBack && !broken && ++gIdleRollbacks < kIdleMaxRollbacks) {
    gIdleRetryMs = now + kIdleRollbackBackoffMs;   // a verified rollback: the same decision again after a back-off
    return gIdleRetryMs;
  }
  if (o == IdleOutcome::rolledBack && !broken) {
    IOLockLock(gLock);
    idleDisableLocked(gS.idleStats.fail.why);
    IOLockUnlock(gLock);
    note("idle: %u verified rollbacks in a row; idle refresh off (now %u Hz; a write of the bits re-arms)", gIdleRollbacks, gHz);
  }
  if (o == IdleOutcome::retry && gIdleRetries >= kIdleMaxRetries) {
    IOLockLock(gLock);
    idle::Failure f;
    f.why = gS.idleStats.lastWhy;   // the last store-free refusal's reason
    f.restoreWhy = "40 store-free refusals in a row (about a second)";
    f.outcome = idle::Outcome::storeFree;
    f.reason = d.why;
    f.from = gHz;
    f.to = want;
    f.atMs = now;
    gS.idleStats.failed(f);
    idleDisableLocked(f.why);
    IOLockUnlock(gLock);
    note("idle: %u store-free refusals in a row; idle refresh off for this boot (now %u Hz)", gIdleRetries, gHz);
    gIdleRetryMs = now + 200;
    if (!broken && gHz != idle::kHighHz) gIdleRecover = 3;
  } else if (o == IdleOutcome::retry) {
    gIdleRetryMs = now + 25;
  } else if ((o == IdleOutcome::failed || o == IdleOutcome::rolledBack) && gHz != idle::kHighHz && !flipPresentationQuarantined() &&
             gModeFailure == kIOReturnSuccess) {
    if (!broken) gIdleRecover = 3;   // the first failure only: the recovery tries do not renew themselves
    gIdleRetryMs = now + 200;
  } else {
    gIdleRetryMs = 0;
  }
  return gIdleRetryMs ? gIdleRetryMs : now;   // look again at once: the decision may have moved during the transaction
}

// A mode call while the idle refresh holds a lower rate: back to 120 Hz first (the mode call verifies the published rate).
void idleRestoreForModeCall()
{
  if (gIdleRefusal || !gS.idle.armed() || gHz == idle::kHighHz) return;
  for (unsigned k = 0; k < 3 && gHz != idle::kHighHz; ++k)
    if (const IdleOutcome o = doIdleSwitch(idle::kHighHz, idle::Reason::mode); o != IdleOutcome::retry && o != IdleOutcome::rolledBack)
      break;
}

// The sysctls: machdep.piano_dpu_idle_refresh (bits), _idle_hz, _idle_dark_hz, _idle_ms, _idle_deep_ms (root writes), _idle_state.
enum IdleField : int { kIdleBits = 0, kIdleHz = 1, kIdleDarkHz = 2, kIdleMs = 3, kIdleDeepMs = 4 };
int idleSettingSysctl(struct sysctl_oid *oidp, void *, int field, struct sysctl_req *req)
{
  if (!gLock) return ENODEV;
  IOLockLock(gLock);
  idle::Settings s = gS.idle.settings();
  IOLockUnlock(gLock);
  int value = field == kIdleBits ? int(s.bits) : field == kIdleHz ? int(s.idleHz) : field == kIdleDarkHz ? int(s.darkHz)
            : field == kIdleMs ? int(s.idleMs) : int(s.deepMs);
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (gIdleRefusal) return ENODEV;
  if (value < 0) return EINVAL;
  const unsigned v = unsigned(value);
  switch (field) {
    case kIdleBits: s.bits = v; break;
    case kIdleHz: s.idleHz = v; break;
    case kIdleDarkHz: s.darkHz = v; break;
    case kIdleMs: s.idleMs = v; break;
    default: s.deepMs = v; break;
  }
  if (!idle::valid(s)) return EINVAL;
  if (field == kIdleBits && !gA.allowsIdleBits(v)) return EBUSY;
  IOLockLock(gLock);
  bool rearmed = false;
  if (field == kIdleBits && s.bits && gS.idle.broken()) {
    // A write of the bits after a failure re-arms, kMaxRearms times a boot, while presentation and M3 are healthy.
    const char *no = gS.idleStats.rearms >= idle::kMaxRearms ? "the re-arm cap is reached"
                   : flipPresentationQuarantined() ? "presentation is quarantined"
                   : gModeFailure != kIOReturnSuccess ? "an M3 transaction left the scanout unverified" : nullptr;
    if (no) {
      IOLockUnlock(gLock);
      note("idle: re-arm refused: %s (%u of %u used)", no, gS.idleStats.rearms, idle::kMaxRearms);
      return EBUSY;
    }
    gS.idle.rearm();
    ++gS.idleStats.rearms;
    rearmed = true;
  }
  gS.idle.configure(s);
  gS.wake = true;
  IOLockWakeup(gLock, &gS, false);
  const bool broken = gS.idle.broken();
  const uint32_t rearms = gS.idleStats.rearms;
  IOLockUnlock(gLock);
  if (rearmed) note("idle: re-armed after a failure (%u of %u)", rearms, idle::kMaxRearms);
  note("idle: settings bits %u idle %u Hz dark %u Hz idle-ms %u deep-ms %u (sysctl)%s", s.bits, s.idleHz, s.darkHz, s.idleMs, s.deepMs,
       broken ? "; the idle refresh is off for this boot after a failure" : "");
  return 0;
}

void appendf(char *text, size_t cap, size_t &n, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
void appendf(char *text, size_t cap, size_t &n, const char *fmt, ...)
{
  if (n >= cap) return;
  va_list ap;
  va_start(ap, fmt);
  const int k = vsnprintf(text + n, cap - n, fmt, ap);
  va_end(ap);
  if (k > 0) n += size_t(k);
}

int idleStateSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  char text[1800];
  size_t n = 0;
#define add(...) appendf(text, sizeof text, n, __VA_ARGS__)
  if (!gLock) {
    add("state=off why=%s", gIdleRefusal ? gIdleRefusal : "no worker");
  } else {
    IOLockLock(gLock);
    const uint64_t now = nowMs();
    const idle::Settings s = gS.idle.settings();
    const idle::Controller::Decision d = gS.idle.decide(now);
    const idle::Stats st = gS.idleStats;
    add("state=%s bits=%u hz=%u target=%u idle_hz=%u dark_hz=%u idle_ms=%u deep_ms=%u display=%s armed=%u", gIdleRefusal ? "refused"
        : gS.idle.broken() ? "broken" : s.bits ? "on" : "off", s.bits, gS.idle.hz(), d.hz, s.idleHz, s.darkHz, s.idleMs, s.deepMs,
        gS.idle.displayOn() ? "on" : "off", unsigned(gS.idle.armed()));
    add(" initial_window_retries=%u", __atomic_load_n(&gInitialWindowRetries, __ATOMIC_RELAXED));
    add(" content_frames=%u", gS.idle.contentFrames(now));   // swaps in the last second (bit 3's measure, capped at 66)
    add(" dark_idle=%u", unsigned(gS.idle.darkIdle()));   // piano-dark-idle bit 0 holds: 10 Hz while dark (machdep.piano_dark_idle_state)
    add(" transitions=%u downs=%u ups=%u failures=%u retries=%u last=%s last_us=%u last_up_us=%u max_up_us=%u last_down_us=%u",
        st.transitions, st.downs, st.ups, st.failures, st.retries, idle::reasonName(st.lastReason), st.lastUs, st.lastUpUs, st.maxUpUs,
        st.lastDownUs);
    add(" display_on_waits=%u display_on_timeouts=%u last_display_on_wait_us=%u frames=%llu inputs=%llu activity=%s",
        st.displayOnWaits, st.displayOnTimeouts, st.lastDisplayOnWaitUs, (unsigned long long)gS.idle.frames(),
        (unsigned long long)gS.idle.inputs(), idle::reasonName(gS.idle.lastActivityReason()));
    unsigned rates[idle::RateClock::kRates + 1];
    const unsigned k = gS.rateClock.rates(rates, idle::RateClock::kRates + 1);
    for (unsigned i = 0; i < k; ++i) add(" ms_at_%u=%llu", rates[i], (unsigned long long)gS.rateClock.ms(rates[i], now));
    if (gS.rateClock.otherMs()) add(" ms_other=%llu", (unsigned long long)gS.rateClock.otherMs());
    add(" why=\"%s\"", gIdleRefusal ? gIdleRefusal : st.lastWhy);
    // The last failure, kept for the boot, and a counter per reason (the kernel log ring can lose the console line).
    const idle::Failure &f = st.fail;
    add(" rollbacks_in_row=%u/%u rearms=%u/%u fail_reason=\"%s\" fail_restore=\"%s\" fail_outcome=%s fail_decision=%s fail_step=%u->%u fail_rate_mhz=%llu "
        "fail_frames=%u/%u fail_period_us=%u fail_us=%u fail_underruns=%#x fail_flush=%#x fail_age_ms=%llu",
        gIdleRollbacks, kIdleMaxRollbacks, st.rearms, idle::kMaxRearms, f.why, f.restoreWhy, idle::outcomeName(f.outcome), idle::reasonName(f.reason), f.from, f.to,
        (unsigned long long)f.milliHz, f.frames[0], f.frames[1], f.periodUs, f.us, f.underruns, f.pendingFlush,
        (unsigned long long)(f.atMs ? now - f.atMs : 0));
    add(" fail_counts=\"");
    for (unsigned i = 0; i < st.countsUsed; ++i) add("%s%s:%u", i ? "; " : "", st.counts[i].why, st.counts[i].n);
    if (st.otherFailures) add("; other:%u", st.otherFailures);
    add("\"");
    IOLockUnlock(gLock);
  }
#undef add
  if (n >= sizeof text) n = sizeof text - 1;
  return SYSCTL_OUT(req, text, n + 1);
}

void registerIdleSysctls()
{
  static struct sysctl_oid oids[6];
  static bool registered = false;
  if (registered) return;
  registered = true;
  struct Row {
    const char *name, *descr;
    int field;
  };
  static const Row rows[] = {
    {"piano_dpu_idle_refresh", "PianoDpu idle refresh bits: 1 display off, 2 lit static, 4 burst rule, 8 content rate (0 off)", kIdleBits},
    {"piano_dpu_idle_hz", "PianoDpu idle refresh: the lit static rate (10..120, a 120 Hz VFP-family rate)", kIdleHz},
    {"piano_dpu_idle_dark_hz", "PianoDpu idle refresh: the display-off rate (10..120, a 120 Hz VFP-family rate)", kIdleDarkHz},
    {"piano_dpu_idle_ms", "PianoDpu idle refresh: ms without frames or input before the static rate (100..600000)", kIdleMs},
    {"piano_dpu_idle_deep_ms", "PianoDpu idle refresh: 0, or ms at 60 Hz before a lower idle rate (0..600000)", kIdleDeepMs},
  };
  for (unsigned i = 0; i < 5; ++i) {
    struct sysctl_oid &o = oids[i];
    bzero(&o, sizeof o);
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_arg2 = rows[i].field;
    o.oid_name = rows[i].name;
    o.oid_handler = idleSettingSysctl;
    o.oid_fmt = "I";
    o.oid_descr = rows[i].descr;
    o.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&o);
  }
  struct sysctl_oid &o = oids[5];
  bzero(&o, sizeof o);
  o.oid_parent = &sysctl__machdep_children;
  o.oid_number = OID_AUTO;
  o.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  o.oid_name = "piano_dpu_idle_state";
  o.oid_handler = idleStateSysctl;
  o.oid_fmt = "A";
  o.oid_descr = "PianoDpu idle refresh state: rate, target, transitions, last reason, time at each rate (read only)";
  o.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&o);
}

IOReturn requestMode(uintptr_t hz, unsigned *verified, modes::ModeCall *call)
{
  const bool runtime = call && call->runtime;
  if (call) call->dynamicReady = false;
  if (verified) *verified = 0;
  if (!gA.modesEnabled() || (runtime && (!gA.dynamicRefresh || gA.directScanout || !modes::dynamicRate(call->previousHz))) ||
      !modes::admitsRate(hz, gA.modeHz, runtime))
    return kIOReturnUnsupported;
  if (!gLock) return kIOReturnNotReady;
  IOLockLock(gLock);
  IOReturn status = kIOReturnSuccess;
  if (!gS.modeReady || (runtime && !gS.dynamicReady)) {
    status = kIOReturnNotReady;
  } else {
    // Bound waiting for the worker to relinquish the slice state. No hardware
    // request is queued, and a timeout therefore needs no late cleanup.
    uint64_t deadline;
    clock_interval_to_deadline(runtime ? modes::kModeWaitMs : 500, kMillisecondScale, &deadline);
    if (runtime) ++gS.modeWaiters;
    while (!flipPresentationQuarantined() &&
           (gS.owner == SliceOwner::worker || (gS.owner == SliceOwner::idle && (gS.panelWant >= 0 || gS.nightShiftPower >= 0)) ||
            (runtime && (gS.owner == SliceOwner::modeCaller || gS.panelBusy)))) {
      if (IOLockSleepDeadline(gLock, &gS, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
        status = kIOReturnTimeout;
        break;
      }
    }
    if (runtime) --gS.modeWaiters;
  }
  if (status == kIOReturnSuccess) {
    if (flipPresentationQuarantined())
      status = kIOReturnOffline;
    else if (gS.owner != SliceOwner::idle)
      status = kIOReturnBusy;
    else if (!runtime && gS.dynamicReady && gHz != gA.modeHz)
      status = kIOReturnBusy;  // an established 60 Hz contract uses the runtime selector to get back to 120
  }
  if (status != kIOReturnSuccess) {
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    return status;
  }
  gS.owner = SliceOwner::modeCaller;
  IOLockUnlock(gLock);

  if (!runtime) idleRestoreForModeCall();   // the mode call verifies the published rate: never below it
  const bool preparePair = !runtime && call && gA.dynamicRefresh && !gA.directScanout;
  status = doModeSwitch(unsigned(hz), runtime ? call->previousHz : 0, preparePair);

  IOLockLock(gLock);
  if (!runtime && (status != kIOReturnSuccess || gHz != idle::kHighHz)) {
    gS.dynamicReady = false;
    gS.idle.holdFixed(gHz);
  }
  if (!runtime && status == kIOReturnSuccess && !gIdleRefusal && !gS.idle.armed() && gHz == idle::kHighHz) {
    // The macOS contract is established at 120 Hz: from here the idle refresh may lower the rate.
    const uint64_t now = nowMs();
    gS.idle.arm(now);
    gS.rateClock.start(gHz, now);
    gS.idle.applied(gHz);
  }
  if (preparePair && gHz == modes::kInheritedModeHz && (!gA.nightShift || gNightShiftVerified) && status == kIOReturnSuccess) gS.dynamicReady = true;
  if (call) call->dynamicReady = gS.dynamicReady && gModeFailure == kIOReturnSuccess && !flipPresentationQuarantined();
  if (verified && (status == kIOReturnSuccess || status == kIOReturnAborted)) *verified = gHz;
  gS.owner = SliceOwner::idle;
  IOLockWakeup(gLock, &gS, false);
  IOLockUnlock(gLock);
  return status;
}

// ------------------------------------------------------------------------------------------------------------- B1e
void logPanel(const char *what, const panel::Result &r)
{
  if (r.engines.latch.flush || r.power[0].attempted || r.power[1].attempted || r.videoDisplayOn.command)
    note("panel: %s: pixel latch %08x (dsc %x, pipes %x, lms %x) latched in %d us; power mode before 0x11 %02x (%s), after 0x29 %02x (%s); "
         "video-mode 0x29 %s", what, r.engines.latch.flush, r.engines.latch.dscFlush, r.engines.latch.pipes, r.engines.latch.lms,
         r.engines.pixelUs, unsigned(r.power[0].mode), r.power[0].attempted ? r.power[0].why : "not read", unsigned(r.power[1].mode),
         r.power[1].attempted ? r.power[1].why : "not read", r.videoDisplayOn.command ? r.videoDisplayOn.why : "not sent");
  note("panel: %s: %s (step %u)%s; dcs %02x %s in %u us%s, %02x %s in %u us; engines intf1 %d us intf2 %d us status %x/%x%s; at %llu/%llu/"
       "%llu/%llu ms",
       what, r.ok ? "ok" : r.why, r.step, r.restored ? ", the panel brought back" : "", r.dcs[0].command, r.dcs[0].ok ? "sent" : "not sent",
       r.dcs[0].doneUs, r.dcs[0].waitedBlanking ? " (front porch)" : "", r.dcs[1].command, r.dcs[1].ok ? "sent" : "not sent", r.dcs[1].doneUs,
       r.engines.us[0], r.engines.us[1], r.engines.status[0], r.engines.status[1], r.engines.rate.lockstep ? ", counting in lockstep" : "",
       (unsigned long long)(r.tUs[0] / 1000), (unsigned long long)(r.tUs[1] / 1000), (unsigned long long)(r.tUs[2] / 1000),
       (unsigned long long)(r.tUs[3] / 1000));
  if (r.replay.attempted)
    note("panel: %s: on-command %u/%u records%s%s; pps %s", what, r.replay.sent, r.replay.wanted,
         r.replay.ok() ? ", all sent" : ", stopped at record: ", r.replay.ok() ? "" : r.replay.fail.why,
         r.pps.command ? r.pps.why : "not attempted");
}

// The options of the next transition, from machdep.piano_dpu_panel (live).
void refreshPanelOptions()
{
  const unsigned mode = __atomic_load_n(&gPanelMode, __ATOMIC_RELAXED);
  gPanelOptions.fullLatch = !(mode & kPanelModeLegacyLatch);
  gPanelOptions.powerRead = (mode & kPanelModeRead) != 0;
  gPanelOptions.videoDisplayOn = (mode & kPanelModeVideoOn) != 0;
  gPanelOptions.replay = (mode & kPanelModeReplay) != 0;
  gPanelOptions.rateHz = gHz;
}

const char *panelSleepDecline()
{
  return panel::panelSleepDecline(__atomic_load_n(&gPanelMode, __ATOMIC_RELAXED), gDarkIdle.mask() & pianodark::kBitDisplay,
                                  __atomic_load_n(&gHz, __ATOMIC_RELAXED));
}

panel::TraceRing *beginPanelTrace()
{
  if (!gA.panelTrace || !gPanelTrace) return nullptr;
  gPanelTrace->reset();
  return gPanelTrace;
}

void finishPanelTrace(panel::TraceRing *trace, bool on, const panel::Result &r)
{
  if (!trace) return;
  gPanelReport.pending = true;
  gPanelReport.on = on;
  gPanelReport.ok = r.ok;
  gPanelReport.restored = r.restored;
  ++gPanelReport.serial;
  gPanelReport.ctl = unsigned(gPath.ctl);
  gPanelReport.step = r.step;
  gPanelReport.dcs[0] = r.dcs[0];
  gPanelReport.dcs[1] = r.dcs[1];
  gPanelReport.dsiBeforeReset[0] = r.dsiBeforeReset[0];
  gPanelReport.dsiBeforeReset[1] = r.dsiBeforeReset[1];
  gPanelReport.power[0] = r.power[0];
  gPanelReport.power[1] = r.power[1];
  gPanelReport.latch = r.engines.latch;
  gPanelReport.pixelUs = r.engines.pixelUs;
  gPanelReport.mode = __atomic_load_n(&gPanelMode, __ATOMIC_RELAXED);
  gPanelReport.replay = r.replay;
  gPanelReport.pps = r.pps;
}

void publishPanelTrace()
{
  PanelTraceReport &report = gPanelReport;
  if (!report.pending || !gPanelTrace) return;
  report.pending = false;
  const unsigned count = gPanelTrace->size();
  char line[224];
  OSData *dump = OSData::withCapacity((count + 6) * sizeof line);
  bool complete = dump != nullptr;
  auto emit = [&] {
    note("%s", line);
    complete = complete && dump->appendBytes(line, unsigned(strlen(line))) && dump->appendBytes("\n", 1);
  };
  snprintf(line, sizeof line, "m5 %u %s ctl%u ok=%u step=%u restored=%u rows=%u dropped=%u", report.serial,
           report.on ? "wake" : "off", report.ctl, unsigned(report.ok), report.step, unsigned(report.restored),
           count, gPanelTrace->total - count);
  emit();
  if (report.on) {
    snprintf(line, sizeof line, "m5 %u pre-reset status=%08x/%08x video-only=%u mode=%u latch=%08x dsc-flush=%x pipes=%x lms=%x "
             "latched-us=%d", report.serial, report.dsiBeforeReset[0], report.dsiBeforeReset[1], unsigned(gPanelOptions.videoOnly),
             report.mode, report.latch.flush, report.latch.dscFlush, report.latch.pipes, report.latch.lms, report.pixelUs);
    emit();
    for (unsigned k = 0; k < 2; ++k) {
      const panel::PowerRead &pm = report.power[k];
      if (!pm.attempted) continue;
      snprintf(line, sizeof line, "m5 %u power-mode %s: %s raw=%08x type=%02x mode=%02x (booster %u sleep-out %u normal %u display-on %u) "
               "us=%u hung=%u", report.serial, k ? "after-29" : "before-11", pm.why, pm.raw, unsigned(pm.type), unsigned(pm.mode),
               (pm.mode >> 7) & 1u, (pm.mode >> 4) & 1u, (pm.mode >> 3) & 1u, (pm.mode >> 2) & 1u, pm.us, unsigned(pm.hung));
      emit();
    }
  }
  for (const panel::Sent &s : report.dcs) {
    if (!s.command) continue;
    snprintf(line, sizeof line,
             "m5 %u dcs %02x trig=%u done=%x us=%u porch=%u intr=%08x/%08x ack=%x:%08x/%08x>%x:%08x/%08x fifo=%08x/%08x>%08x/%08x",
             report.serial, unsigned(s.command), unsigned(s.triggerAttempted), s.dmaDoneMask(), s.doneUs,
             unsigned(s.waitedBlanking), s.intrPoll[0], s.intrPoll[1], s.ackBeforeMask, s.before[0].ack, s.before[1].ack,
             s.ackAfterMask, s.ackAfter[0], s.ackAfter[1], s.before[0].fifo, s.before[1].fifo, s.fifoAfter[0], s.fifoAfter[1]);
    emit();
    if (!report.on) continue;
    const auto &a = s.before[0], &b = s.before[1];
    snprintf(line, sizeof line, "m5 %u host %02x ctrl=%08x/%08x status=%08x/%08x lane=%08x/%08x clk=%08x/%08x",
             report.serial, unsigned(s.command), a.ctrl, b.ctrl, a.status, b.status, a.lane, b.lane, a.clocks, b.clocks);
    emit();
  }
  if (report.on && report.replay.attempted) {
    snprintf(line, sizeof line, "m5 %u on-command %u/%u failed=%d pps=%02x trig=%u done=%x us=%u", report.serial,
             report.replay.sent, report.replay.wanted, report.replay.failedAt, unsigned(report.pps.command),
             unsigned(report.pps.triggerAttempted), report.pps.dmaDoneMask(), report.pps.doneUs);
    emit();
  }
  for (unsigned i = 0; i < count; ++i) {
    const panel::TraceSample &s = gPanelTrace->at(i);
    const unsigned row = gPanelTrace->total - count + i;
    const char *step = panel::traceStepName(s.step);
    if (panel::isHostTraceStep(s.step)) {
      const panel::TraceHost &a = s.host[0], &b = s.host[1];
      snprintf(line, sizeof line,
               "m5 %u host %s row=%u us=%llu ctrl=%08x/%08x status=%08x/%08x fifo=%08x/%08x lane=%08x/%08x clk=%08x/%08x",
               report.serial, step, row, (unsigned long long)s.us,
               a.ctrl, b.ctrl, a.status, b.status, a.fifo, b.fifo, a.lane, b.lane, a.clk, b.clk);
    } else {
      const panel::TraceTiming &t = s.timing;
      const panel::TraceLink &a = t.link[0], &b = t.link[1];
      snprintf(line, sizeof line, "m5 %u %u %llu %s %c %08x/%08x/%08x/%08x %08x/%08x/%08x/%08x %08x/%08x/%08x/%08x",
               report.serial, row, (unsigned long long)s.us, step, s.boundary ? 'B' : 'P',
               a.en, a.status, a.frame, a.line, b.en, b.status, b.frame, b.line, t.top, t.active, t.flush, t.intfFlush);
    }
    emit();
  }
  if (!complete || !gService->setProperty("piano-dpu-panel-trace", dump))
    note("m5 %u: could not publish piano-dpu-panel-trace", report.serial);
  if (dump) dump->release();
}

bool panelSleep()
{
  if (gAsleep || gPanelBroken) return false;
  if (!flipPanelBegin(gA.directScanout)) return false;
  const LivePath live = readPath(gIo, gA.ahbVote == 1);
  if (!live.ok || live.ctl != gPath.ctl) {
    flipPanelEnd(false);
    note("panel: sleep refused: scanout path changed (%s, ctl%d)", live.why, live.ctl);
    return false;
  }
  gPath = live;
  refreshPanelOptions();
  panel::TraceRing *trace = beginPanelTrace();
  const panel::Result r = panel::panelOff(gIo, gPath, gPanelOptions, trace);
  finishPanelTrace(trace, false, r);
  logPanel(gPanelOptions.engines ? "sleep (DCS 28/10, master-first CTL handoff)" : "sleep (DCS 28/10)", r);
  if (r.ok) {
    gAsleep = true;
    gEnginesStopped = r.enginesStopped;
    gPanelFetch = r.fetch;
    ++gSleeps;
  } else {
    gPanelBroken = true;
    gPanelUnsafe = !r.safeAwake && !r.restored;
    note("panel: sleep off for this boot");
  }
  flipPanelEnd(gAsleep || gPanelUnsafe);
  publish();
  return r.ok;
}

bool panelWake()
{
  if (flipPresentationQuarantined()) return false;
  if (!gAsleep || gPanelUnsafe) return !gPanelUnsafe;
  if (gEnginesStopped) {
    // piano-dark-idle bit 1: the GPU's DDR vote may follow the stopped scan-out's floor. Raised for the rate the restart scans at
    // before the first fetch (as doIdleSwitch does before an up-switch, with no lock held); the pre-lit point comes after this wake.
    gDarkIdle.value(gHz);
    const IOReturn raised = pianopower::DarkIdle::scanoutRaise(gHz);
    if (raised != kIOReturnSuccess) note("panel: wake: the GPU's DDR vote was not raised for %u Hz first (%#x); waking anyway", gHz, raised);
  }
  if (!flipPanelBegin()) return false;
  const LivePath live = readPath(gIo, gA.ahbVote == 1, gEnginesStopped);
  if (live.ctl != gPath.ctl || (gEnginesStopped && live.intfActive != kDsiIntfSlave) ||
      (live.link[0].dsiCtrl & 3u) != 3u || (live.link[1].dsiCtrl & 3u) != 3u) {
    gPanelBroken = gPanelUnsafe = true;
    gAsleep = gEnginesStopped = false;
    flipPanelEnd(true);
    note("panel: wake refused: DSI video path unavailable (%s, ctl%d)", live.why, live.ctl);
    publish();
    return false;
  }
  refreshPanelOptions();
  panel::TraceRing *trace = beginPanelTrace();
  const panel::Result r = panel::panelOn(gIo, gPath, gPanelOptions, gEnginesStopped, gPanelFetch, trace);
  finishPanelTrace(trace, true, r);
  logPanel(gEnginesStopped ? "wake (DCS 11/29, bonded route and timing)" : "wake (DCS 11/29)", r);
  ++gPanelWakes;
  if (!r.ok) ++gPanelWakeFails;
  gAsleep = false;
  gEnginesStopped = false;
  const bool scanout = r.scanoutRestored && reread("the wake");
  const bool ok = r.ok && scanout;
  gPanelBroken = !ok;
  gPanelUnsafe = !scanout;
  if (ok && gA.pcc) pccUpdate(true, "re-applied at the wake");
  flipPanelEnd(gPanelUnsafe);
  publish();
  return ok;
}

// machdep.piano_dpu_panel (root, 0..15) and machdep.piano_dpu_panel_state (read only).
int panelModeSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gPanelMode, __ATOMIC_RELAXED));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
  if (value < 0 || unsigned(value) > kPanelModeBits) return EINVAL;
  __atomic_store_n(&gPanelMode, unsigned(value), __ATOMIC_RELAXED);
  note("panel: machdep.piano_dpu_panel = %d: sleep %s, wake latch %s, power-mode reads %s, video-mode 0x29 %s, on-command + PPS replay %s",
       value, value & kPanelModeSleep ? "with the display (and piano-dark-idle bit 0)" : "off (backlight only)",
       value & kPanelModeLegacyLatch ? "INTF only (control)" : "the whole pixel path", value & kPanelModeRead ? "on" : "off",
       value & kPanelModeVideoOn ? "on" : "off", value & kPanelModeReplay ? "on" : "off");
  return 0;
}

int panelStateSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  if (req->newptr) return EPERM;
  char text[640];
  const char *decline = panelSleepDecline();
  const PanelTraceReport &r = gPanelReport;
  const int n = snprintf(text, sizeof text,
                         "mode=%u sleep=%s why=\"%s\" state=%s sleeps=%u wakes=%u wake_fails=%u declines=%u last_decline=\"%s\" "
                         "dark_idle_mask=%u hz=%u serial=%u last=%s ok=%u latch=%08x dsc_flush=%x latched_us=%d pm_before=%02x/%s "
                         "pm_after=%02x/%s oncmd=%u/%u pps=%02x/%s",
                         __atomic_load_n(&gPanelMode, __ATOMIC_RELAXED), decline || gPanelBroken ? "no" : "yes",
                         gPanelBroken ? "panel sleep is off for this boot after a failure" : decline ? decline : "ok",
                         gPanelUnsafe ? "fault" : gAsleep ? "asleep" : "awake", gSleeps, gPanelWakes, gPanelWakeFails, gPanelDeclines,
                         gPanelDeclineWhy, gDarkIdle.mask(), gHz, r.serial, r.on ? "wake" : "off", unsigned(r.ok), r.latch.flush,
                         r.latch.dscFlush, r.pixelUs, unsigned(r.power[0].mode), r.power[0].attempted ? r.power[0].why : "-",
                         unsigned(r.power[1].mode), r.power[1].attempted ? r.power[1].why : "-", r.replay.sent,
                         r.replay.attempted ? r.replay.wanted : 0, unsigned(r.pps.command),
                         r.pps.command ? r.pps.why : "-");
  const size_t len = n < 0 ? 0 : size_t(n) >= sizeof text ? sizeof text - 1 : size_t(n);
  text[len] = 0;
  return SYSCTL_OUT(req, text, len + 1);
}

void registerPanelSysctls()
{
  static struct sysctl_oid oids[2];
  static bool registered = false;
  if (registered) return;
  registered = true;
  struct sysctl_oid &m = oids[0];
  bzero(&m, sizeof m);
  m.oid_parent = &sysctl__machdep_children;
  m.oid_number = OID_AUTO;
  m.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  m.oid_name = "piano_dpu_panel";
  m.oid_handler = panelModeSysctl;
  m.oid_fmt = "I";
  m.oid_descr = "PianoDpu panel sleep: 1 sleep with the display (with piano-dark-idle bit 0), 2 INTF-only wake latch (control), "
                "4 DCS power-mode reads at the wake, 8 display-on again in video mode, 16 replay the panel's on-command and PPS "
                "at the wake (M5 grey wake)";
  m.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&m);
  struct sysctl_oid &st = oids[1];
  bzero(&st, sizeof st);
  st.oid_parent = &sysctl__machdep_children;
  st.oid_number = OID_AUTO;
  st.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
  st.oid_name = "piano_dpu_panel_state";
  st.oid_handler = panelStateSysctl;
  st.oid_fmt = "A";
  st.oid_descr = "PianoDpu panel sleep state: mode, gate, counts, the last transition's latch and power-mode reads (read only)";
  st.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&st);
}

void panelStart()
{
  gPanelOptions.lowPower = !gA.panelHs;
  gPanelOptions.engines = gA.panelEngines != 0;
  gPanelOptions.videoOnly = gA.panelVideoOnly;
  __atomic_store_n(&gPanelMode, gA.panelMode, __ATOMIC_RELAXED);
  refreshPanelOptions();
  registerPanelSysctls();
  for (unsigned l = 0; l < 2; ++l) {
    const uint32_t trig = gIo.rd(dsiReg(l, kDsiTrigCtrl));
    note("panel: dsi%u command path: ctrl %08x status %08x fifo %08x cmd-dma %08x dma1 %08x length %08x trig %08x (dma trigger %u%s, %s) "
         "intr %08x tpg %08x ack %08x",
         l, gIo.rd(dsiReg(l, kDsiCtrl)), gIo.rd(dsiReg(l, kDsiStatus0)), gIo.rd(dsiReg(l, kDsiFifoStatus)), gIo.rd(dsiReg(l, kDsiCmdDmaCtrl)),
         gIo.rd(dsiReg(l, kDsiDmaCtrl1)), gIo.rd(dsiReg(l, kDsiDmaLength)), trig, trig & 7u, (trig & 7u) == 4 ? " software" : " NOT software",
         (trig >> 12) & 1u ? "DMA blocked within the frame" : "no block: triggered in the front porch", gIo.rd(dsiReg(l, kDsiIntrCtrl)),
         gIo.rd(dsiReg(l, kDsiTpgCtrl)), gIo.rd(dsiReg(l, kDsiAckErr)));
  }
  note("panel: piano-dpu-panel=1: sleep with the display (%s DCS, %s); nothing of the panel's reset or supplies is touched; "
       "machdep.piano_dpu_panel = %u (piano-dpu-panel-mode), video-only %u; sleeps only with piano-dark-idle bit 0 (now %s)",
       gPanelOptions.lowPower ? "low-power" : "high-speed", gPanelOptions.engines ? "then the timing engines stopped" : "the engines keep running",
       gA.panelMode, unsigned(gPanelOptions.videoOnly), gDarkIdle.mask() & pianodark::kBitDisplay ? "on" : "off or not yet published");
  if (gA.panelTest && gA.level >= 2) {
    note("panel: standalone test skipped with flips enabled; use display power");
    return;
  }
  for (unsigned k = 0; k < gA.panelTest && !gPanelBroken; ++k) {
    const bool slept = panelSleep();
    publishPanelTrace();
    if (!slept) break;
    IOSleep(5000);
    const bool woke = panelWake();
    if (woke && gA.nightShift) nightShiftUpdate(true, "panel wake");
    publishPanelTrace();
    if (!woke) break;
    IOSleep(5000);
    note("panel: test cycle %u of %u done", k + 1, gA.panelTest);
  }
}

// ------------------------------------------------------------------------------------------------------------- the worker
void serve()
{
  uint64_t nextAlive = nowMs() + 600000;
  uint32_t publishedMatrices = 0, publishedCorrections = 0;
  for (;;) {
    IOLockLock(gLock);
    while (gS.owner == SliceOwner::modeCaller) IOLockSleep(gLock, &gS, THREAD_UNINT);
    uint64_t due = nextAlive;
    const uint64_t now = nowMs();
    const refresh::Policy::Decision d0 = gS.policy.decide(now);
    const bool autoRefresh = gA.refresh == kRefreshAuto && !gRefreshBroken && !gAsleep && !gPanelUnsafe && !gDisplayOff;
    const bool colorRetry = gA.nightShift && !gPccBroken && !gDisplayOff && !gAsleep && !gPanelUnsafe &&
                            !flipPresentationQuarantined();
    if (autoRefresh && d0.nextMs && d0.nextMs < due) due = d0.nextMs;
    if (autoRefresh && d0.hz != gHz && gRefreshRetryMs > now && gRefreshRetryMs < due) due = gRefreshRetryMs;
    if (colorRetry && gNightShiftReplay.due && gNightShiftReplay.due < due) due = gNightShiftReplay.due;
    bool idleNow = false;   // the idle refresh wants another rate now (idleStep below), or at its next decision time
    if (!gIdleRefusal) {
      const idle::Controller::Decision di = gS.idle.decide(now);
      const unsigned want = gS.idle.broken() ? (gIdleRecover ? idle::kHighHz : gHz) : di.hz;
      if (want != gHz) {
        if (now >= gIdleRetryMs) idleNow = true;
        else if (gIdleRetryMs < due) due = gIdleRetryMs;
      } else if (di.nextMs && di.nextMs < due) {
        due = di.nextMs;
      }
    }
    if (!gS.wake && !idleNow && !(autoRefresh && d0.hz != gHz && now >= gRefreshRetryMs)) {
      if (due > now) {
        uint64_t deadline = 0;
        clock_interval_to_deadline(uint32_t(due - now), kMillisecondScale, &deadline);
        IOLockSleepDeadline(gLock, &gS, deadline, THREAD_UNINT);
      }
    }
    while (gS.owner == SliceOwner::modeCaller || (gS.modeWaiters && gS.panelWant < 0 && gS.nightShiftPower < 0))
      IOLockSleep(gLock, &gS, THREAD_UNINT);
    gS.owner = SliceOwner::worker;
    gS.wake = false;
    const int want = gS.panelWant;
    gS.panelWant = -1;
    const int nightShiftPower = gS.nightShiftPower;
    gS.nightShiftPower = -1;
    const bool nightShiftDirty = gS.nightShiftDirty, modeSet = gS.modeSet;
    const uint32_t nightMatrices = gS.nightMatrixCalls, nightCorrections = gS.nightCorrectionCalls;
    gS.nightShiftDirty = gS.modeSet = false;
    const bool colorDirty = gS.colorDirty, matrixLog = gS.matrixLog;
    uint64_t raw[9];
    memcpy(raw, gS.lastRaw, sizeof raw);
    const uint32_t function = gS.lastFunction, arg = gS.lastArg, calls = gS.matrixCalls;
    const bool matrixOk = gS.lastMatrixOk;
    const char *matrixWhy = gS.lastMatrixWhy;
    gS.matrixLog = false;
    const bool gammaLog = gS.gammaLog;
    const uint32_t gammaCalls = gS.gammaCalls, gammaWords = gS.gammaWords, gammaWorst = gS.gammaWorstMilli;
    const char *gammaWhy = gS.lastGammaWhy;
    gS.gammaLog = false;
    const refresh::Policy::Decision d = gS.policy.decide(nowMs());
    IOLockUnlock(gLock);

    if (matrixLog && (calls <= 30 || !matrixOk))
      note("pcc: matrix call %u: function %u arg %#x: %016llx %016llx %016llx | %016llx %016llx %016llx | %016llx %016llx %016llx: %s",
           calls, function, arg, (unsigned long long)raw[0], (unsigned long long)raw[1], (unsigned long long)raw[2],
           (unsigned long long)raw[3], (unsigned long long)raw[4], (unsigned long long)raw[5], (unsigned long long)raw[6],
           (unsigned long long)raw[7], (unsigned long long)raw[8], matrixOk ? "taken" : matrixWhy);
    if (gammaLog && gammaCalls <= 30)
      note("pcc: gamma call %u: %u words: %s (worst deviation from scaled ramps %u/1000)", gammaCalls, gammaWords, gammaWhy, gammaWorst);
    // y12m merge (M4 + M5): the panel transition first (M5a), the colour after it (M4's Night Shift replay on a good wake, before the
    // synchronous caller is released, so the display comes back with its PCC), then the result handed to the waiting copy thread
    bool panelOk = true;
    if (want >= 0 && gA.panel) panelOk = want ? panelWake() : gAsleep || panelSleep();
    if (colorDirty && gA.pcc) pccUpdate(false, "macOS's matrices");
    if (gA.nightShift) {
      if (nightShiftPower >= 0) gDisplayOff = !nightShiftPower;
      const bool wake = nightShiftPower == 1 || (want == 1 && panelOk);
      if ((want != 1 || panelOk) && (wake || modeSet || nightShiftDirty || (colorRetry && gNightShiftReplay.ready(nowMs()))))
        nightShiftUpdate(wake || modeSet, wake ? "display wake" : modeSet ? "display mode set" : "colour update");
      if (nightMatrices != publishedMatrices) {
        gService->setProperty("piano-dpu-night-shift-matrix-calls", nightMatrices, 32);
        publishedMatrices = nightMatrices;
      }
      if (nightCorrections != publishedCorrections) {
        gService->setProperty("piano-dpu-night-shift-correction-calls", nightCorrections, 32);
        publishedCorrections = nightCorrections;
      }
    }
    if (want >= 0 && gA.panel) {
      IOLockLock(gLock);
      const bool undoLateSleep = gS.panelGate.undoLateSleep(want, gAsleep);
      if (want && !panelOk) gS.panelGate.latchFallback();
      if (!gS.panelGate.fallback) {
        gS.panelGate.ready = !gPanelBroken;
        gS.panelGate.wakePending = gPanelBroken && !want;
      }
      gS.panelResult = panelOk ? kIOReturnSuccess : kIOReturnIOError;
      gS.panelDone = true;
      IOLockWakeup(gLock, &gS.panelDone, false);
      IOLockUnlock(gLock);
      publishPanelTrace();
      if (undoLateSleep) {
        // The copy worker is already on backlight-only power. Restore a late sleep on this worker.
        note("panel: sleep finished after its reply deadline; attempting one wake");
        panelWake();
        publishPanelTrace();
      }
    }
    if (gA.refresh == kRefreshAuto && !gRefreshBroken && !gAsleep && !gPanelUnsafe && !gDisplayOff &&
        d.hz != gHz && nowMs() >= gRefreshRetryMs) {
      const bool ok = doSwitch(d.hz, d.hz == 60 ? "idle" : "swaps");
      IOLockLock(gLock);
      if (ok) gS.policy.applied(gHz, nowMs());
      IOLockUnlock(gLock);
    }
    idleStep();   // after the colour: a display wake's Night Shift replay comes first, then the rate the backlight waits for
    if (nowMs() >= nextAlive) {
      nextAlive = nowMs() + 600000;
      IOLockLock(gLock);
      const uint64_t swaps = gS.policy.swaps();
      const uint32_t mc = gS.matrixCalls, gc = gS.gammaCalls, pc = gS.panelCalls;
      const bool refreshOff = gA.modesEnabled() ? !gS.modeReady || gModeFailure != kIOReturnSuccess : gRefreshBroken;
      IOLockUnlock(gLock);
      note("slices: alive: refresh %u Hz%s (%u switches, %u failed, %llu swaps); pcc %u applies (%u failed, %u matrix calls, %u gamma "
           "calls); panel %s (%u sleeps, %u calls); %llu loads %llu stores %u refused %u map failures",
           gHz, refreshOff ? " (off)" : "", gSwitches, gSwitchFailures, (unsigned long long)swaps, gPccApplies, gPccFailures, mc, gc,
           gAsleep ? "asleep" : "awake", gSleeps, pc, (unsigned long long)gLoads, (unsigned long long)gStores, gRefused, gMapFailures);
      if (!gIdleRefusal) {
        IOLockLock(gLock);
        const idle::Stats st = gS.idleStats;
        const unsigned bits = gS.idle.settings().bits;
        const bool idleBroken = gS.idle.broken();
        IOLockUnlock(gLock);
        note("idle: alive: bits %u%s, %u Hz, %u transitions (%u down, %u up, max up %u us), %u failures, %u retries", bits,
             idleBroken ? " (off after a failure)" : "", gHz, st.transitions, st.downs, st.ups, st.maxUpUs, st.failures, st.retries);
      }
    }
    IOLockLock(gLock);
    gS.owner = SliceOwner::idle;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
  }
}

void worker(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-dpu-slices");
  piano_dpu_slices_stage = 1;
  // The survey first (<= 120 s): its stages 1..5; B1b (piano-dpu=2) goes on with 6..8 (negative when a flip step failed: not ours).
  const int readyStage = (gA.panel || gA.modesEnabled()) && gA.level >= 2 ? 8 : 5;
  for (unsigned i = 0; i < 1200 && piano_dpu_stage >= 0 && piano_dpu_stage < readyStage; ++i) IOSleep(100);
  if ((piano_dpu_stage >= 0 && piano_dpu_stage < readyStage) || (piano_dpu_stage < 0 && piano_dpu_stage > -6)) {
    piano_dpu_slices_stage = -1;
    note("slices: off: the survey failed at stage %d", -piano_dpu_stage);
    return;
  }
  piano_dpu_slices_stage = 2;
  if (!premap()) {
    piano_dpu_slices_stage = -2;
    note("slices: off: a register page did not map (%u mapped)", gPageCount);
    return;
  }
  const LivePath p = readPath(gIo, gA.ahbVote == 1);
  note("slices: path: %s; ctl%d (top %08x intf %x master %x) lms %02x dspps %x; intf1 en %x status %x frame %u, intf2 en %x status %x "
       "frame %u",
       p.why, p.ctl, p.ctlTop, p.intfActive, p.intfMaster, p.lms, p.dspps, p.link[0].en, p.link[0].status, p.link[0].frame,
       p.link[1].en, p.link[1].status, p.link[1].frame);
  if (!p.ok) {
    piano_dpu_slices_stage = -2;
    note("slices: off: %s (nothing written)", p.why);
    return;
  }
  gPath = p;
  gHz = p.link[0].vtotal == kVtotal60 ? 60 : 120;
  bool modeReady = false;
  if (gA.modesEnabled()) {
    const uint32_t id = gIo.rd(kTlmm + uint64_t(kPanelIdGpio) * kTlmmStride + 4);
    if (id != UINT32_MAX) {
      const modes::LinkLive live[] = {modes::readTiming(gIo, gPath.link[0], 0), modes::readTiming(gIo, gPath.link[1], 1)};
      gHz = modes::classify(live).hz;
      gBoe = (id & 1u) != 0;
      modeReady = true;
      note("mode: piano-dpu-modes=%u, %s, %s, DSI timing shadow %s",
           gA.modeHz == modes::kBootModeHz ? 1u : gA.modeHz, panelModule(id), rateOrder(id),
           refresh::dbName(refresh::Db(gA.refreshDb)));
    } else {
      note("mode: panel ID unavailable; switching off");
    }
  }
  if (gA.modesEnabled()) {
    gIdleRefusal = !modeReady ? "the M3 mode path is not ready (no panel ID)" : gA.idleRefusal();
    IOLockLock(gLock);
    gS.idle.configure(gA.idle);
    IOLockUnlock(gLock);
    registerIdleSysctls();
    gDarkIdle.start(pianodark::kSlotDpu, darkIdleChanged, nullptr);   // piano-dark-idle bit 0 (machdep.piano_dark_idle)
    note("idle: piano-dpu-idle-refresh=%u (idle %u Hz after %u ms, deep %u ms, dark %u Hz): %s; machdep.piano_dpu_idle_* registered",
         gA.idle.bits, gA.idle.idleHz, gA.idle.idleMs, gA.idle.deepMs, gA.idle.darkHz,
         gIdleRefusal ? gIdleRefusal : "armed at the first verified 120 Hz mode call");
  }
  const bool refreshWrites = gA.refresh && gA.refresh != kRefreshPlan;
  bool countEn = true;
  if (gA.panel) {
    const CounterInit init = initCounters(gIo, gPath);
    countEn = init.enabled;
    gPanelBroken = !init.moving;
    note("panel: INTF counters: count-en %x/%x -> %x/%x; %s", p.link[0].countEn, p.link[1].countEn,
         gPath.link[0].countEn, gPath.link[1].countEn,
         init.moving ? "both frame and line counters advance" : "could not verify counter motion on both links; panel sleep off");
  } else if (refreshWrites) {
    countEn = countersOn(gIo, gPath);
  }
  if (refreshWrites && !countEn) {
    note("refresh: INTF counter enables did not read back (count-en %x/%x): refresh off", gPath.link[0].countEn, gPath.link[1].countEn);
    gRefreshBroken = true;
  }
  if (gA.pcc) {
    piano_dpu_slices_stage = 3;
    pccStart();
  }
  if (gA.nightShift) {
    gNightShiftVerified = pcc::capturePanelPcc(gIo, gPath, gNightShiftBase);
    gPccBroken = !gNightShiftVerified;
    gNightShiftLast = gNightShiftBase;
    gService->setProperty("piano-dpu-night-shift-matrix-calls", uint64_t(0), 32);
    gService->setProperty("piano-dpu-night-shift-correction-calls", uint64_t(0), 32);
    note("night shift: %s", gPccBroken ? "PCC base unavailable for DSPP0/1" : "captured base PCC for DSPP0/1");
  }
  if (gA.refresh) {
    piano_dpu_slices_stage = 4;
    refreshStart();
  } else {
    gRefreshBroken = true;
  }
  if (gA.panel && !gPanelBroken) {
    piano_dpu_slices_stage = 5;
    panelStart();
  }
  piano_dpu_slices_stage = 6;
  const char *refreshState = gRefreshBroken ? "off" : gA.refresh == kRefreshAuto ? "auto" : "fixed";
  char fixedRefresh[24];
  if (modeReady) {
    snprintf(fixedRefresh, sizeof fixedRefresh, "M3 fixed %u Hz", gA.modeHz);
    refreshState = fixedRefresh;
  }
  note("slices: serving (refresh %s, pcc %s, panel %s)", refreshState,
       gPccBroken ? "off" : gA.nightShift ? "Night Shift" : gA.pcc ? "on" : "off", gA.panel && !gPanelBroken ? "on" : "off");
  publish();
  IOLockLock(gLock);
  gS.panelGate.ready = gA.panel && !gPanelBroken;
  gS.modeReady = modeReady;
  IOLockUnlock(gLock);
  serve();
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------- the interface
void dpuSlicesReadArgs() { readSliceArgs(); }

// G4 (2026-12-02): the panel route is fixed (the mode path off or the inherited 120 Hz profile), so startDpScanout may
// allocate the DP arena beside the live panel; see SliceArgs::fixedPanel in DpuSliceArgs.h.
bool dpuSlicesFixedPanel() { return gA.fixedPanel(); }


bool dpuSlicesWanted()
{
  return gA.wanted();
}

void dpuSlicesStart(IOService *dpu)
{
  if (!dpuSlicesWanted() || gLock) return;
  note("slices: piano-dpu-refresh=%s pcc=%u panel=%u (B1c/B1d/B1e: these write; the survey above stays read only)%s",
       gA.refresh == kRefreshAuto ? "auto" : gA.refresh == kRefreshPlan ? "plan" : gA.refresh == 60 ? "60" : gA.refresh == 120 ? "120" : "0", gA.pcc,
       gA.panel, gA.level ? "" : ": piano-dpu=0, not started");
  if (!gA.level) return;
  gService = dpu;
  gLock = IOLockAlloc();
  thread_t t = nullptr;
  if (!gLock || kernel_thread_start(worker, nullptr, &t) != KERN_SUCCESS) {
    piano_dpu_slices_stage = -1;
    note("slices: FAILED: no lock or no thread; nothing written");
    return;
  }
  thread_deallocate(t);
  if (gA.level < 2) dpu->registerService();   // level 2 publishes the shared service in PianoDpu::start
}

bool dpuSlicesPlatformFunction(const OSSymbol *name, void *p1, void *p2, void *p3, IOReturn *result)
{
  if (name && name->isEqualTo("PianoDpuMode")) {
    *result = requestMode(uintptr_t(p1), static_cast<unsigned *>(p2), static_cast<modes::ModeCall *>(p3));
    return true;
  }
  if (!name) return false;
  if (gA.dynamicRefresh && name->isEqualTo(modes::kModeQuarantine)) {
    IOLock *lock = flipTransactionLock();
    if (!lock) {
      *result = kIOReturnNoResources;
    } else {
      IOLockLock(lock);
      flipQuarantinePresentation();
      IOLockUnlock(lock);
      if (gLock) {
        IOLockLock(gLock);
        IOLockWakeup(gLock, &gS, false);
        IOLockUnlock(gLock);
      }
      *result = kIOReturnSuccess;
    }
    return true;
  }
  if (!gLock) {
    if (!gA.panel || !name->isEqualTo("PianoDpuPanel")) return false;
    note("panel: %s refused: panel worker unavailable", p1 ? "wake" : "sleep");
    *result = kIOReturnNotReady;
    return true;
  }
  if (gA.nightShift && name->isEqualTo("PianoDpuNightShiftMatrix")) {
    uint64_t raw[9];
    if (!p1) {
      *result = kIOReturnBadArgument;
      return true;
    }
    memcpy(raw, p1, sizeof raw);
    IOLockLock(gLock);
    ++gS.nightMatrixCalls;
    const auto input = gS.nightShift.setMatrix(raw);
    if (input == pcc::NightShift::Input::accepted) gS.nightShiftDirty = true;
    gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = input == pcc::NightShift::Input::invalid ? kIOReturnBadArgument : kIOReturnSuccess;
    return true;
  }
  if (gA.nightShift && name->isEqualTo("PianoDpuNightShiftCorrection")) {
    IOLockLock(gLock);
    ++gS.nightCorrectionCalls;
    gS.nightShift.setCorrection(uint32_t(uintptr_t(p1)));
    gS.nightShiftDirty = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = kIOReturnSuccess;
    return true;
  }
  if (gA.nightShift && name->isEqualTo("PianoDpuNightShiftModeSet")) {
    IOLockLock(gLock);
    gS.modeSet = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = kIOReturnSuccess;
    return true;
  }
  if (name->isEqualTo("PianoDpuInput")) {   // PianoPerfInput.h: an input report (p1 = its source)
    if (gIdleRefusal) {
      *result = kIOReturnUnsupported;
      return true;
    }
    IOLockLock(gLock);
    const uint64_t t = nowUs();
    if (gS.idle.displayOn() && adreno830_dcvs_display_bound()) adreno830_dcvs_display_activity(t * 1000);
    if (gS.idle.input(t / 1000)) {
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    *result = kIOReturnSuccess;
    return true;
  }
  if (name->isEqualTo("PianoDpuIdleDisplay")) {   // NativeGopDisplay: off after the backlight, on before it
    const bool on = p1 != nullptr;
    if (gIdleRefusal) {
      *result = kIOReturnUnsupported;
      return true;
    }
    IOLockLock(gLock);
    const uint64_t t0 = nowUs();
    if (!on && adreno830_dcvs_display_bound()) adreno830_dcvs_display_activity(0);
    // piano-dark-idle: the display-off mode ends with the display (the slot reports lit after the wait for 120 Hz below)
    const bool darkIdleBack = on && gDarkIdle.phase() != pianodark::kLit;
    if (darkIdleBack) gS.idle.setDarkIdle(false);
    if (gS.idle.display(on, t0 / 1000) || !on) {
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOReturn status = kIOReturnSuccess;
    // Also while a transaction is in flight: a dark down-switch started before the display came on commits a low rate first.
    if (on && gS.idle.armed() && (gS.idle.hz() != idle::kHighHz || gS.idleInFlight) && !gS.idle.broken()) {
      uint64_t deadline;
      // In flight: that transaction (to the slowest rate it can be heading for) and then the way up from there.
      const idle::Settings &cfg = gS.idle.settings();
      unsigned slow = gS.idle.hz();
      if (gS.idleInFlight) {
        if (cfg.darkHz < slow) slow = cfg.darkHz;
        if (cfg.idleHz < slow) slow = cfg.idleHz;
      }
      const uint32_t waitMs = idle::displayOnWaitMs(slow) * (gS.idleInFlight ? 2 : 1);
      clock_interval_to_deadline(waitMs, kMillisecondScale, &deadline);
      ++gS.idleStats.displayOnWaits;
      while (gS.idle.armed() && (gS.idle.hz() != idle::kHighHz || gS.idleInFlight) && !gS.idle.broken())
        if (IOLockSleepDeadline(gLock, &gS.idle, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
          status = gS.idle.hz() == idle::kHighHz ? kIOReturnSuccess : kIOReturnTimeout;
          break;
        }
      if (status == kIOReturnTimeout) ++gS.idleStats.displayOnTimeouts;
      gS.idleStats.lastDisplayOnWaitUs = uint32_t(nowUs() - t0);
    }
    const unsigned litHz = gS.idle.hz();
    IOLockUnlock(gLock);
    if (darkIdleBack) {
      gDarkIdle.leaveDone();
      gDarkIdle.did("lit: display on, %u Hz before the backlight (%s)", litHz, status == kIOReturnSuccess ? "verified" : "the wait timed out");
    }
    *result = status;
    return true;
  }
  if (name->isEqualTo("PianoDpuSwap")) {
    IOLockLock(gLock);
    ++gS.swapCalls;
    if (!gIdleRefusal) {
      const uint64_t t = nowUs();
      bool litBurst = false;
      if (gS.idle.frame(t / 1000, adreno830_dcvs_display_bound() ? &litBurst : nullptr)) {
        gS.wake = true;
        IOLockWakeup(gLock, &gS, false);
      }
      if (litBurst) adreno830_dcvs_display_activity(t * 1000);
    }
    const bool wake = gS.policy.swap(nowMs());
    if (wake) {
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    *result = kIOReturnSuccess;
    return true;
  }
  if (name->isEqualTo("PianoDpuColorMatrix")) {
    if (!gA.pcc || !p1) {
      *result = kIOReturnUnsupported;
      return true;
    }
    uint64_t raw[9];
    memcpy(raw, p1, sizeof raw);
    const pcc::Decoded d = pcc::decodeS3132(raw);
    const uint32_t function = uint32_t(uintptr_t(p2));
    IOLockLock(gLock);
    ++gS.matrixCalls;
    memcpy(gS.lastRaw, raw, sizeof raw);
    gS.lastFunction = function;
    gS.lastArg = uint32_t(uintptr_t(p3));
    gS.lastMatrixWhy = d.ok && function >= pcc::State::kFunctions ? "the function is above 15" : d.why;
    gS.lastMatrixOk = d.ok && gS.color.setMatrix(function, d.m);
    if (gS.lastMatrixOk) gS.colorDirty = true;
    else ++gS.matrixRefused;
    gS.matrixLog = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    IOLockUnlock(gLock);
    *result = d.ok ? kIOReturnSuccess : kIOReturnBadArgument;
    return true;
  }
  if (name->isEqualTo("PianoDpuGammaTable")) {
    const uint32_t words = uint32_t(uintptr_t(p2));
    pcc::GammaFit f;
    if (gA.pcc >= 2 && p1 && words >= pcc::kGammaWords) f = pcc::fitGamma(static_cast<const uint32_t *>(p1), words);
    IOLockLock(gLock);
    ++gS.gammaCalls;
    gS.lastGammaWhy = gA.pcc < 2 ? "piano-dpu-pcc=1: logged only" : f.why;
    gS.gammaWorstMilli = f.worstMilli;
    gS.gammaWords = words;
    gS.gammaLog = gS.wake = true;
    IOLockWakeup(gLock, &gS, false);
    if (f.ok) {
      ++gS.gammaFits;
      gS.color.setGamma(f.m);
      gS.colorDirty = gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    *result = f.ok ? kIOReturnSuccess : kIOReturnUnsupported;
    return true;
  }
  if (gA.panel && name->isEqualTo("PianoDpuPanelWanted")) {   // NativeGopDisplay, before it parks the touch SPI for a sleep
    *result = panelSleepDecline() || gPanelBroken ? kIOReturnNotReady : kIOReturnSuccess;
    return true;
  }
  const bool colorPower = gA.nightShift && name->isEqualTo("PianoDpuNightShiftPower");
  const char *decline = !colorPower && !p1 && gA.panel ? panelSleepDecline() : nullptr;
  if (colorPower || name->isEqualTo("PianoDpuPanel")) {
    IOLockLock(gLock);
    if (flipPresentationQuarantined()) {
      *result = kIOReturnOffline;
    } else if (decline && !gAsleep) {
      // Not wanted now (the live switch, piano-dark-idle bit 0, a low rate): backlight-only display off, nothing dispatched.
      ++gPanelDeclines;
      if (gPanelDeclineWhy != decline) note("panel: sleep not wanted: %s (backlight only)", decline);
      gPanelDeclineWhy = decline;
      *result = kIOReturnNotReady;
    } else if (colorPower || (!gA.panel && gA.nightShift)) {
      ++gS.panelCalls;
      gS.nightShiftPower = p1 ? 1 : 0;
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
      *result = kIOReturnSuccess;
    } else if (!gS.panelGate.admit(p1 != nullptr, [](const char *line) { note("%s", line); })) {
      *result = kIOReturnNotReady;
    } else if (gS.panelBusy) {
      *result = kIOReturnBusy;
    } else {
      ++gS.panelCalls;
      gS.panelBusy = true;
      gS.panelDone = false;
      gS.panelWant = p1 ? 1 : 0;
      gS.wake = true;
      IOLockWakeup(gLock, &gS, false);
      uint64_t deadline;
      clock_interval_to_deadline(panel::kPanelReplyTimeoutMs, kMillisecondScale, &deadline);
      while (!gS.panelDone && IOLockSleepDeadline(gLock, &gS.panelDone, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {}
      if (gS.panelDone) {
        *result = gS.panelResult;
      } else {
        // Cancel a queued sleep. A wake may already be needed to undo a completed sleep.
        if (p1) gS.panelGate.latchFallback();
        else gS.panelGate.sleepTimedOut(gS.panelWant);
        *result = kIOReturnTimeout;
      }
      gS.panelBusy = false;
      IOLockWakeup(gLock, &gS, false);
    }
    IOLockUnlock(gLock);
    return true;
  }
  return false;
}
