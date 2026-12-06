// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoBluetooth: the WCN7860's Bluetooth side on piano (SM8750: QUP2 SE6 "UART14" at 0x898000 as a 4-wire UART to the chip, BT_EN
// on GPIO 3 of the pm8550ve "f" PMIC at SPMI SID 5, the PMU's six rails shared with PianoWifi) for macOS 27, native at EL1. Design,
// the macOS-side verdict, the ladder and the test plan: docs/drivers/bluetooth.md. Facts and their sources: BtHw.h.
//   piano-bt=1  a read-only survey, logged as "PianoBluetooth: ..." lines: the QUP2 vote word, the five branch clocks of the wrapper
//               and SE6, the SE6 clock source (RCG and its DFS levels), the UART's four pins and the PMU's WLAN_EN / SW_CTRL, the
//               wrapper's version and SE6's registers (only when all five branches run; never its FIFO windows), the SMMU entries
//               of the wrapper's stream 0x423, BT_EN's PMIC registers and its SPMI owner over the SPMI observer channel; then a
//               summary and a verdict. A codec self check (no hardware) shows the protocol code is in the kext. Nothing is written:
//               every MMIO access is a load (GeniUart.h has no store); the only store is the observer channel's read command.
//   piano-bt=2  power (BtBringup.h powerOn): the PMU lock, the six PMU rails through the helper shared with PianoWifi
//               (package/include/PianoWcnRails.h: voted over RPMh by whichever radio comes first, reference-counted), BT_EN to the
//               DT's state and high over the SPMI owner channel (only when its APID's owner is EE 0, the apps processor; else a
//               clear line and nothing written), the PMU's 50 ms, SW_CTRL.
//   piano-bt=3  the UART (uartUp): the QUP2 votes under PianoA830's GCC vote lock, SE6's protocol and FIFOs, its clock source (a DFS
//               level, or the RCG at 0x1e77c programmed for 115200 x 16), the engine at 115200 8N1 with RTS/CTS, polled FIFO, the
//               internal loopback self test, then gpio24..27 to qup2_se6.
//   piano-bt=4  the controller (controllerUp, QcaCodec.h): HCI_Reset, the QCA version, the WCN7860 frame and 3.2 Mbit/s, the rampatch
//               gngbtfw20.mbn and the NVM gngbtnv20.bXX by board id read at run time from the tablet's own bluetooth_a (never
//               from this repository), SoC logging off, HCI_Reset, the build label, the unit's address from the locally built ADT
//               (private, never logged), HCI_Reset again, Read Local Version. The controller then idles; no host stack yet.
// Levels are cumulative; the first failure leaves everything safe (BtBringup.h safeOff: the engine stopped, the pins inputs with
// pull-downs, BT_EN low, this driver's clock votes withdrawn, the rails put). Below piano-bt=2 the radio is never powered. From level
// 2 the driver joins the power tree (package/include/PianoPowerContract.h): system sleep takes the radio down the same way and the
// wake brings it back to the same level.
// Other arguments: piano-bt-delay=S (wait first; 60 by default at level 2 and up when piano-wifi runs in the same boot, whose SPMI
// reads must not overlap ours), piano-bt-se=0, piano-bt-smmu=0, piano-bt-hwcg=1, piano-bt-spmi=0|1 (the survey's; levels 2 and up
// read BT_EN regardless), piano-bt-baud=B (the operating speed, default 3200000; 115200 stays at the initial one), piano-bt-peri=0
// (no WCN7860 peripheral baud frame), piano-bt-ibs=1 (keep the NVM's in-band sleep bit), piano-bt-reset0=0 (no HCI_Reset before
// the version), piano-bt-loop=0 (no loopback self test), piano-bt-release=0 (never withdraw a rail enable), piano-bt-blind=1 (vote a
// rail whose PMIC state could not be read), piano-bt-addr=0 (keep the NVM's default address), piano-bt-stop=N (return after step N).
// piano-bt-nvm-bid=B (level 4+): the board NVM gngbtnv20.bB when the controller reports board id 0x0000/0xffff; default 0x2e, this
// unit's board (it reports 0); 0 loads the generic gngbtnv20.bin (btqca's rule); a missing file falls back to .bin. At level 5 root may
// change it through machdep.piano_bt_nvm_bid for the next climb; machdep.piano_bt_nvm and piano-bt-nvm show what the last climb loaded.
// Level 5 (on by default since bt/hid1; piano-bt-lemask=0 turns it off): the kext ORs LE Data Length Change and LE PHY Update Complete into the host's LE Set Event Mask (bluetoothd's
// type-zero mask lacks both, and its LE link-ready state machine waits for them: docs/drivers/bluetooth.md, "LE link ready"); machdep.piano_bt_lemask changes it at run time.
// Level 5: piano-bt-lerdy=1 hands bluetoothd a no-change LE Data Length Change / PHY Update Complete for an LE link that has its
// remote features but no such event and no GATT/SMP start from the host after 0.75 / 1.5 / 2.25 s (HciH4.h LeReadyAssist);
// machdep.piano_bt_lerdy changes it at run time (new links' next step).
// Level 5: bt-radio1 buckets the RSSI of every advertising and inquiry report (HciH4.h RadioRssi; piano-bt-radio-* properties).
// bt-classic2 adds the controller's answers to Inquiry and Create Connection (command status, ACL connection complete/request).
// Level 5: bt-audio1 counts what the H4 stream carries for Bluetooth audio: ACL/SCO packets per direction, BR/EDR ACL credits per
// link, the buffer reply, the host's synchronous set-up and the controller's answer (HciH4.h H4AudioStats; piano-bt-audio-*).
// Level 5: piano-bt-scotypes=0xNNNN replaces the packet types of the host's legacy Setup/Accept Synchronous Connection (0 = off,
// the default; e.g. 0x03c4 SCO HV3 only, 0x03c8 eSCO EV3 only); machdep.piano_bt_scotypes changes it for the next call.
// Level 5: piano-bt-esco-hci=1 sends the host's legacy Setup/Accept Synchronous Connection as the enhanced command with HCI data
// paths 0x00/0x00 and maps the answer back (HciH4.h H4SyncEnhancer; 0 = off, the default); machdep.piano_bt_esco_hci changes it
// for the next call. With the switch on, a controller SCO rx packet of exactly 2 x the negotiated rx-len is also delivered as two
// rx-len packets (HciH4.h H4ScoSplitter; the 2026-11-30 HFP call: the controller coalesced rx-len 60 into 120 B at ~133/s while
// bluetoothd expects 60 B at ~266/s), and the audio counters' sco line grows split= and odd-len=.
// Level 5: piano-bt-wbs=1 (0 = off, the default) arms the wideband lane's detection: mSBC synchronous links (HFP 1.8, air coding
// transparent 0x03, H2-framed 60-byte SCO packets at the 16 kHz sample rate) are counted for the piano-bt-h4-wbs property, and a
// transparent conversion of the esco-hci switch is counted in the enhancer's stats; machdep.piano_bt_wbs changes it at run time.
// No byte of either direction depends on it: a CVSD call and the default-off stream are exactly what they were; the daemon's
// own WBS offer stays Broadcom-gated (docs/drivers/bluetooth.md, "Wideband speech").
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <libkern/libkern.h>
#include <libkern/c++/OSData.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <PianoPowerContract.h>
#define PIANO_WCN_RAILS_KERNEL
#include <PianoWcnRails.h>
#include <PianoPollBackoff.h>   // the idle back-off of the worker's poll (piano-bt-poll-backoff)
#include "../common/PianoIrq.h"
#include "BtBringup.h"
#include "BtHostConfig.h"
#include "BtIdleWait.h"
#include "Address.h"
#include "qbt_transport.h"
#include <sys/errno.h>
#include "BtFirmware.h"
#include "BtRpmh.h"
#include "GeniUart.h"
#include "HciH4.h"
#include "QcaCodec.h"
#include "SpmiObserver.h"

using namespace pianobt;
using pianopower::Window;

namespace {
// piano-bt-nvm-bid: the board NVM when the controller reports board id 0x0000/0xffff. This unit's WCN7860 reports 0, so btqca's
// rule loads the generic gngbtnv20.bin; the board's file is gngbtnv20.b2e (docs/drivers/bluetooth.md, "Board NVM"). 0 restores .bin.
constexpr uint32_t kNvmBoardDefault = 0x2e;
}

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_bt_stage = 0;
bool qbt_bt_trace_enabled = false;
bool qbt_bt_wait_baseline = false;
volatile uint32_t qbt_bt_lemask = 0;
volatile uint32_t qbt_bt_lerdy = 0;
volatile uint32_t qbt_bt_scotypes = 0;
volatile uint32_t qbt_bt_esco_hci = 0;
volatile uint32_t qbt_bt_wbs = 0;
volatile uint32_t qbt_bt_nvm_bid = kNvmBoardDefault;
// piano-bt-poll-backoff=N / machdep.piano_bt_poll_backoff (QbtTty.c): 0 the worker polls every 1 ms as before; N > 0 the longest
// interval (ms) an idle worker may back off to (PianoPollBackoff.h). Read at every turn.
volatile uint32_t qbt_bt_poll_backoff = 0;

uint64_t qbt_bt_uptime_ms(void)
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}
}

namespace {

struct Args {
  uint32_t level, delay, se, smmu, hwcg, spmi;
  uint32_t baud, peri, ibs, reset0, loop, release, blind, addr, stop;
  uint32_t irqOnly;   // piano-rpmh-irq-only (PianoRpmhIrqOnly.h): the RSC completion rule, read once at start
  bool spmiDefaulted, delayDefaulted, wcnSleepRelease, sampleBtEn;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-bt", pianoboot::kDefaultBluetoothLevel);
  uint32_t v = 0;
  gArgs.delayDefaulted = !PE_parse_boot_argn("piano-bt-delay", &v, sizeof v);
  // PianoWifi's level 1 PMIC survey and level 2 read the same peripherals over the observer channel and take no PMU lock yet
  // (docs/drivers/bluetooth.md section 7.2): at level 2 and up, by default, start after it.
  gArgs.delay = gArgs.delayDefaulted ? (gArgs.level >= 2 && bootArg("piano-wifi", pianoboot::kDefaultWifiLevel) >= 1 ? 60 : 0) : v;
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.se = bootArg("piano-bt-se", 1);
  gArgs.smmu = bootArg("piano-bt-smmu", 1);
  gArgs.hwcg = bootArg("piano-bt-hwcg", 0);
  const bool wifiReadsBtEn = bootArg("piano-wifi-spmi", 0) != 0 || bootArg("piano-wifi", pianoboot::kDefaultWifiLevel) >= 2;
  gArgs.spmiDefaulted = !PE_parse_boot_argn("piano-bt-spmi", &v, sizeof v);
  gArgs.spmi = gArgs.spmiDefaulted ? (wifiReadsBtEn && gArgs.level < 2 ? 0 : 1) : v;
  gArgs.baud = bootArg("piano-bt-baud", kOperBaud);
  if (baudCode(gArgs.baud) < 0 || baudCode(gArgs.baud) > kBaudCodeMax) gArgs.baud = kOperBaud;
  gArgs.peri = bootArg("piano-bt-peri", 1);
  gArgs.ibs = bootArg("piano-bt-ibs", 0);
  gArgs.reset0 = bootArg("piano-bt-reset0", 1);
  gArgs.loop = bootArg("piano-bt-loop", 1);
  gArgs.release = bootArg("piano-bt-release", 1);
  gArgs.wcnSleepRelease = bootArg("piano-wcn-sleep-release", 0) == 1;
  gArgs.sampleBtEn = gArgs.wcnSleepRelease || bootArg("piano-wifi-sleep-release", 0) == 1;
  gArgs.blind = bootArg("piano-bt-blind", 0);
  gArgs.addr = bootArg("piano-bt-addr", 1);
  gArgs.stop = bootArg("piano-bt-stop", 0);
  gArgs.irqOnly = bootArg(PIANO_RPMH_IRQ_ONLY_ARG, 1);
  if (gArgs.level == 5) {
    // This endpoint is a fixed, already initialized H4 line; in-band sleep is not
    // a byte protocol the Apple POSIX client understands.
    gArgs.baud = kOperBaud;
    gArgs.ibs = 0;
    gArgs.addr = 1;
  }
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (qbt_bt_trace_enabled) IOLog("PianoBluetooth: %s [uptime_ms=%llu]\n", line, qbt_bt_uptime_ms());
  else IOLog("PianoBluetooth: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_bt_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

// Explicit ldr/str, as the other piano kexts.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

uint64_t nowUs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000;
}

void watchdogTrace(void *, wait_result_t)
{
  // Same fixed read-only SMCCC STATUS as the kernel's watchdog setup.
  // Firmware returns elapsed milliseconds since its last pet in a2 on success.
  for (unsigned seq = 1; seq <= 900; ++seq) {
    const uint64_t start = qbt_bt_uptime_ms();
    register uint64_t a0 __asm__("x0") = 0x86000006;
    register uint64_t a1 __asm__("x1") = 0;
    register uint64_t a2 __asm__("x2") = 0;
    register uint64_t a3 __asm__("x3") = 0;
    __asm__ volatile("smc #0" : "+r"(a0), "+r"(a1), "+r"(a2), "+r"(a3) : :
                     "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
    const uint64_t r0 = a0, r1 = a1, r2 = a2, r3 = a3;
    const uint64_t end = qbt_bt_uptime_ms();
    if (!r0 && r2 <= end) {
      note("bt-reset-watchdog-v1: seq=%u sampled_ms=%llu call_ms=%llu a0=%llx a1=%llx a2=%llx a3=%llx age_ms=%llu last_pet_est_ms=%llu",
           seq, end, end - start, r0, r1, r2, r3, r2, end - r2);
    } else {
      note("bt-reset-watchdog-v1: seq=%u sampled_ms=%llu call_ms=%llu a0=%llx a1=%llx a2=%llx a3=%llx age_ms=unknown last_pet_est_ms=unknown",
           seq, end, end - start, r0, r1, r2, r3);
    }
    IOSleep(1000);
  }
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// Level 1: GeniUart.h decides which addresses are loaded (host-tested); a page is mapped the first time one of its words is loaded.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads;

uintptr_t pageVa(uint64_t pa)
{
  const uint64_t base = pa & ~0xfffull;
  for (unsigned i = 0; i < gPageCount; ++i)
    if (gPages[i].pa == base) return gPages[i].va;
  if (gPageCount == kMaxPages) return 0;
  IODeviceMemory *m = IODeviceMemory::withRange(base, 0x1000);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) return 0;
  gPages[gPageCount] = {base, map, uintptr_t(map->getVirtualAddress())};
  return gPages[gPageCount++].va;
}

uint32_t load(uint64_t pa)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return 0xffffffffu;
  }
  ++gLoads;
  return rd32(va + uintptr_t(pa & 0xfff));
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

// ------------------------------------------------------------------------------------------------------------------- SPMI
// The observer channel (reads, SpmiObserver.h) for level 1 and the rails; BT_EN's owner channel (writes) from level 2, mapped only for
// an APID owned by EE 0 and used only for BT_EN's five registers.
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv, gChnl, gWlanPerst;
unsigned gSpmiReads, gPmicWrites, gPmicRefused;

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

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written this way.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  ++gSpmiReads;
  wr32(windowBase(w) + offset, value);
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const pianopower::Io gIo = {nullptr, ioRd, ioWr, ioDelay};
pianopower::Arbiter gArbiter;

bool mapSpmi()
{
  using namespace pianopower;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes))
    return false;
  if (!gArbiter.v7) gArbiter = spmiArbiter(gIo);
  return gArbiter.v7;
}

struct BtEn {
  bool mapped = false, v7 = false, found = false, read = false;
  int apid = -1;
  uint32_t owner = 0, version = 0, count = 0;
  uint8_t type = 0, subtype = 0, status1 = 0, rtSts = 0;
  uint8_t regs40[7] = {};   // MODE_CTL, DIG_VIN, DIG_PULL, DIG_IN, DIG_OUT_SOURCE, DIG_OUT, EN_CTL
  const char *why = "";
};
BtEn gBtEn;

BtEn readBtEn()
{
  using namespace pianopower;
  BtEn b;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    b.why = "the arbiter windows do not map";
    return b;
  }
  b.mapped = true;
  const Arbiter a = spmiArbiter(gIo);
  gArbiter = a;
  b.version = a.version;
  b.count = a.count;
  b.v7 = a.v7;
  if (!a.v7) {
    b.why = "not the v7 arbiter layout";
    return b;
  }
  const Apid id = spmiFindApid(gIo, a, kBtEnPpid);
  b.apid = id.apid;
  b.owner = id.owner;
  if (id.apid < 0) {
    b.why = "PPID 0x58a is not in the arbiter's map";
    return b;
  }
  b.found = true;
  uint8_t two[2] = {};
  if (spmiRead(gIo, id.apid, kPgType, two, 2) != ReadResult::ok || spmiRead(gIo, id.apid, kPgStatus1, &b.status1, 1) != ReadResult::ok ||
      spmiRead(gIo, id.apid, kPgRtSts, &b.rtSts, 1) != ReadResult::ok || spmiRead(gIo, id.apid, kPgMode, b.regs40, 7) != ReadResult::ok) {
    b.why = "an observer read failed";
    return b;
  }
  b.type = two[0];
  b.subtype = two[1];
  b.read = true;
  return b;
}

// ------------------------------------------------------------------------------------------------------------- the report
const char *onOff(bool on) { return on ? "on" : "off"; }

void reportClocks(const Clocks &c)
{
  note("GCC QUP2 vote 0x52010 %08x: core %u s-ahb %u m-ahb %u core2x %u s6 %u", c.vote, (c.vote & kVoteCore) != 0,
       (c.vote & kVoteSAhb) != 0, (c.vote & kVoteMAhb) != 0, (c.vote & kVoteCore2x) != 0, (c.vote & kVoteS6) != 0);
  note("GCC branches: m-ahb %08x (%s) s-ahb %08x (%s) core %08x (%s) core2x %08x (%s) s6 %08x (%s): SE6 %s", c.cbcr[kBrMAhb],
       onOff(c.on[kBrMAhb]), c.cbcr[kBrSAhb], onOff(c.on[kBrSAhb]), c.cbcr[kBrCore], onOff(c.on[kBrCore]), c.cbcr[kBrCore2x],
       onOff(c.on[kBrCore2x]), c.cbcr[kBrS6], onOff(c.on[kBrS6]),
       c.seOn ? "clocked (its registers are read)" : "NOT clocked (its registers are not read)");
  note("GCC s6 rcg cmd %08x (%s) cfg %08x m %08x n %08x d %08x: source %u, %u Hz", c.rcgCmd, (c.rcgCmd >> 31) ? "root off" : "root on",
       c.rcgCfg, c.rcgM, c.rcgN, c.rcgD, (c.rcgCfg >> 8) & 7u, c.rcgHz);
  if (!c.dfs) {
    note("GCC s6 DFS off (cmd_dfsr %08x): the clock select chooses from the RCG table (7.3728 .. 128 MHz)", c.dfsCmd);
    return;
  }
  note("GCC s6 DFS on, level %u: %u %u %u %u %u %u %u %u Hz", c.dfsLevel, c.dfsHz[0], c.dfsHz[1], c.dfsHz[2], c.dfsHz[3], c.dfsHz[4],
       c.dfsHz[5], c.dfsHz[6], c.dfsHz[7]);
}

void reportPins(const Pins &p)
{
  for (unsigned i = 0; i < kPinCount; ++i) {
    const PinDecode d = decodePin(p.pin[i].cfg, p.pin[i].io);
    note("pin gpio%u %s: cfg %08x io %08x: function %u pull %s %u mA output %s, in %u out %u%s", kPins[i].gpio, kPins[i].name,
         p.pin[i].cfg, p.pin[i].io, d.function, pullName(d.pull), d.driveMa, d.outputEnable ? "enabled" : "disabled", d.in, d.out,
         pinAsDt(kPins[i], d) ? " (as the DT's state)" : " (not the DT's state)");
  }
}

void reportSe(const Se &s, const Clocks &c)
{
  if (!s.read) {
    note("SE6: not read (%s)", !gArgs.se ? "piano-bt-se=0" : c.seOn ? "?" : "its clocks are off: level 3 votes them first");
    return;
  }
  const FwRevision fw = decodeFwRevision(s.fwRevision);
  const Fifo tx = decodeFifo(s.hwParam0, s.qupVersion), rx = decodeFifo(s.hwParam1, s.qupVersion);
  note("QUP2 version %08x (%u.%u); SE6 firmware revision %08x: protocol %u (%s) version %u; FIFO interface %s; DMA mode %s",
       s.qupVersion, qupMajor(s.qupVersion), qupMinor(s.qupVersion), s.fwRevision, fw.protocol, protocolName(fw.protocol), fw.version,
       (s.ifDisable & kFifoIfDisable) ? "DISABLED (GSI only)" : "on", (s.dmaMode & kDmaModeOn) ? "SE DMA" : "FIFO");
  note("SE6 FIFOs: tx %u x %u bits, rx %u x %u bits; tx status %08x rx status %08x (%u bytes waiting); watermarks tx %u rx %u rfr %u",
       tx.depth, tx.widthBits, rx.depth, rx.widthBits, s.txFifoStatus, s.rxFifoStatus, rxBytes(decodeRxStatus(s.rxFifoStatus)), s.txWm,
       s.rxWm, s.rxRfrWm);
  const SerClk k = decodeSerClk(s.mClk);
  uint32_t levels[16];
  const unsigned n = clockLevels(c, levels, 16);
  const uint32_t src = (s.clkSel & 7u) < n ? levels[s.clkSel & 7u] : 0;
  note("SE6 clock: m %08x s %08x (%s, divider %u), select %u (%u Hz): %u baud at %u samples a bit", s.mClk, s.sClk,
       k.enabled ? "enabled" : "disabled", k.divider, s.clkSel & 7u, src, seBaud(s, src), sampling(s.qupVersion));
  note("SE6 UART: tx trans %08x (parity %s, CTS %s) rx trans %08x word %u/%u stop %u parity %08x/%08x stale %u loopback %08x "
       "io macro %08x manual rfr %08x (%s)",
       s.txTrans, (s.txTrans & kUartTxParityEn) ? "on" : "off", (s.txTrans & kUartCtsMask) ? "ignored" : "honoured", s.rxTrans,
       s.txWordLen, s.rxWordLen, s.txStopBits, s.txParity, s.rxParity, s.rxStale, s.loopback, s.ioMacro, s.manualRfr,
       (s.manualRfr & kRfrManual) ? ((s.manualRfr & kRfrNotReady) ? "RFR held not ready" : "RFR held ready") : "RFR by the engine");
  note("SE6 state: status %08x (main %s, secondary %s) m cmd %08x irq %08x/%08x, s cmd %08x irq %08x/%08x, ios %08x (rx line %u, "
       "cts %s), se irq en %08x, gsi %08x, dma tx %08x rx %08x (rx len %u), cgc %08x output %08x force %08x",
       s.status, (s.status & kMCmdActive) ? "busy" : "idle", (s.status & kSCmdActive) ? "busy" : "idle", s.mCmd0, s.mIrqStatus,
       s.mIrqEn, s.sCmd0, s.sIrqStatus, s.sIrqEn, s.ios, (s.ios & kIosRx) != 0, (s.ios & kIosCts) ? "high (deasserted)" : "low (asserted)",
       s.seIrqEn, s.gsiEventEn, s.dmaTxIrq, s.dmaRxIrq, s.dmaRxLenIn, s.cgc, s.outputCtrl, s.forceDefault);
}

void reportSmmu(const SmmuStream &m)
{
  if (m.error) {
    note("SMMU: %s (idr0 %08x idr1 %08x)", m.error, m.idr0, m.idr1);
    return;
  }
  note("SMMU idr0 %08x idr1 %08x: %u stream-match groups, %u banks, %u pages", m.idr0, m.idr1, m.groups, m.banks, m.pages);
  if (!m.count) {
    note("SMMU stream 0x%03x: no stream-match entry (SE DMA needs one; FIFO mode does not)", kStreamQup2);
    return;
  }
  for (unsigned i = 0; i < m.count; ++i) {
    const SmmuMatch &x = m.found[i];
    const uint32_t type = (x.s2cr >> 16) & 3u;
    note("SMMU stream 0x%03x: group %u smr %08x s2cr %08x: %s", kStreamQup2, x.group, x.smr, x.s2cr,
         type == 1 ? "bypass" : type == 2 ? "fault" : (x.sctlr & 1u) ? "translate (bank with translation on)" : "translate (bank with translation off)");
  }
}

void reportBtEn(const BtEn &b)
{
  if (!b.read) {
    note("BT_EN (pm8550ve-f gpio3, PPID 0x%03x): not read (%s; arbiter %08x, %u APIDs, APID %d)", kBtEnPpid, b.why, b.version, b.count,
         b.apid);
    return;
  }
  const uint8_t mode = b.regs40[0], out = b.regs40[4], en = b.regs40[6];
  const bool lvmv = pgLvMv(b.subtype);
  note("BT_EN (pm8550ve-f gpio3, PPID 0x%03x): APID %d owner EE %u (%s); type %02x subtype %02x (%s) status1 %02x rt_sts %02x",
       kBtEnPpid, b.apid, b.owner, b.owner == 0 ? "the apps processor: level 2 can drive it" : "NOT the apps processor", b.type, b.subtype,
       b.type != kPgTypeGpio ? "not a GPIO" : lvmv ? "LV/MV" : "older GPIO kind", b.status1, b.rtSts);
  note("BT_EN mode %02x (%s) vin %02x pull %02x (%s) dig_in %02x out_src %02x (level %u, function %u) dig_out %02x en %02x (%s)", mode,
       (mode & 3u) == 0 ? "input" : (mode & 3u) == 1 ? "output" : (mode & 3u) == 2 ? "input+output" : "analog", b.regs40[1], b.regs40[2],
       (b.regs40[2] & 7u) == kPgPullNone ? "none" : (b.regs40[2] & 7u) == 4 ? "down" : "up", b.regs40[3], out, (out & kPgOutLevel) != 0,
       out & 0xfu, b.regs40[5], en, (en & kPgEnabled) ? "enabled" : "disabled");
}

// BT_EN's driven level: an enabled LV/MV output's DIG_OUT_SOURCE_CTL bit 7 (-1: not known).
int btEnLevel(const BtEn &b)
{
  if (!b.read || b.type != kPgTypeGpio || !pgLvMv(b.subtype)) return -1;
  if (!(b.regs40[6] & kPgEnabled)) return 0;
  if ((b.regs40[0] & 3u) == 0) return -1;
  return (b.regs40[4] & kPgOutLevel) ? 1 : 0;
}

// The protocol code, linked into this kext, on canned data (no hardware): the request's bytes, a version reply, the file names.
H4Decoder gDecoder;   // a 1 KiB buffer: a global, constant-initialised, not on the kernel stack
bool codecSelfCheck(char *line, size_t size)
{
  uint8_t f[8];
  const size_t n = cmdEdl(f, sizeof f, kEdlVersion);
  const uint8_t reply[] = {kH4Event, 0x0e, 18, 0x01, 0x00, 0xfc, 0x00, 0x19, 0x00, 0x13, 0x00, 0x00, 0x00, 0x01, 0x00,
                           0x00, 0x02, 0x00, 0x02, 0x21, 0x40};
  H4Decoder &dec = gDecoder;
  dec.reset();
  CommandComplete cc;
  QcaVersion v;
  bool ok = false;
  dec.feed(reply, sizeof reply, [&](uint8_t type, const uint8_t *p, size_t len) {
    if (p && type == kH4Event) ok = parseCommandComplete(p, len, cc) && parseVersion(cc, v);
  });
  char fw[24], nvm[24];
  ok = ok && n == 5 && v.romCode == kStockRom && rampatchName(fw, sizeof fw, v.romCode) && nvmName(nvm, sizeof nvm, v.romCode, 0x2e);
  snprintf(line, size, "version request %02x %02x %02x %02x %02x, a canned reply decoded (rom 0x%02x, %s, %s): %s", f[0], f[1], f[2],
           f[3], f[4], v.romCode, ok ? fw : "-", ok ? nvm : "-", ok ? "ok" : "FAILED");
  return ok;
}

// ================================================================================== levels 2 and up: the windows and the writes
// Each block one window (level 1's page-at-a-time loads stay for the survey). hwRead/hwWrite refuse an offset outside the window.
struct WindowMap {
  const char *name;
  IOMemoryMap *map;
  uintptr_t va;
};
WindowMap gWin[kWinCount] = {{"gcc", nullptr, 0}, {"tlmm", nullptr, 0}, {"se6", nullptr, 0}, {"qup2", nullptr, 0}};

bool mapWindows()
{
  for (unsigned i = 0; i < kWinCount; ++i) {
    if (gWin[i].va) continue;
    IODeviceMemory *m = IODeviceMemory::withRange(kWinBase[i], kWinBytes[i]);
    IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (m) m->release();
    if (!map) {
      note("cannot map the %s window (%#llx + %#llx)", gWin[i].name, (unsigned long long)kWinBase[i], (unsigned long long)kWinBytes[i]);
      return false;
    }
    gWin[i].map = map;
    gWin[i].va = uintptr_t(map->getVirtualAddress());
  }
  // Read-only check of the Wi-Fi reset pad when completing a WLAN park.
  if (gArgs.sampleBtEn) mapRegion(gWlanPerst, tlmmCfg(kWlanPerstGpio), 8);
  return true;
}

// Every write kind is logged once with what it is; a repeat of the same kind is counted. The TX FIFO's words are never logged
// (they carry level 4's traffic, the unit's address among it).
unsigned gWrites, gBadAccess;
const char *gSeen[96];
unsigned gSeenCount, gSeenRepeats[96];

uint32_t hwRead(void *, unsigned win, uint32_t off)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > kWinBytes[win]) {
    ++gBadAccess;
    return 0xffffffffu;
  }
  return rd32(gWin[win].va + off);
}

void hwWrite(void *, unsigned win, uint32_t off, uint32_t value, const char *what)
{
  if (win >= kWinCount || !gWin[win].va || (off & 3) || off + 4 > kWinBytes[win]) {
    ++gBadAccess;
    note("refused a write outside the %s window: +%#x (%s)", win < kWinCount ? gWin[win].name : "?", off, what);
    return;
  }
  wr32(gWin[win].va + off, value);
  dsb();
  ++gWrites;
  for (unsigned i = 0; i < gSeenCount; ++i)
    if (gSeen[i] == what) {
      ++gSeenRepeats[i];
      return;
    }
  if (gSeenCount < 96) {
    gSeen[gSeenCount] = what;
    gSeenRepeats[gSeenCount++] = 0;
  }
  if (win == kWinSe && off == kTxFifo) note("write se6+%#x: %s (values not logged)", off, what);
  else note("write %s+%#x = %08x: %s", gWin[win].name, off, value, what);
}

unsigned gWritesBefore, gKindsBefore;
void writeSummary(const char *level)
{
  char line[360];
  size_t n = 0;
  for (unsigned i = gKindsBefore; i < gSeenCount && n + 48 < sizeof line; ++i)
    if (gSeenRepeats[i]) n += size_t(snprintf(line + n, sizeof line - n, "%s%s x%u", n ? ", " : "", gSeen[i], gSeenRepeats[i] + 1));
  note("%s: %u writes (%u kinds, %u refused accesses in all)%s%s", level, gWrites - gWritesBefore, gSeenCount - gKindsBefore,
       gBadAccess, n ? "; repeated: " : "", n ? line : "");
  gWritesBefore = gWrites;
  gKindsBefore = gSeenCount;
}

void hwUdelay(void *, unsigned us) { IODelay(us); }
void hwMsleep(void *, unsigned ms) { IOSleep(ms); }
uint64_t hwNow(void *) { return nowUs(); }
void hwStep(void *, int step, const char *what)
{
  piano_bt_stage = step;
  note("step %d: %s", step, what);
}

// ---- PianoA830's lock words (Sm8750Rpmh.h, Sm8750GpuPower.c; PianoA830 is listed before this kext and named as a library in
// PianoBluetooth.json, so the KC linker resolves both to A830's single copy, as for PianoWifi, PianoTouch, PianoKeyboard).
extern "C" {
extern volatile uint32_t sm8750_gcc_vote_owner;
extern volatile uint32_t sm8750_rpmh_drv2_owner;
}
constexpr uint32_t kTag = PianoWcnTagBt;   // "BTH1" in every lock word
constexpr unsigned kLockStepUs = 10;

bool lockAcquire(volatile uint32_t *word, uint32_t *waits, unsigned steps)
{
  for (uint32_t n = 0;; ++n) {
    uint32_t expected = 0;
    if (__atomic_compare_exchange_n(word, &expected, kTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
      *waits = n;
      return true;
    }
    if (n >= steps) {
      *waits = n;
      return false;
    }
    IODelay(kLockStepUs);
  }
}
void lockRelease(volatile uint32_t *word)
{
  uint32_t expected = kTag;
  __atomic_compare_exchange_n(word, &expected, 0u, 0, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// The QUP2 vote word is read-modify-written under A830's lock word (10 us steps, at most 50 ms).
bool gVoteLocked;
int hwVoteLock(void *, int take)
{
  if (!take) {
    if (gVoteLocked) lockRelease(&sm8750_gcc_vote_owner);
    gVoteLocked = false;
    return 0;
  }
  uint32_t waits = 0;
  gVoteLocked = lockAcquire(&sm8750_gcc_vote_owner, &waits, 5000);
  if (!gVoteLocked)
    note("GCC vote lock held by %#x for 50 ms: leaving the vote word alone", __atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE));
  else if (waits)
    note("GCC vote lock taken after %u waits of %u us", waits, kLockStepUs);
  return gVoteLocked ? 0 : EBUSY;
}

// ---- the rails: cmd-db for the six resources, one VRM transaction on apps DRV-2 under the DRV-2 lock (BtRpmh.h), the regulators over
// the observer channel. Wrapped by the shared helper (PianoWcnRails.h), whose words are PianoA830's.
uint32_t gRailAddress[PIANO_WCN_VOTED_RAILS];
bool gCmdDbRead;
IOMemoryMap *gRscMap;
uintptr_t gRscVa;
Rsc gRsc;

bool readCmdDb()
{
  if (gCmdDbRead) return true;
  uint8_t *copy = static_cast<uint8_t *>(IOMallocData(kCmdDbBytes));
  IODeviceMemory *m = copy ? IODeviceMemory::withRange(kCmdDb, kCmdDbBytes) : nullptr;
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    if (copy) IOFreeData(copy, kCmdDbBytes);
    note("cmd-db: cannot map %#llx or allocate its copy", (unsigned long long)kCmdDb);
    return false;
  }
  const uintptr_t va = uintptr_t(map->getVirtualAddress());
  for (uint32_t i = 0; i < kCmdDbBytes; i += 4) {
    const uint32_t w = rd32(va + i);
    memcpy(copy + i, &w, 4);
  }
  map->release();
  char line[300];
  size_t n = 0;
  bool all = true;
  for (unsigned i = 0; i < PIANO_WCN_VOTED_RAILS && n < sizeof line; ++i) {
    const char *name = piano_wcn_rail_table[i].cmd_db;
    const int rc = pianokeyboard::cmdDbFind(copy, kCmdDbBytes, name, &gRailAddress[i]);
    if (rc) gRailAddress[i] = 0;
    all = all && !rc;
    n += size_t(rc ? snprintf(line + n, sizeof line - n, "%s%s none (%d)", i ? ", " : "", name, rc)
                   : snprintf(line + n, sizeof line - n, "%s%s %#x", i ? ", " : "", name, gRailAddress[i]));
  }
  IOFreeData(copy, kCmdDbBytes);
  note("cmd-db: %s", line);
  gCmdDbRead = true;
  return all;
}

uint32_t rscRd(void *, uint32_t off) { return rd32(gRscVa + kRscTcsBlock + off); }
void rscWr(void *, uint32_t off, uint32_t v)
{
  wr32(gRscVa + kRscTcsBlock + off, v);
  dsb();
}
void rscSleep(void *, unsigned ms) { IOSleep(ms); }
void rscDelay(void *, unsigned us) { IODelay(us); }   // the TCS poll runs under the DRV-2 lock: a busy wait, never a sleep (P17)
const RscIo gRscIo = {nullptr, rscRd, rscWr, rscSleep, rscDelay};

bool mapRsc()
{
  if (gRscVa) return true;
  IODeviceMemory *m = IODeviceMemory::withRange(kRscDrv2, kRscDrv2Bytes);
  IOMemoryMap *map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
  if (m) m->release();
  if (!map) {
    note("rsc: cannot map apps DRV-2 (%#llx)", (unsigned long long)kRscDrv2);
    return false;
  }
  gRscMap = map;
  gRscVa = uintptr_t(map->getVirtualAddress());
  const uint32_t id = rd32(gRscVa);
  gRsc.layout = pianokeyboard::rscLayout(id);
  gRsc.irqOnly = gArgs.irqOnly;
  note("rsc: apps DRV-2 id %#x (version %u.%u), TCS block +%#x", id, (id >> 16) & 0xff, (id >> 8) & 0xff, kRscTcsBlock);
  return true;
}

int sendWcnVrm(const char *resource, const PianoWcnVrmCmd *cmds, unsigned count, unsigned lockSteps)
{
  uint32_t base = 0;
  for (unsigned i = 0; i < PIANO_WCN_VOTED_RAILS; ++i)
    if (!strncmp(piano_wcn_rail_table[i].cmd_db, resource, 8)) base = gRailAddress[i];
  if (!base || !gRscVa) {
    note("rsc: %s: no RPMh resource of that name (or no DRV-2 mapping), nothing sent", resource);
    return -19;
  }
  uint32_t waits = 0;
  const uint32_t held = __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE);
  if (held && lockSteps) note("rsc: the DRV-2 lock is held by %#x; waiting (at most 2 s)", held);
  if (!lockAcquire(&sm8750_rpmh_drv2_owner, &waits, lockSteps)) {
    note("rsc: the DRV-2 lock stayed held by %#x: %s not voted", __atomic_load_n(&sm8750_rpmh_drv2_owner, __ATOMIC_ACQUIRE),
         resource);
    return -16;
  }
  VrmResult res;
  const int rc = vrmSend(gRsc, gRscIo, base, cmds, count, res);
  lockRelease(&sm8750_rpmh_drv2_owner);
  if (res.tcs >= 0 && !res.done)   // once: what CMD_STATUS still said, now that it can no longer decide completion
    note("rpmh: tcs %d completion timeout: irq_status %#x, cmd_status %#x %#x %#x", res.tcs, res.irq, res.status[0],
         res.status[1], res.status[2]);
  note("rsc: %s (%#x): %u commands through TCS %d %s after %u us (status %#x %#x %#x)", resource, base, count, res.tcs,
       res.done ? "completed" : rc == -16 ? "NOT sent (TCS busy)" : "NOT completed (left in flight, not used again)", res.waitedUs,
       res.status[0], res.status[1], res.status[2]);
  return rc;
}

int wcnVrm(void *, const char *resource, const PianoWcnVrmCmd *cmds, unsigned count)
{
  return sendWcnVrm(resource, cmds, count, 200000);
}

// The PM callback can skip the saving on contention. It still waits for completion of a sent transaction.
int wcnSleepVrm(void *, const char *resource, const PianoWcnVrmCmd *cmds, unsigned count)
{
  return sendWcnVrm(resource, cmds, count, 0);
}

int wcnPmic(void *, uint16_t ppid, uint8_t *status, uint8_t *enable, uint8_t *mode, uint16_t *millivolts)
{
  using namespace pianopower;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  uint8_t regs[7] = {};
  if (spmiRead(gIo, found.apid, 0x08, status, 1) != ReadResult::ok) return -5;
  if (spmiRead(gIo, found.apid, 0x40, regs, 7) != ReadResult::ok) return -5;
  *millivolts = uint16_t(uint16_t(regs[0]) | uint16_t(regs[1]) << 8);
  *mode = regs[5];
  *enable = regs[6];
  return 0;
}

int wcnPmicType(void *, uint16_t ppid, uint8_t *type)
{
  using namespace pianopower;
  if (!mapSpmi()) return -19;
  const Apid found = spmiFindApid(gIo, gArbiter, ppid);
  if (found.apid < 0) return -19;
  return spmiRead(gIo, found.apid, 0x04, type, 1) == ReadResult::ok ? 0 : -5;
}

PIANO_WCN_KERNEL_RAILS(gWcn, PianoWcnTagBt, "PianoBluetooth", wcnVrm, wcnPmic, wcnPmicType);

int hwPmuLock(void *, int take) { return piano_wcn_pmu_lock(&gWcn.rails, take); }
int hwRailsGet(void *)
{
  gWcn.rails.blind = int(gArgs.blind);
  if (!readCmdDb() || !mapRsc()) note("rails: not every resource is known; the helper refuses what it cannot vote");
  return piano_wcn_rails_get(&gWcn.rails, PIANO_WCN_BT);
}
int wcnBtOff(void *)
{
  const BtEn pin = readBtEn();
  if (!pin.read) return false;
  if (gArgs.sampleBtEn) return pin.owner == 0 && piano_wcn_bt_en_sampled_low(pin.type, pin.subtype, pin.regs40, pin.rtSts);
  return piano_wcn_bt_en_low(pin.type, pin.subtype, pin.regs40);
}

int wcnSleepReleaseSafe(void *ctx)
{
  const uintptr_t tlmm = gWin[kWinTlmm].va;
  const uintptr_t wlan = tlmm + kPins[kPinWlanEn].gpio * kTlmmStride;
  const uintptr_t perst = gWlanPerst.va;
  if (!tlmm || !perst || !piano_wcn_wlan_gpio_low(rd32(wlan), rd32(wlan + 4)) ||
      !piano_wcn_wlan_gpio_low(rd32(perst), rd32(perst + 4)))
    return false;
  return wcnBtOff(ctx);
}

// An unpatched PianoWifi may vote the rails without setting a shared owner bit.
unsigned hwRailsPut(void *, bool release, bool systemSleep)
{
  const bool wifiMayOwn = bootArg("piano-wifi", pianoboot::kDefaultWifiLevel) >= 2;
  if (gArgs.sampleBtEn) {
    const unsigned flags = wcnBtSampledPutFlags(release, wifiMayOwn, gArgs.wcnSleepRelease);
    if (!systemSleep && !(flags & PIANO_WCN_FINISH_WLAN_RELEASE))
      return piano_wcn_rails_put_checked(&gWcn.rails, flags, wcnSleepReleaseSafe);
    // Both the opt-in PMU put and its RPMh transactions can skip the saving on contention.
    const uint32_t bound = gWcn.rails.bound_ms;
    gWcn.rails.bound_ms = 1;
    const unsigned owners = piano_wcn_rails_put_with_vrm(&gWcn.rails, flags, wcnSleepReleaseSafe, wcnSleepVrm);
    gWcn.rails.bound_ms = bound;
    return owners;
  }
  const bool wifiAlone = wifiMayOwn && !(piano_wcn_rails_owners(&gWcn.rails) & PIANO_WCN_WLAN);
  const unsigned flags = PIANO_WCN_BT | (release && !wifiAlone ? unsigned(PIANO_WCN_RELEASE) : 0u);
  return piano_wcn_rails_put_checked(&gWcn.rails, flags, wcnBtOff);
}

// ---- BT_EN over SPMI: the observer channel for reads, its owner channel (EE 0 only) for the five registers of BtHw.h.
int hwBtEnInfo(void *, BtEnInfo *out)
{
  if (!gBtEn.read) gBtEn = readBtEn();
  if (!gBtEn.found) return -19;
  out->apid = gBtEn.apid;
  out->owner = gBtEn.owner;
  out->type = gBtEn.type;
  out->subtype = gBtEn.subtype;
  return gBtEn.read ? 0 : -5;
}

int hwPmicRead(void *, uint8_t reg, uint8_t *value, unsigned bytes)
{
  using namespace pianopower;
  if (!gBtEn.found || !mapSpmi()) return -19;
  return spmiRead(gIo, gBtEn.apid, reg, value, bytes) == ReadResult::ok ? 0 : -5;
}

int hwPmicWrite(void *, uint8_t reg, uint8_t value)
{
  const bool allowed = reg == kPgMode || reg == kPgVin || reg == kPgPull || reg == kPgOutSrc || reg == kPgEn;
  if (!allowed || !gBtEn.found || gBtEn.owner != 0) {
    ++gPmicRefused;
    note("pmic: refused a write of BT_EN register %#04x (%s)", reg, !allowed ? "not one of its five" : "not owned by EE 0");
    return -13;
  }
  if (!mapRegion(gChnl, kSpmiChnls + uint64_t(kChnlStride) * uint32_t(gBtEn.apid), kChnlBytes)) return -14;
  // The transaction is PianoSpmi.h's, under the SPMI lock every kext shares (mapped above: nothing inside the hold maps or logs).
  const uintptr_t va = gChnl.va;
  uint32_t st = 0;
  const pianospmi::Result r = pianospmi::write([va](uint32_t off) { return rd32(va + off); },
                                               [va](uint32_t off, uint32_t v) {
                                                 wr32(va + off, v);
                                                 if (off == pianospmi::kCmd) dsb();
                                               },
                                               [](unsigned us) { IODelay(us); }, reg, &value, 1, &st);
  ++gPmicWrites;
  const bool ok = r == pianospmi::Result::ok;
  note("pmic write BT_EN %#04x = %02x: status %08x (%s)", reg, value, st, ok ? "done" : (st & 1u) ? "FAILED/denied" : "timed out");
  return ok ? 0 : -5;
}

PowerOff gPowerOff = PowerOff::runtime;
PowerOff powerOffRequest()
{
  PowerOff reason;
  __atomic_load(&gPowerOff, &reason, __ATOMIC_ACQUIRE);
  return reason;
}
bool hwCancelled(void *) { return powerOffRequest() != PowerOff::runtime; }

const Hw gHw = {nullptr, hwRead, hwWrite, hwUdelay, hwMsleep, hwNow, hwVoteLock, hwPmuLock, hwRailsGet, hwRailsPut,
                hwBtEnInfo, hwPmicRead, hwPmicWrite, hwCancelled, hwStep};

// ---- level 4's files: the partition opened once, a file read whole into memory once (the rampatch is 227 KiB) and sent from there.
struct FwCache {
  char name[24];
  uint8_t *data;
  uint32_t bytes;
};
FwCache gFw;

void fwDrop()
{
  if (gFw.data) IOFreeData(gFw.data, gFw.bytes);
  gFw = {};
}
int fwSize(void *, const char *name, uint32_t *bytes)
{
  const int rc = piano_bt_firmware_stat(name, bytes);
  note("firmware: %s %s", name, rc ? "not on the partition" : "found");
  return rc;
}
int fwRead(void *, const char *name, uint32_t offset, uint8_t *to, uint32_t n)
{
  if (strncmp(gFw.name, name, sizeof gFw.name)) {
    fwDrop();
    uint32_t bytes = 0;
    if (piano_bt_firmware_stat(name, &bytes) || !bytes || bytes > kFirmwareMaxBytes) return PianoBtFwRange;
    uint8_t *data = static_cast<uint8_t *>(IOMallocData(bytes));
    if (!data) return PianoBtFwNoMemory;
    const uint64_t t0 = nowUs();
    if (piano_bt_firmware_read(name, 0, data, bytes)) {
      IOFreeData(data, bytes);
      return PianoBtFwReadError;
    }
    gFw.data = data;
    gFw.bytes = bytes;
    strlcpy(gFw.name, name, sizeof gFw.name);
    note("firmware: image/%s, %u bytes, read in %llu ms (held in memory while it is sent)", name, bytes,
         (unsigned long long)((nowUs() - t0) / 1000));
  }
  if (uint64_t(offset) + n > gFw.bytes) return PianoBtFwRange;
  memcpy(to, gFw.data + offset, n);
  return 0;
}
const FwIo gFwIo = {nullptr, fwSize, fwRead};

// ---- the unit's address: /arm-io/piano-bt bt-address in the locally built ADT (private; never logged).
uint8_t gAddress[6];
bool readAddress()
{
  IORegistryEntry *e = IORegistryEntry::fromPath(kAddressNode, gIODTPlane);
  OSData *d = e ? OSDynamicCast(OSData, e->getProperty(kAddressProperty)) : nullptr;
  const bool copied = d && d->getLength() == 6;
  if (copied) memcpy(gAddress, d->getBytesNoCopy(), 6);
  if (e) e->release();
  if (copied && addressValid(gAddress)) return true;
  if (gArgs.level != 5) return false;  // levels 1..4 retain their private-input-only contract
  e = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  d = e ? OSDynamicCast(OSData, e->getProperty("unique-chip-id")) : nullptr;
  const bool ok = d && deriveAddress(static_cast<const uint8_t *>(d->getBytesNoCopy()), d->getLength(), gAddress);
  if (e) e->release();
  return ok;
}

Bringup gB;   // the port's buffers (3 KiB): a global, not on the kernel stack
uint8_t gNvm[kNvmMaxBytes];

Options bringupOptions(unsigned level, bool haveAddress)
{
  Options o;
  o.level = level;
  o.loopback = gArgs.loop != 0;
  o.release = gArgs.release != 0;
  o.sampleBtEn = gArgs.sampleBtEn;
  o.stopAfter = int(gArgs.stop);
  o.setup.operBaud = gArgs.baud;
  o.setup.peri = gArgs.peri != 0;
  o.setup.resetFirst = gArgs.reset0 != 0;
  o.setup.ibs = gArgs.ibs ? -1 : 0;
  o.setup.deepSleep = 0;
  o.setup.stopAfter = int(gArgs.stop);
  o.setup.nvmBoardOverride = uint16_t(qbt_bt_nvm_bid);
  o.setup.address = haveAddress ? gAddress : nullptr;
  return o;
}

// ------------------------------------------------------------------------------------------------------ the levels' reports
void reportPower(const PowerState &s)
{
  const PianoWcnRails &w = gWcn.rails;
  if (w.step == PianoWcnStepVerify && !w.error) {
    note("rails: up already (state %#x): every rail read back enabled, nothing sent", piano_wcn_rails_owners(&w));
  } else {
    for (unsigned i = 0; i < PIANO_WCN_RAIL_COUNT; ++i) {
      const PianoWcnRail &t = piano_wcn_rail_table[i];
      const PianoWcnRailRecord &r = w.rail[i];
      if (!t.order) {
        note("rail %s %s (%s) ppid %03x: %u mV en %02x -> %u mV en %02x; never voted", t.supply, t.regulator, t.cmd_db, r.ppid,
             r.millivolts, r.enable, r.millivolts_after, r.enable_after);
        continue;
      }
      note("rail %s %s (%s) ppid %03x: before %s %u mV mode %02x en %02x -> sent mode 7%s%s -> after %s %u mV en %02x (rc %d)%s",
           t.supply, t.regulator, t.cmd_db, r.ppid, r.read ? "read" : "unread", r.millivolts, r.mode, r.enable,
           r.voted ? ", voltage" : " (voltage kept)", r.sent_enable ? ", enable" : "", r.read_after ? "read" : "unread",
           r.millivolts_after, r.enable_after, r.rc, r.added ? " (enabled by this vote)" : "");
    }
  }
  note("rails: step %d error %d (%s); state %#x, PMU lock %#x; %u lock waits, max %u ms", w.step, w.error,
       w.error == PianoWcnRailRead ? "a rail could not be read" : w.error == PianoWcnRailVote ? "a vote was refused"
       : w.error == PianoWcnRailDropped ? "a rail came back lower" : w.error == PianoWcnBusy ? "the PMU lock stayed held" : "ok",
       piano_wcn_load(&piano_wcn_rails_state), piano_wcn_load(&piano_wcn_pmu_owner), w.contended, w.max_wait_ms);
  if (s.bten.apid >= 0)
    note("BT_EN APID %d owner EE %u type %02x subtype %02x: before mode %02x vin %02x pull %02x out_src %02x en %02x (%s%s) -> "
         "out_src %02x en %02x; %u PMIC writes%s",
         s.bten.apid, s.bten.owner, s.bten.type, s.bten.subtype, s.regs[0], s.regs[1], s.regs[2], s.regs[4], s.regs[6],
         s.configured ? "the DT's state" : "not the DT's state", s.wasHigh ? ", found high: low 100 ms first" : "", s.after[4],
         s.after[6], s.pmicWrites, s.failedReg ? ", one did not read back" : "");
  if (s.failedReg) note("BT_EN: register %#04x written %02x, read %02x", s.failedReg, s.failedWant, s.failedRead);
  if (!s.error || s.error == kBtStopped)
    note("level 2: %s: rails up (state %#x), BT_EN %s, SW_CTRL in %u, WLAN_EN out %u (not ours)",
         s.error ? "stopped" : "done", piano_wcn_load(&piano_wcn_rails_state), s.high ? "high" : "low", s.swCtrlIo & 1u,
         (s.wlanEnIo >> 1) & 1u);
}

void reportUart(const UartState &u, const Port &p)
{
  note("level 3: GCC QUP2 votes %08x -> %08x (added %08x); branches m-ahb %08x s-ahb %08x core %08x core2x %08x s6 %08x after %u polls",
       u.voteBefore, u.voteAfter, u.added, u.cbcr[kBrMAhb], u.cbcr[kBrSAhb], u.cbcr[kBrCore], u.cbcr[kBrCore2x], u.cbcr[kBrS6],
       u.branchPolls);
  if (u.step == -kStepClocks) return;
  const FwRevision fw = decodeFwRevision(u.fwRevision);
  note("level 3: QUP2 version %08x; SE6 firmware %08x (protocol %u: %s); FIFO interface %s; FIFOs tx %u rx %u words of %u bits",
       u.qupVersion, u.fwRevision, fw.protocol, protocolName(fw.protocol), (u.ifDisable & kFifoIfDisable) ? "OFF" : "on", u.tx.depth,
       u.rx.depth, u.tx.widthBits);
  if (u.step == -kStepSeCheck) return;
  if (u.dfs)
    note("level 3: SE6 source: DFS on (cmd_dfsr %08x), level %u (%u Hz); the RCG is not written", u.dfsCmd, u.clock.level,
         u.clock.sourceHz);
  else
    note("level 3: SE6 source: RCG %u Hz -> %u Hz (cfg %08x -> %08x, update after %u polls)", u.rcgHzBefore, u.clock.sourceHz,
         u.rcgCfgBefore, u.rcgCfgAfter, u.rcgPolls);
  note("level 3: serial clock %u Hz / %u / %u = %u baud (%d ppm); %u set-up writes", u.clock.sourceHz, u.clock.divider,
       u.clock.sampling, u.clock.baud, u.clock.errorPpm, u.planWrites);
  if (u.loopBytes) note("level 3: loopback: %u of %u bytes echoed, %u wrong", u.loopEchoed, u.loopBytes, u.loopMismatch);
  if (u.pinsMuxed || u.step == kStepPins)
    note("level 3: pins gpio24 %08x gpio25 %08x gpio26 %08x gpio27 %08x; IOS %08x (rx line %u, cts %s); %u bytes drained", u.pinCfg[0],
         u.pinCfg[1], u.pinCfg[2], u.pinCfg[3], u.ios, (u.ios & kIosRx) != 0, (u.ios & kIosCts) ? "high: the controller is not ready"
                                                                                                 : "low: the controller is ready",
         u.drained);
  if (!u.error) note("level 3: done: UART at %u baud 8N1, RTS/CTS, polled FIFO (tx %u, rx %u words)", p.baud, p.txDepth, p.rxDepth);
}

// The NVM this climb loaded, for the tablet check: the level-4 note, piano-bt-nvm in the registry and machdep.piano_bt_nvm (level 5).
char gNvmLine[128];
void reportNvm(const SetupResult &r)
{
  char *line = gNvmLine;
  const size_t cap = sizeof gNvmLine;
  if (r.nvmBytes)
    snprintf(line, cap, "%s %u bytes fnv1a %08x; board %04x%s, override %04x%s", r.nvm, r.nvmBytes, r.nvmHash, r.boardId,
             r.boardIdRead ? "" : " (not read)", unsigned(r.nvmBoardAsked),
             r.nvmOverrideMissing ? " (its file is missing: the generic .bin)" : r.nvmOverride ? " (used)" : " (not used)");
  else
    snprintf(line, cap, "none (setup stopped at step %d); override %04x", r.step, unsigned(r.nvmBoardAsked));
  note("bt-nvm1: NVM %s", line);
  char wanted[24];
  if (r.nvmOverrideMissing && nvmName(wanted, sizeof wanted, r.version.romCode, r.nvmBoardAsked))
    note("bt-nvm1: the board NVM %s (override %04x) is not on the firmware partition: fell back to the generic file", wanted,
         unsigned(r.nvmBoardAsked));
}

void reportSetup(const SetupResult &r, const Port &p, bool haveAddress)
{
  char ovr[48] = "";
  if (r.nvmOverride || (!r.boardId || r.boardId == 0xffff))
    snprintf(ovr, sizeof ovr, " (override %04x%s)", unsigned(r.nvmBoardAsked),
             r.nvmOverrideMissing ? ": file missing, .bin" : r.nvmOverride ? "" : ": off");
  note("level 4: version product %08x patch %04x rom %04x soc %08x (rom code 0x%02x); first reset %s", r.version.product,
       r.version.patch, r.version.rom, r.version.soc, r.version.romCode,
       !gArgs.reset0 ? "not sent" : r.reset0 == kSetupOk ? (r.reset0Status ? "answered with an error status" : "answered")
                                                         : setupErrorName(r.reset0));
  if (r.step < 0 && -r.step <= kStepVersion) return;
  note("level 4: %u bit/s%s; rampatch %s (%u bytes, %u segments, %s mode %u); board id %04x%s%s; NVM %s (%u bytes, %u segments, %u tags, "
       "hci %02x -> %02x, baud %02x -> %02x, sleep %02x -> %02x); %u acknowledgements, %u other events",
       r.baud, r.versionAtSpeed.soc ? " (the version read again there)" : "", r.rampatch, r.rampatchPlan.bytes, r.rampatchPlan.segments,
       r.rampatchPlan.kind == FwKind::elf ? "ELF" : "TLV", r.rampatchPlan.mode, r.boardId, r.boardIdRead ? "" : " (not read)", ovr,
       r.nvm[0] ? r.nvm : "-", r.nvmPlan.bytes, r.nvmPlan.segments, r.nvmInfo.tags, r.nvmInfo.hciBefore, r.nvmInfo.hciAfter,
       r.nvmInfo.baudBefore, r.nvmInfo.baudAfter, r.nvmInfo.sleepBefore, r.nvmInfo.sleepAfter, r.acks, r.unmatched);
  if (r.build[0]) note("level 4: build \"%s\"", r.build);
  if (r.addressRead)
    note("level 4: address: the controller started with %s; %s", r.addressIsNvmDefault ? "its NVM's default" : "another address",
         !haveAddress ? "no private address in this ADT (/arm-io/piano-bt): it stays (a host stack would see it unconfigured)"
         : r.addressSet ? (r.addressRewritten ? "the unit's own set and read back, lost by the reset, written again"
                                              : r.addressKept ? "the unit's own set and read back, kept over the reset"
                                                              : "the unit's own set and read back")
                        : "the unit's own NOT set");
  if (r.step == kStepLocalVersion && !r.error)
    note("level 4: HCI %u revision %04x, LMP %u subversion %04x, manufacturer %04x (%s)", r.local.hci, r.local.hciRevision, r.local.lmp,
         r.local.lmpSubversion, r.local.manufacturer, r.local.manufacturer == kManufacturerQualcomm ? "Qualcomm" : "NOT Qualcomm");
  note("uart: %llu bytes sent, %llu received, %u TX timeouts, %u cancels, %u aborts, %u IBS bytes, %u packets dropped", p.txBytes,
       p.rxBytes, p.txTimeouts, p.cancels, p.aborts, p.ibs, p.droppedPackets);
  if (r.error && r.error != kSetupStopped)
    note("level 4: FAILED at step %d (%s; last opcode %04x status %02x hardware error %02x)", -r.step, setupErrorName(r.error),
         r.lastOpcode, r.lastStatus, r.hardwareError);
  else if (!r.error)
    note("level 4: done: the controller is set up at %u bit/s and idle (no host stack yet: docs/drivers/bluetooth.md levels 5..7)",
         r.baud);
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoBluetooth : public IOService {
  OSDeclareDefaultStructors(PianoBluetooth)
  void run();
  void survey();
  void levels();
  bool publishRadio();
  void transportResult();
  void replayHost(unsigned commandMs);
  void resetTransportStream();
  void flushRx();
  void transportFault(int error);
  void pump();
  bool linksLive() const;
  void pollPublish(uint64_t nowMs, bool force, IdleWait wait);
  bool rxWakeAvailable();
  bool armRxWake();
  void disarmRxWake();
  void waitForWork(uint32_t seen, uint32_t ms);
  static void rxInterrupt(void *);
  void linkEvent(const uint8_t *event, size_t bytes);
  static void transportWake(void *);
  static int transportPower(void *, bool);
  static void thread(void *self, wait_result_t);
  IOLock *fLock = nullptr;
  bool fWant = false, fSuspended = false, fJoined = false;
  unsigned fRuns = 0;
  bool fTransport = false, fPowerRequest = false;
  int fBootError = EAGAIN;
  IOService *fRadio = nullptr;
  uint64_t fNextStats = 0;
  uint64_t fTxPackets = 0, fRxPackets = 0, fCompletions = 0, fLeReports = 0;
  uint64_t fRxOverruns = 0;
  // The LE link's events (bt-lemask1): connections (LE [Enhanced] Connection Complete), Data Length Change, PHY Update Complete,
  // Disconnection Complete; the first few are logged with status/handle/reason only (never an address).
  uint64_t fLeConnections = 0, fLeLengthChanges = 0, fLePhyUpdates = 0, fDisconnections = 0, fLinkEventsLogged = 0;
  bool fFirstTx = false, fFirstRx = false;
  PianoPollBackoff fPoll;      // the worker's idle back-off (run(); its kicks come from transportWake)
  pianoirq::Waiter fWake = {};
  pianoirq::SpiLine fRxLine = {};
  IOSimpleLock *fRxLock = nullptr;
  bool fRxTried = false;    // fLock: attach once, since the kernel has no detach
  bool fRxArmed = false;    // fRxLock: a handler may touch the clocked UART only while armed
  uint32_t fSavedRxMask = 0;
  uint32_t fRxIrqs = 0, fRxProofAt = 0;
  IdleWait fIdleWait = IdleWait::poll;
  // Bit 3 permits parking while dark. While actively polling, a live link keeps 1 ms.
  pianopower::DarkIdle fDarkIdle;
  uint32_t fDark = 0;
  static void darkChanged(void *self);
  uint32_t pollCap() const
  {
    return pianodark::backoffMs(qbt_bt_poll_backoff, __atomic_load_n(&fDark, __ATOMIC_ACQUIRE) != 0, pianodark::kBtBackoffMs);
  }
  uint64_t fPollPublishedAt = 0;
  H4Decoder fTxDecoder, fRxDecoder;
  // FIXLIST 56: the host's configuration commands as last sent (BtHostConfig.h), replayed on a wake climb before the held
  // writes are released; emptied by a host HCI_Reset and when the client closes.
  HostConfigCache fHostConfig;
  H4LeMaskPatcher fLeMask;
  H4ScoTypesPatcher fScoTypes;   // bt-scotypes1: the synchronous packet-type override
  H4SyncEnhancer fEscoHci;       // bt-escohci1: legacy synchronous set-up -> enhanced with HCI data paths
  H4ScoSplitter fScoSplit;       // bt-sco-split: a coalesced SCO rx packet of 2 x rx-len delivered as two rx-len packets
  bool fScoSplitLogged = false;  // the first split's one line
  LeReadyAssist fLeReady;
  uint64_t fLeReadyLogged = 0;
  RadioRssi fRssi;             // bt-radio1: the RSSI of every advertising and inquiry report
  uint64_t fRadioLoggedAt = 0, fRadioLoggedReports = ~0ull;
  uint64_t fRadioLoggedClassic = 0;   // bt-classic2: the classic answers already logged
  H4AudioStats fAudio;         // bt-audio1: ACL/SCO carriage, credits, the synchronous set-up
  uint64_t fAudioChanges = 0, fAudioLoggedAt = 0, fAudioLoggedTraffic = ~0ull, fAudioEventLines = 0;
  // piano-bt-wbs=1 (the wideband lane's detection; no byte changes): the mSBC/CVSD links the controller confirmed and the
  // H2-framed 60-byte SCO rx packets it shipped, for the piano-bt-h4-wbs property.
  uint64_t fWbsMsbcLinks = 0, fWbsCvsdLinks = 0, fWbsH2 = 0;
  bool fWbsLogged = false;
  size_t fObserved = 0;      // the raw stream's bytes already handed to the splitter
  size_t fEscoSeen = 0;      // the raw stream's bytes the enhanced set-up's answer mapper has seen (never behind fObserved)
  size_t fSplitSeen = 0;     // the split stream's bytes already handed to the decoder

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  void stop(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
  void systemWillShutdown(IOOptionBits specifier) override;
  void quiesce(const char *why, bool sleeping);
  void radioStats();
  void audioStats(bool event);
  void wbsObserve(uint8_t type, const uint8_t *packet, size_t bytes);
};

OSDefineMetaClassAndStructors(PianoBluetooth, IOService)

IOService *PianoBluetooth::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoBluetooth::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  qbt_bt_trace_enabled = bootArg("piano-bt-reset-trace", 0) == 1;
  qbt_bt_wait_baseline = gArgs.level == 5 && qbt_bt_trace_enabled &&
                        bootArg("piano-bt-wait-baseline", 0) == 1;
  // On by default at level 5 since bt/hid1 (2026-11-26): the mask fix ran on the tablet on 11-22 (owner-am2: both of bluetoothd's
  // masks patched to 0x185f, no HCI error) and is the only way an LE link reaches GATT. piano-bt-lemask=0 restores the host's mask.
  // piano-bt-poll-backoff=N (default 10 ms, 0 off): an idle worker may poll as far apart as N ms; see PianoPollBackoff.h.
  qbt_bt_poll_backoff = bootArg("piano-bt-poll-backoff", 10);
  if (qbt_bt_poll_backoff > PianoPollBackoff::kCapMs) qbt_bt_poll_backoff = PianoPollBackoff::kCapMs;
  qbt_bt_lemask = bootArg("piano-bt-lemask", gArgs.level == 5 ? 1 : 0) == 1 ? 1 : 0;
  if (gArgs.level == 5) note("bt-lemask1: piano-bt-lemask=%u (machdep.piano_bt_lemask changes it for the next LE Set Event Mask)", qbt_bt_lemask);
  qbt_bt_lerdy = bootArg("piano-bt-lerdy", 1) == 1 ? 1 : 0;
  if (gArgs.level == 5) note("bt-lerdy1: piano-bt-lerdy=%u (machdep.piano_bt_lerdy changes it at run time)", qbt_bt_lerdy);
  qbt_bt_scotypes = bootArg("piano-bt-scotypes", 0) & 0xffffu;
  if (gArgs.level == 5)
    note("bt-scotypes1: piano-bt-scotypes=%#x (0 = the host's own; machdep.piano_bt_scotypes changes it for the next call)", qbt_bt_scotypes);
  qbt_bt_esco_hci = bootArg("piano-bt-esco-hci", 0) == 1 ? 1 : 0;
  if (gArgs.level == 5)
    note("bt-escohci1: piano-bt-esco-hci=%u (1 = legacy synchronous set-up sent as enhanced with HCI data paths; machdep.piano_bt_esco_hci "
         "changes it for the next call)", qbt_bt_esco_hci);
  qbt_bt_wbs = bootArg("piano-bt-wbs", 1) == 1 ? 1 : 0;
  if (gArgs.level == 5 && qbt_bt_wbs)
    note("bt-wbs1: piano-bt-wbs=1 (the wideband lane's detection: mSBC links and H2-framed SCO counted for piano-bt-h4-wbs; "
         "machdep.piano_bt_wbs changes it at run time; no byte changes)");
  {
    const uint32_t bid = bootArg("piano-bt-nvm-bid", kNvmBoardDefault);
    qbt_bt_nvm_bid = bid > 0xffff ? kNvmBoardDefault : bid;
    if (gArgs.level >= 4)
      note("bt-nvm1: piano-bt-nvm-bid=%#x (board NVM when the controller reports board id 0; 0 = the generic .bin;%s next climb)",
           qbt_bt_nvm_bid, gArgs.level == 5 ? " machdep.piano_bt_nvm_bid changes it for the" : " fixed until the");
  }
  if (qbt_bt_trace_enabled) {
    thread_t sampler = nullptr;
    const kern_return_t rc = kernel_thread_start(watchdogTrace, nullptr, &sampler);
    note("bt-reset-watchdog-v1: sampler rc=%d interval_ms=1000", rc);
    if (rc == KERN_SUCCESS) thread_deallocate(sampler);
  }
  note("start: piano-bt=%u delay=%u%s se=%u smmu=%u hwcg=%u spmi=%u%s (WCN7860 Bluetooth on QUP2 SE6 %#llx \"UART14\", SPI %u, BT_EN "
       "PPID 0x%03x)",
       gArgs.level, gArgs.delay, gArgs.delayDefaulted && gArgs.delay == 30 ? " (piano-wifi runs in this boot)" : "", gArgs.se, gArgs.smmu,
       gArgs.hwcg, gArgs.spmi, gArgs.spmiDefaulted && !gArgs.spmi ? " (PianoWifi reads BT_EN in this boot)" : "",
       (unsigned long long)kSe6, kSpiUart14, kBtEnPpid);
  if (gArgs.level >= 2)
    note("levels: 1 survey, 2 power%s%s (baud %u, peri %u, ibs %u, reset0 %u, loop %u, release %u, blind %u, addr %u, stop %u)",
         gArgs.level >= 3 ? ", 3 UART" : "", gArgs.level >= 4 ? ", 4 controller" : "", gArgs.baud, gArgs.peri, gArgs.ibs, gArgs.reset0,
         gArgs.loop, gArgs.release, gArgs.blind, gArgs.addr, gArgs.stop);
  if (gArgs.level > 5) note("piano-bt=%u: levels above 5 are not implemented; running up to level 4", gArgs.level);
  note("level 1: loads only, nothing written (the SPMI observer's read command is the only store)");
  setProperty("piano-bt", gArgs.level, 32);
  fLock = IOLockAlloc();
  if (!fLock) {
    stage(-1, "no lock");
    return true;
  }
  if (gArgs.level == 5) {
    if (!publishRadio()) {
      stage(-500, "bt-path1: no valid address or bluetooth service; the H4 endpoint stays absent");
      return true;
    }
    const qbt_transport_ops ops = {this, transportWake, transportPower};
    const int error = qbt_transport_init(&ops);
    if (error) {
      note("bt-path1: transport initialization failed (%d)", error);
      return true;
    }
    fTransport = true;
    fRxLock = IOSimpleLockAlloc();
    fDarkIdle.start(pianodark::kSlotBt, &PianoBluetooth::darkChanged, this);
    setProperty("piano-bt-h4-rx-overruns", fRxOverruns, 64);
    publishResource("PianoBluetoothStack", this);
    note("bt-path1: bluetooth service published, address present, POSIX H4 endpoint requested at 3200000");
  }
  if (gArgs.level >= 2) fJoined = pianopower::join(this) == kIOReturnSuccess;   // kOff takes the radio down before a sleep
  thread_t t = nullptr;
  if (kernel_thread_start(&PianoBluetooth::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    fBootError = ENOMEM;
    if (fTransport) transportResult();
    return true;
  }
  thread_deallocate(t);
  return true;
}

void PianoBluetooth::stop(IOService *provider)
{
  if (fTransport) qbt_transport_unregister_sysctls();
  IOService::stop(provider);
}

void PianoBluetooth::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-bt");
  static_cast<PianoBluetooth *>(self)->run();
}

// The service's name is the actual IOServiceNameMatching contract in 26C5035r.
// Its three wire properties are OSData, not OSNumber or formatted address text.
bool PianoBluetooth::publishRadio()
{
  if (!readAddress()) return false;
  IORegistryEntry *node = IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane);
  IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
  uint32_t encoding = 1, baud = kOperBaud;
  bool ok = node && chosen && node->setProperty("local-mac-address", gAddress, 6) &&
            chosen->setProperty("mac-address-bluetooth0", gAddress, 6);
  if (node) {
    ok = ok && node->setProperty("transport-encoding", &encoding, sizeof encoding) &&
               node->setProperty("transport-speed", &baud, sizeof baud);
    node->release();
  }
  if (chosen) chosen->release();
  if (!ok) return false;
  IOService *radio = new IOService;
  if (!radio) return false;
  if (!radio->init()) { radio->release(); return false; }
  radio->setName("bluetooth");
  ok = radio->setProperty("device_type", "bluetooth") &&
       radio->setProperty("transport-encoding", &encoding, sizeof encoding) &&
       radio->setProperty("transport-speed", &baud, sizeof baud) &&
       radio->setProperty("local-mac-address", gAddress, 6);
  if (!ok || !radio->attach(IOService::getPlatform())) { radio->release(); return false; }
  fRadio = radio;
  radio->registerService();
  return true;
}

void PianoBluetooth::darkChanged(void *context)
{
  PianoBluetooth *self = static_cast<PianoBluetooth *>(context);
  switch (self->fDarkIdle.next()) {
  case pianodark::Action::enter:
    if (!self->fDarkIdle.enterBegin()) break;
    __atomic_store_n(&self->fDark, 1u, __ATOMIC_RELEASE);
    if (!self->fDarkIdle.enterEnd()) {
      __atomic_store_n(&self->fDark, 0u, __ATOMIC_RELEASE);
      transportWake(self);
      self->fDarkIdle.leaveDone();
      break;
    }
    transportWake(self);
    self->fDarkIdle.did("dark: idle parks on host/UART activity; live links keep 1 ms");
    break;
  case pianodark::Action::leave:
    __atomic_store_n(&self->fDark, 0u, __ATOMIC_RELEASE);
    transportWake(self);
    self->fDarkIdle.leaveDone();
    self->fDarkIdle.did("lit: worker back-off cap %u ms (machdep.piano_bt_poll_backoff)", self->pollCap());
    break;
  case pianodark::Action::none: break;
  }
  self->fDarkIdle.value(self->pollCap());
}

void PianoBluetooth::transportWake(void *context)
{
  PianoBluetooth *self = static_cast<PianoBluetooth *>(context);
  // Tty and display callbacks may run while the worker owns fLock.
  self->fPoll.kick();
  self->fWake.kick();
}

int PianoBluetooth::transportPower(void *context, bool enabled)
{
  PianoBluetooth *self = static_cast<PianoBluetooth *>(context);
  if (!enabled) return ENOTSUP;
  IOLockLock(self->fLock);
  if (self->fSuspended || hwCancelled(nullptr)) { IOLockUnlock(self->fLock); return ENETDOWN; }
  self->fPowerRequest = true;
  if (self->fBootError && self->fRuns) {
    qbt_transport_starting();
    self->fWant = true;
  }
  transportWake(self);
  IOLockUnlock(self->fLock);
  return 0;
}

namespace {
// The owner retains bytes the tty cannot take. portPoll refuses to pop a FIFO
// snapshot unless it fits here, including when portSend polls RX while waiting.
uint8_t gStream[16384], gTransportTx[512];
// The RX bytes after the SCO split filter (a split packet carries a second header) and how many of them the host not taken yet.
uint8_t gSplit[H4ScoSplitter::worstOut(sizeof gStream)];
size_t gSplitHave = 0;
// The TX bytes after the synchronous set-up filter (a converted command is longer than the host's).
uint8_t gTransportTxOut[H4SyncEnhancer::outCap(sizeof gTransportTx)];
}

void PianoBluetooth::resetTransportStream()
{
  gB.port.raw = nullptr;
  gB.port.rawCap = gB.port.rawHave = 0;
  fObserved = 0;
  fEscoSeen = 0;
  gSplitHave = fSplitSeen = 0;
  fTxDecoder.reset();
  fRxDecoder.reset();
  fLeMask.reset();
  fScoTypes.reset();
  fEscoHci.reset();
  fScoSplit.reset();
  fLeReady.reset();
  fAudio.reset();
}

void PianoBluetooth::transportResult()
{
  // Let quiesce publish the off state if a second sleep interrupted bring-up.
  if (hwCancelled(nullptr)) return;
  if (!fBootError && !gB.port.raw) {
    gB.port.raw = gStream;
    gB.port.rawCap = sizeof gStream;
    gB.port.rawHave = fObserved = 0;
  }
  if (!qbt_transport_boot_result(fBootError, gB.setup.build, kOperBaud)) return;
  setProperty("piano-bt-host-ready", fBootError == 0);
  note("bt-path1: H4 controller %s error=%d (fixed 3200000, IBS disabled)", fBootError ? "unavailable" : "ready", fBootError);
}

// FIXLIST 56: on a wake climb (fRuns > 1) the controller is back at its reset defaults while the host's file stayed open and the
// host believes its configuration held (SSP, Secure Connections, scan enable...). Before transportResult() releases the held
// writes, the cached configuration goes out again through the set-up's command path: the port is still in decoder mode (raw is
// null until transportResult), so the Command Complete / Status events are consumed here and never reach the host. A failure
// is logged and never blocks the release.
void PianoBluetooth::replayHost(unsigned commandMs)
{
  if (fRuns <= 1 || gB.port.raw || hwCancelled(nullptr)) return;
  PortSetup ps{&gB.port, nullptr};
  const SetupIo io = portSetupIo(ps);
  const uint64_t t0 = nowUs();
  const HostReplay h = replayHostConfig(fRuns, fHostConfig, io, commandMs, [&](uint16_t opcode, int error, uint8_t status) {
    note("bt-wake56: replay of host command %04x failed (%s, status %02x)", opcode, setupErrorName(error), status);
  });
  note("bt-wake56: host configuration replayed after the wake: %u of %u cached commands sent, %u ok, %u failed%s (%llu ms); "
       "held writes released next", h.sent, h.cached, h.ok, h.failed, h.stopped ? ", stopped: the controller does not answer" : "",
       (unsigned long long)((nowUs() - t0) / 1000));
  setProperty("piano-bt-wake-replay-ok", (unsigned long long)h.ok, 32);
  setProperty("piano-bt-wake-replay-failed", (unsigned long long)h.failed, 32);
}

// LE Meta 0x3e: [0x3e][len][subevent][status][handle lo][handle hi]...; Disconnection Complete 0x05: [05][04][status][handle][reason].
void PianoBluetooth::linkEvent(const uint8_t *ev, size_t bytes)
{
  const char *what = nullptr;
  unsigned status = 255, handle = 0xffff, extra = 0;
  if (bytes >= 6 && ev[0] == 0x3e && (ev[2] == 0x01 || ev[2] == 0x0a || ev[2] == 0x29)) {
    ++fLeConnections;
    what = "LE connection complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = bytes >= 7 ? ev[6] : 255;   // role
  } else if (bytes >= 13 && ev[0] == 0x3e && ev[2] == 0x07) {
    ++fLeLengthChanges;
    what = "LE data length change";
    status = 0;
    handle = le16(ev + 3) & 0xfffu;
    extra = le16(ev + 5);   // max TX octets
  } else if (bytes >= 8 && ev[0] == 0x3e && ev[2] == 0x0c) {
    ++fLePhyUpdates;
    what = "LE PHY update complete";
    status = ev[3];
    handle = le16(ev + 4) & 0xfffu;
    extra = ev[6];   // TX PHY
  } else if (bytes >= 6 && ev[0] == 0x05) {
    ++fDisconnections;
    what = "disconnection complete";
    status = ev[2];
    handle = le16(ev + 3) & 0xfffu;
    extra = ev[5];   // reason
  }
  if (what && ++fLinkEventsLogged <= 32)
    note("bt-lemask1: %s status=%02x handle=%03x %s=%u", what, status, handle,
         ev[0] == 0x05 ? "reason" : ev[2] == 0x07 ? "tx-octets" : ev[2] == 0x0c ? "tx-phy" : "role", extra);
}

// bt-radio1: the receiver's health in properties at every stats turn, and in one console line when the report count changed and
// 30 s have passed (a deaf radio shows as almost every report in the last bucket; docs/drivers/bluetooth.md, "Radio health").
void PianoBluetooth::radioStats()
{
  const RadioRssi::Stats &r = fRssi.stats();
  char le[96], classic[96];
  snprintf(le, sizeof le, "%llu/%llu/%llu/%llu/%llu", r.le[0], r.le[1], r.le[2], r.le[3], r.le[4]);
  snprintf(classic, sizeof classic, "%llu/%llu/%llu/%llu/%llu", r.classic[0], r.classic[1], r.classic[2], r.classic[3], r.classic[4]);
  setProperty("piano-bt-radio-le-rssi", le);
  setProperty("piano-bt-radio-classic-rssi", classic);
  setProperty("piano-bt-radio-le-reports", r.leReports, 64);
  setProperty("piano-bt-radio-classic-results", r.classicResults + r.classicNoRssi, 64);
  setProperty("piano-bt-radio-inquiries", r.inquiries, 64);
  // bt-classic2: the classic procedures as the controller answered them (status 255: none yet; 4 on a page = page timeout).
  setProperty("piano-bt-radio-inquiry-starts", r.inquiryStarts, 64);
  setProperty("piano-bt-radio-inquiry-rejects", r.inquiryRejects, 64);
  setProperty("piano-bt-radio-inquiry-status", (unsigned long long)r.inquiryStatus, 32);
  setProperty("piano-bt-radio-pages", r.pages, 64);
  setProperty("piano-bt-radio-page-rejects", r.pageRejects, 64);
  setProperty("piano-bt-radio-page-status", (unsigned long long)r.pageStatus, 32);
  setProperty("piano-bt-radio-connected", r.connected, 64);
  setProperty("piano-bt-radio-connect-fails", r.connectFails, 64);
  setProperty("piano-bt-radio-connect-status", (unsigned long long)r.connectStatus, 32);
  setProperty("piano-bt-radio-connect-requests", r.connectRequests, 64);
  const uint64_t reports = r.leReports + r.classicResults + r.classicNoRssi + r.inquiries + r.inquiryStarts + r.pages + r.connected +
                           r.connectFails + r.connectRequests;
  const uint64_t now = nowUs();
  if (reports == fRadioLoggedReports || (fRadioLoggedAt && now - fRadioLoggedAt < 30000000)) return;
  fRadioLoggedAt = now;
  fRadioLoggedReports = reports;
  note("bt-radio1: LE reports=%llu rssi>=-60/-75/-90/-100/below=%s best=%d; classic results=%llu (no rssi %llu) rssi=%s best=%d "
       "inquiries=%llu; rssi-unavailable=%llu malformed=%llu",
       r.leReports, le, r.leBest, r.classicResults, r.classicNoRssi, classic, r.classicBest, r.inquiries, r.unavailable, r.malformed);
  const uint64_t classicAnswers = r.inquiryStarts + r.pages + r.connected + r.connectFails + r.connectRequests;
  if (classicAnswers == fRadioLoggedClassic) return;
  fRadioLoggedClassic = classicAnswers;
  note("bt-classic2: inquiry commands=%llu rejected=%llu last-status=%02x; pages=%llu rejected=%llu last-status=%02x; "
       "ACL connected=%llu failed=%llu last-status=%02x; connection requests=%llu",
       r.inquiryStarts, r.inquiryRejects, r.inquiryStatus, r.pages, r.pageRejects, r.pageStatus, r.connected, r.connectFails,
       r.connectStatus, r.connectRequests);
}

// bt-audio1: the audio carriage in properties at every stats turn and at each synchronous set-up step or buffer reply; one console
// line per such step (the first 32), and one when the traffic changed and 30 s have passed (HciH4.h H4AudioStats). Values of
// ff/ffff in the sync line mean "not seen yet".
void PianoBluetooth::audioStats(bool event)
{
  const H4AudioStats::Stats &a = fAudio.stats();
  char acl[224], sco[224], sync[352], buffers[48];
  snprintf(acl, sizeof acl, "tx=%llu/%lluB rx=%llu/%lluB max-tx=%u links=%u outstanding=%llu peak=%llu done=%llu over=%llu other=%llu "
           "events=%llu overflows=%llu", a.aclTx, a.aclTxBytes, a.aclRx, a.aclRxBytes, unsigned(a.maxAclTx), fAudio.bredrLinks(),
           fAudio.outstanding(), a.bredrPeak, a.bredrDone, a.overDone, a.otherDone, a.completedEvents, a.overflows);
  snprintf(sco, sizeof sco, "tx=%llu/%lluB rx=%llu/%lluB rx-flagged=%llu max-tx=%u max-rx=%u done=%llu iso=%llu/%llu split=%llu "
           "odd-len=%llu", a.scoTx, a.scoTxBytes, a.scoRx, a.scoRxBytes, a.scoRxFlagged, unsigned(a.maxScoTx), unsigned(a.maxScoRx),
           a.syncDone, a.isoTx, a.isoRx, fScoSplit.stats().split, fScoSplit.stats().oddLen);
  snprintf(sync, sizeof sync, "setup legacy=%llu/%llu enhanced=%llu/%llu complete=%llu failed=%llu changed=%llu links=%u last status=%02x "
           "link=%02x air=%02x interval=%u rx-len=%u tx-len=%u voice=%04x types=%04x format=%04x paths=%02x/%02x malformed=%llu full=%llu "
           "latency=%04x retx=%02x vendor=%llu/%04x",
           a.setupLegacy, a.acceptLegacy, a.setupEnhanced, a.acceptEnhanced, a.syncComplete, a.syncFailed, a.syncChanged,
           fAudio.syncLinks(), unsigned(a.status), unsigned(a.linkType), unsigned(a.airMode), unsigned(a.interval), unsigned(a.rxLength),
           unsigned(a.txLength), unsigned(a.voiceSetting), unsigned(a.packetTypes), unsigned(a.voiceOrFormat), unsigned(a.inPath),
           unsigned(a.outPath), a.malformed, a.full, unsigned(a.maxLatency), unsigned(a.retransmission), a.vendorCommands,
           unsigned(a.lastVendor));
  if (a.buffers)
    snprintf(buffers, sizeof buffers, "acl=%ux%u sco=%ux%u", unsigned(a.aclLength), unsigned(a.aclCount), unsigned(a.scoLength),
             unsigned(a.scoCount));
  else
    snprintf(buffers, sizeof buffers, "unread");
  setProperty("piano-bt-audio-acl", acl);
  setProperty("piano-bt-audio-sco", sco);
  setProperty("piano-bt-audio-sync", sync);
  setProperty("piano-bt-audio-buffers", buffers);
  if (event) {
    fAudioChanges = fAudio.changes();
    if (++fAudioEventLines <= 32) note("bt-audio1: buffers %s; sync %s", buffers, sync);
    return;
  }
  const uint64_t traffic = a.aclTx + a.aclRx + a.scoTx + a.scoRx + a.isoTx + a.isoRx;
  const uint64_t now = nowUs();
  if (traffic == fAudioLoggedTraffic || (fAudioLoggedAt && now - fAudioLoggedAt < 30000000)) return;
  fAudioLoggedAt = now;
  fAudioLoggedTraffic = traffic;
  note("bt-audio1: acl %s; sco %s", acl, sco);
}

void PianoBluetooth::flushRx()
{
  Port &p = gB.port;
  if (qbt_bt_trace_enabled && !fFirstRx && p.rawHave) {
    fFirstRx = true;
    note("bt-reset-phase: runtime UART first RX bytes=%zu", p.rawHave);
  }
  if (p.rawHave > fEscoSeen) {
    fEscoHci.controller(gStream, fEscoSeen, p.rawHave);   // answers to converted set-ups get the host's legacy opcode back
    fEscoSeen = p.rawHave;   // every raw byte exactly once, also when the splitter below could not keep up
  }
  {
    // bt-sco-split (2026-11-30-bt-hfp finding 2): with the esco-hci switch on, a controller SCO packet of exactly 2 x the
    // negotiated rx-len is re-framed as two rx-len packets before anything else (decoder, counters, host) sees it; the split
    // stream lives in gSplit. An event whose opcode may still need the legacy value back waits (at most 6 bytes) here, until
    // its opcode has arrived. The feed runs with no new bytes too: a packet the last turn could not write goes out now.
    const size_t held = fEscoHci.holdBack();
    const size_t in = p.rawHave > fObserved && held <= p.rawHave - fObserved ? p.rawHave - fObserved - held : 0;
    const H4ScoSplitter::Fed fed =
        fScoSplit.feed(gStream + fObserved, in, gSplit + gSplitHave, sizeof gSplit - gSplitHave, qbt_bt_esco_hci == 1,
                       [&](const H4ScoSplitter::Seen &s) {
          if (!fScoSplitLogged) {
            fScoSplitLogged = true;
            note("bt-sco: splitting %u-byte rx packets into 2 x %u (negotiated rx-len %u)", unsigned(2 * s.rxLen), unsigned(s.rxLen),
                 unsigned(s.rxLen));
          }
        });
    fObserved += fed.in;
    gSplitHave += fed.out;
    if (in) {
      fRxDecoder.feed(gSplit + fSplitSeen, gSplitHave - fSplitSeen, [&](uint8_t type, const uint8_t *packet, size_t bytes) {
        if (!packet) return;
        ++fRxPackets;
        fAudio.onController(type, packet, bytes);
        if (qbt_bt_wbs == 1) wbsObserve(type, packet, bytes);
        CommandComplete cc;
        if (type == kH4Event && parseCommandComplete(packet, bytes, cc)) {
          ++fCompletions;
          if (cc.opcode == kOpReset && cc.retLen == 1 && cc.ret[0] == 0) fLeReady.reset();
          if (fCompletions <= 24) {
            note("bt-path1: command complete opcode=%04x status=%02x", cc.opcode, cc.retLen ? cc.ret[0] : 255);
            if (qbt_bt_trace_enabled)
              note("bt-reset-phase: HCI RX complete opcode=%04x bytes=%zu", cc.opcode, bytes);
          }
        }
        if (type == kH4Event && bytes >= 3 && packet[0] == 0x3e && (packet[2] == 2 || packet[2] == 0x0d)) ++fLeReports;
        if (type == kH4Event) {
          linkEvent(packet, bytes);
          fLeReady.onEvent(packet, bytes, nowUs() / 1000);
          fRssi.onEvent(packet, bytes);
        }
      });
      fSplitSeen = gSplitHave;
      if (fAudio.changes() != fAudioChanges) audioStats(true);
    }
  }
  // The link-ready assist hands its event to the host between two controller packets only (the decoders idle at the end of
  // what they have seen), after every byte received so far, so the stream stays well formed; a full buffer waits for the next
  // pass. The bytes join the raw stream and reach the host through the splitter on the next turn.
  LeReadyAssist::Inject inj;
  if (fRxDecoder.idle() && fScoSplit.idle() && fObserved == p.rawHave && p.rawCap - p.rawHave >= sizeof inj.bytes &&
      fLeReady.due(nowUs() / 1000, qbt_bt_lerdy == 1, inj)) {
    memcpy(gStream + p.rawHave, inj.bytes, inj.len);
    p.rawHave += inj.len;
    if (++fLeReadyLogged <= 32)
      note("bt-lerdy1: injected %s handle=%03x step=%u (no %s from the controller, no GATT/SMP start from the host)",
           inj.kind == LeReadyAssist::kInjectLength ? "LE data length change 27/328" : "LE PHY update complete 1M/1M", inj.handle,
           inj.step, inj.kind == LeReadyAssist::kInjectLength ? "length change" : "PHY update");
  }
  const uint32_t taken = gSplitHave ? qbt_transport_receive(gSplit, uint32_t(gSplitHave)) : 0;
  if (taken) {
    memmove(gSplit, gSplit + taken, gSplitHave - taken);
    gSplitHave -= taken;
    fSplitSeen -= taken;
  }
  // The raw bytes before fObserved all live in gSplit now (the splitter consumed them, and the answer mapper is never behind
  // it); compact them away so the UART ring keeps its room. What is left is a tail an opcode rewrite may still wait for.
  if (fObserved) {
    memmove(gStream, gStream + fObserved, p.rawHave - fObserved);
    p.rawHave -= fObserved;
    fEscoSeen -= fObserved;
    fObserved = 0;
  }
}

// piano-bt-wbs=1 (HciH4.h H4Wbs): the wideband lane's detection over the packets the rx decoder hands out — the
// controller's Synchronous Connection Complete (0x2c) names the link's air coding (transparent 0x03 = mSBC, CVSD
// 0x02 = the narrowband call), and an H2-framed mSBC SCO packet starts with the sync byte 0x01 and one of the four
// sequence words. Counts only; no byte of the stream changes and a CVSD call reads exactly as before.
void PianoBluetooth::wbsObserve(uint8_t type, const uint8_t *packet, size_t bytes)
{
  if (type == kH4Sco && bytes >= 6 && packet[2] == 60 && H4Wbs::h2Sync(packet + 3)) {
    ++fWbsH2;
    if (!fWbsLogged) {
      fWbsLogged = true;
      note("bt-wbs1: H2-framed SCO rx (the wideband lane is live; counters in piano-bt-h4-wbs)");
    }
  } else if (type == kH4Event && bytes == 19 && packet[0] == 0x2c && packet[2] == 0) {   // [code][17][status][handle 2][addr 6][link][interval][window][rx-len 2][tx-len 2][air]
    if (packet[18] == H4Wbs::kAirTransparent) ++fWbsMsbcLinks;
    else if (packet[18] == H4Wbs::kAirCvsd) ++fWbsCvsdLinks;
  }
}

void PianoBluetooth::transportFault(int error)
{
  // Suspend already fenced the file if it won the race. Its quiesce path
  // owns the hardware teardown and the system-sleep rail release.
  if (hwCancelled(nullptr) || !qbt_transport_fault(EIO, kOperBaud)) return;
  fBootError = EIO;
  if (error == kBtRxOverrun) {
    setProperty("piano-bt-h4-rx-overruns", ++fRxOverruns, 64);
    note("bt-path1: H4 RX FIFO overrun; endpoint unavailable");
  } else {
    note("bt-path1: H4 TX failed (%d); endpoint unavailable", error);
  }
  safeOff(gB, gHw, bringupOptions(4, false));
  resetTransportStream();
  setProperty("piano-bt-host-ready", false);
  if (!hwCancelled(nullptr)) qbt_transport_fault_finished();
}

void PianoBluetooth::pump()
{
  Port &p = gB.port;
  // Preserve packet boundaries across open. The first reader gets the whole
  // stream from the UART, including bytes queued before the open.
  if (!qbt_transport_attached()) return;
  (void)portPoll(p);
  if (p.rxOverrun) {
    transportFault(kBtRxOverrun);
    return;
  }
  flushRx();
  const uint32_t n = qbt_transport_tx_take(gTransportTx, sizeof gTransportTx);
  if (n) {
    const bool lemask = qbt_bt_lemask == 1;
    fLeMask.patch(gTransportTx, n, lemask, [&](const H4LeMaskPatcher::Seen &seen) {
      if (fLeMask.stats().masks <= 16)
        note("bt-lemask1: LE event mask %016llx -> %016llx (piano-bt-lemask=%u)", (unsigned long long)seen.from,
             (unsigned long long)seen.to, lemask ? 1u : 0u);
    });
    const uint16_t scotypes = uint16_t(qbt_bt_scotypes);
    fScoTypes.patch(gTransportTx, n, scotypes, [&](const H4ScoTypesPatcher::Seen &seen) {
      if (fScoTypes.stats().commands <= 16)
        note("bt-scotypes1: %s synchronous packet types %04x -> %04x (piano-bt-scotypes=%#x)",
             seen.opcode == H4ScoTypesPatcher::kSetup ? "setup" : "accept", unsigned(seen.from), unsigned(seen.to), unsigned(scotypes));
    });
    const bool escoHci = qbt_bt_esco_hci == 1;
    const size_t m = fEscoHci.host(gTransportTx, n, gTransportTxOut, sizeof gTransportTxOut, escoHci, qbt_bt_wbs == 1,
                                   [&](const H4SyncEnhancer::Seen &seen) {
      if (fEscoHci.stats().commands <= 16)
        note("bt-escohci1: %s %04x -> %04x voice=%04x air=%02x (piano-bt-esco-hci=%u)", seen.opcode == H4SyncEnhancer::kSetup ? "setup" : "accept",
             unsigned(seen.opcode), unsigned(seen.sent), unsigned(seen.voice), unsigned(seen.air), escoHci ? 1u : 0u);
    });
    fTxDecoder.feed(gTransportTxOut, m, [&](uint8_t type, const uint8_t *packet, size_t bytes) {
      if (!packet) return;
      ++fTxPackets;
      fAudio.onHost(type, packet, bytes);
      if (type == kH4Acl) fLeReady.onHostAcl(packet, bytes);
      if (type == kH4Command) fHostConfig.observe(packet, bytes);
      if (qbt_bt_trace_enabled && fTxPackets <= 24 && type == kH4Command && bytes >= 3)
        note("bt-reset-phase: HCI TX queued opcode=%04x bytes=%zu", le16(packet), bytes);
    });
    if (fAudio.changes() != fAudioChanges) audioStats(true);
    const int rc = m ? portSend(p, gTransportTxOut, uint32_t(m), 1000, [](void *context) {
      static_cast<PianoBluetooth *>(context)->flushRx();
    }, this) : 0;
    if (qbt_bt_trace_enabled && !fFirstTx && !rc) {
      fFirstTx = true;
      note("bt-reset-phase: runtime UART first TX bytes=%u", n);
    }
    if (rc && rc != kBtCancelled) {
      transportFault(rc);
      return;
    }
    if (!rc) flushRx();
  }
  if (nowUs() >= fNextStats) {
    fNextStats = nowUs() + 5000000;
    setProperty("piano-bt-h4-rx-bytes", p.rxBytes, 64);
    setProperty("piano-bt-h4-tx-bytes", p.txBytes, 64);
    setProperty("piano-bt-h4-completions", fCompletions, 64);
    setProperty("piano-bt-h4-le-reports", fLeReports, 64);
    setProperty("piano-bt-h4-le-connections", fLeConnections, 64);
    setProperty("piano-bt-h4-le-length-changes", fLeLengthChanges, 64);
    setProperty("piano-bt-h4-le-phy-updates", fLePhyUpdates, 64);
    setProperty("piano-bt-h4-disconnections", fDisconnections, 64);
    setProperty("piano-bt-h4-le-masks", fLeMask.stats().masks, 64);
    setProperty("piano-bt-h4-le-masks-patched", fLeMask.stats().patched, 64);
    setProperty("piano-bt-h4-le-mask-resyncs", fLeMask.stats().resyncs, 64);
    setProperty("piano-bt-lemask", (unsigned long long)qbt_bt_lemask, 32);
    setProperty("piano-bt-lerdy", (unsigned long long)qbt_bt_lerdy, 32);
    setProperty("piano-bt-scotypes", (unsigned long long)qbt_bt_scotypes, 32);
    setProperty("piano-bt-h4-scotypes-patched", fScoTypes.stats().patched, 64);
    {
      const H4SyncEnhancer::Stats &e = fEscoHci.stats();
      char esco[160];
      snprintf(esco, sizeof esco, "commands=%llu converted=%llu skipped=%llu mapped=%llu waiting=%u last-status=%02x resyncs=%llu",
               e.commands, e.converted, e.skipped, e.mapped, fEscoHci.waiting(), unsigned(e.lastStatus), e.resyncs);
      setProperty("piano-bt-esco-hci", (unsigned long long)qbt_bt_esco_hci, 32);
      setProperty("piano-bt-h4-esco-hci", esco);
      char wbs[128];
      snprintf(wbs, sizeof wbs, "msbc-links=%llu cvsd-links=%llu h2-rx=%llu msbc-conversions=%llu", fWbsMsbcLinks, fWbsCvsdLinks,
               fWbsH2, fEscoHci.stats().msbc);
      setProperty("piano-bt-wbs", (unsigned long long)qbt_bt_wbs, 32);
      setProperty("piano-bt-h4-wbs", wbs);
    }
    setProperty("piano-bt-h4-lerdy-features", fLeReady.stats().features, 64);
    setProperty("piano-bt-h4-lerdy-host-started", fLeReady.stats().hostStarted, 64);
    setProperty("piano-bt-h4-lerdy-injected-length", fLeReady.stats().injectedLength, 64);
    setProperty("piano-bt-h4-lerdy-injected-phy", fLeReady.stats().injectedPhy, 64);
    setProperty("piano-bt-h4-backpressure", p.backpressurePolls, 64);
    const auto &framing = fRxDecoder.stats();
    setProperty("piano-bt-h4-resyncs", framing.resyncs, 64);
    setProperty("piano-bt-h4-oversized", framing.oversized, 64);
    setProperty("piano-bt-h4-ibs", framing.ibs, 64);
    radioStats();
    audioStats(false);
    note("bt-path1: H4 stats rx=%llu tx=%llu packets=%llu/%llu completions=%llu LE-reports=%llu retained=%lu backpressure=%llu TX-timeouts=%u resyncs=%llu oversized=%llu IBS=%llu",
         p.rxBytes, p.txBytes, fRxPackets, fTxPackets, fCompletions, fLeReports, (unsigned long)p.rawHave, p.backpressurePolls, p.txTimeouts,
         framing.resyncs, framing.oversized, framing.ibs);
  }
}

void PianoBluetooth::survey()
{
  char line[300];
  const bool codecOk = codecSelfCheck(line, sizeof line);
  note("codec self check: %s", line);

  stage(1, "GCC: the QUP2 wrapper's and SE6's clocks, the SE6 clock source (read only)");
  const Clocks c = surveyClocks(load, gArgs.hwcg != 0);
  reportClocks(c);

  stage(2, "TLMM: the UART's pins, the PMU's WLAN_EN and SW_CTRL (read only)");
  const Pins p = surveyPins(load);
  reportPins(p);

  stage(3, "QUP2 wrapper and SE6 (read only, only when clocked; never the FIFO windows)");
  const Se s = surveySe(c, gArgs.se != 0, load);
  reportSe(s, c);

  SmmuStream m;
  if (gArgs.smmu) {
    stage(4, "SMMU: the entries of the wrapper's stream 0x423 (read only)");
    m = surveySmmu(kStreamQup2, [](uint32_t off) { return load(kSmmu + off); });
    reportSmmu(m);
  } else {
    note("stage 4: SMMU skipped (piano-bt-smmu=0)");
  }

  if (gArgs.spmi) {
    stage(5, "BT_EN over the SPMI observer channel (observer reads)");
    // The PMU lock keeps a PianoWifi that takes it (docs/drivers/bluetooth.md section 7.2) off the same peripheral meanwhile.
    gWcn.rails.bound_ms = 5000;
    const bool held = !piano_wcn_pmu_lock(&gWcn.rails, 1);
    gBtEn = readBtEn();
    if (held) piano_wcn_pmu_lock(&gWcn.rails, 0);
    gWcn.rails.bound_ms = 0;
    reportBtEn(gBtEn);
  } else {
    note("stage 5: BT_EN not read (%s)", gArgs.spmiDefaulted ? "PianoWifi reads it in this boot; piano-bt-spmi=1 overrides" : "piano-bt-spmi=0");
  }

  // The summary (one line, also the piano-bt-survey property) and what it means for the next levels.
  bool pinsAsDt = true;
  for (unsigned i = kPinCts; i <= kPinRx; ++i) pinsAsDt = pinsAsDt && pinAsDt(kPins[i], decodePin(p.pin[i].cfg, p.pin[i].io));
  const int level = btEnLevel(gBtEn);
  const FwRevision fw = decodeFwRevision(s.fwRevision);
  const PinDecode wlan = decodePin(p.pin[kPinWlanEn].cfg, p.pin[kPinWlanEn].io), sw = decodePin(p.pin[kPinSwCtrl].cfg, p.pin[kPinSwCtrl].io);
  char summary[240];
  snprintf(summary, sizeof summary, "bt_en %s owner %s | wlan_en %u sw_ctrl %u | se6 %s%s | uart pins %s | smmu 0x423 %s | codec %s",
           level < 0 ? "?" : level ? "high" : "low", gBtEn.read ? (gBtEn.owner == 0 ? "apps" : "other") : "?", wlan.out, sw.in,
           c.seOn ? "clocked" : "unclocked", s.read ? (fw.protocol == kProtoUart ? " uart" : " NOT-uart") : "", pinsAsDt ? "as dt" : "not as dt",
           !gArgs.smmu ? "skipped" : m.error ? "?" : !m.count ? "none" : ((m.found[0].s2cr >> 16) & 3u) == 1 ? "bypass" : "translate",
           codecOk ? "ok" : "FAILED");
  setProperty("piano-bt-survey", summary);
  note("summary: %s", summary);
  if (s.read && fw.protocol != kProtoUart)
    note("verdict: SE6 does not carry the UART protocol (protocol %u): stop; the boot chain configures SE6 differently than "
         "for Ubuntu", fw.protocol);
  else if (gBtEn.read && gBtEn.owner != 0)
    note("verdict: BT_EN's SPMI peripheral is owned by EE %u, not the apps processor: level 2 cannot drive it from here", gBtEn.owner);
  else
    note("verdict: level 3 %s; level 2 %s", c.seOn ? "finds SE6 clocked already" : "votes SE6's clocks first",
         level == 1 ? "finds BT_EN already high (something powered the Bluetooth side)" : "raises BT_EN after the shared rails");
  stage(6, "the survey is done");
  note("level 1: %llu MMIO loads, 0 MMIO stores; %u SPMI observer reads; %u pages mapped, %u map failures", (unsigned long long)gLoads,
       gSpmiReads, gPageCount, gMapFailures);
  {   // the SPMI lock every kext shares (PianoSpmi.h): this kext's transactions and waits, and every kext's
    char lockLine[360];
    pianospmi::format(lockLine, sizeof lockLine);
    note("%s", lockLine);
  }
  unmapAll();
}

// One climb of the ladder under fLock. A pending power-off request cancels the climb.
void PianoBluetooth::levels()
{
  unsigned level = gArgs.level > 4 ? 4 : gArgs.level;
  fBootError = EIO;
  ++fRuns;
  note("levels 2..%u: climb %u%s", level, fRuns, fRuns > 1 ? " (after a wake)" : "");
  if (!mapWindows()) {
    stage(-200, "levels 2+: the windows could not be mapped; nothing was written");
    if (fTransport) transportResult();
    return;
  }
  if (level >= 4) {
    const char *partition = nullptr;
    int rc = PianoBtFwNotReady;
    for (unsigned i = 0; i < 30 && rc == PianoBtFwNotReady && !hwCancelled(nullptr); ++i) {
      rc = piano_bt_firmware_open(&partition);
      if (rc == PianoBtFwNotReady) IOSleep(1000);
    }
    if (rc) {
      note("level 4 not run: no firmware partition (%d: %s); %s", rc, piano_bt_firmware_error(rc),
           fTransport ? "level 5 refused before power/UART" : "continuing only to level 3");
      if (fTransport) {
        stage(-500, "bt-path3: firmware unavailable; no power/UART/controller attempted");
        transportResult();
        return;
      }
      level = 3;
    }
  }
  const bool haveAddress = level >= 4 && gArgs.addr && readAddress();
  if (level >= 4) note("level 4: %s", haveAddress ? "a private address is in this ADT: it will be set (never logged)"
                                                  : gArgs.addr ? "no usable private address in this ADT: the NVM's default stays"
                                                               : "piano-bt-addr=0: the NVM's default stays");
  if (fTransport && !haveAddress) {
    piano_bt_firmware_close();
    stage(-500, "bt-path1: controller identity unavailable; bring-up refused");
    transportResult();
    return;
  }
  const Options o = bringupOptions(level, haveAddress);
  stage(200, "level 2: the shared rails and BT_EN");
  int rc = powerOn(gB, gHw, o);
  reportPower(gB.power);
  writeSummary("level 2");
  if (rc) {
    stage(gB.power.step, rc == kBtStopped ? "level 2 stopped here on request" : "level 2 stopped here");
    if (rc != kBtStopped)
      note("level 2: FAILED at step %d (%s): BT_EN low, the rails put; nothing above this level ran", -gB.power.step,
           bringupErrorName(rc));
  }
  if (!rc && level >= 3) {
    stage(300, "level 3: the UART (clocks, source, engine, loopback, pins)");
    rc = uartUp(gB, gHw, o);
    reportUart(gB.uart, gB.port);
    writeSummary("level 3");
    if (rc) {
      stage(gB.uart.step, rc == kBtStopped ? "level 3 stopped here on request" : "level 3 stopped here");
      if (rc != kBtStopped)
        note("level 3: FAILED at step %d (%s): the UART stopped, BT_EN low, clocks and rails back", -gB.uart.step, bringupErrorName(rc));
    }
  }
  if (!rc && level >= 4) {
    stage(400, "level 4: the controller (HCI over the UART)");
    rc = controllerUp(gB, gHw, o, gFwIo, gNvm, sizeof gNvm);
    reportSetup(gB.setup, gB.port, haveAddress);
    reportNvm(gB.setup);
    setProperty("piano-bt-nvm", gNvmLine);
    if (fTransport) qbt_transport_set_nvm(gNvmLine);
    writeSummary("level 4");
    if (rc && rc != kBtStopped) stage(-401, "level 4 stopped before the controller was set up");
  }
  fwDrop();
  piano_bt_firmware_close();
  memset(gAddress, 0, sizeof gAddress);
  gB.up = !rc;
  char state[160];
  snprintf(state, sizeof state, "level %u %s step %d%s%s", level, !rc ? "up" : rc == kBtStopped ? "stopped" : "FAILED",
           !rc ? (level >= 4 ? gB.setup.step : level >= 3 ? gB.uart.step : gB.power.step) : piano_bt_stage, rc ? " " : "",
           rc ? bringupErrorName(rc) : "");
  setProperty("piano-bt-state", state);
  note("state: %s; rails %#x", state, piano_wcn_load(&piano_wcn_rails_state));
  if (!rc) stage(int32_t(level * 100 + 99), "the ladder reached its level");
  fBootError = !rc && level == 4 && gB.setup.step == kStepLocalVersion ? 0 : EIO;
  if (fTransport) {
    if (!fBootError) replayHost(o.setup.commandMs);   // a wake climb: the host's configuration before its held writes
    if (fBootError) safeOff(gB, gHw, bringupOptions(4, false));
    transportResult();
  }
}

// Any link the controller holds: a BR/EDR ACL link, a synchronous (SCO/eSCO) one or an LE one. A keyboard, a mouse, a headset
// and an A2DP stream are all one of these, so the worker never backs off while one exists.
bool PianoBluetooth::linksLive() const
{
  return fAudio.bredrLinks() || fAudio.syncLinks() || fLeReady.liveLinks();
}

namespace {
constexpr uint32_t kRxWakeData = kSRxFifoWatermark | kSRxFifoLast;
constexpr uint32_t kRxWakeCauses = kRxWakeData | kSRxFifoWriteError;
}

bool PianoBluetooth::rxWakeAvailable()
{
  if (!fRxTried && fRxLock) {
    fRxTried = true;
    // DT SPI 461 is GIC INTID 493. The source is still masked by uartUp().
    const IOReturn rc = fRxLine.attach(kSpiUart14 + 32, false, rxInterrupt, this);
    note("dark idle UART RX interrupt attach: %#x", rc);
  }
  return fRxLine.live();
}

bool PianoBluetooth::armRxWake()
{
  const uintptr_t se = gWin[kWinSe].va;
  const auto irq = IOSimpleLockLockDisableInterrupt(fRxLock);
  const bool live = fRxLine.live();
  if (live) {
    fSavedRxMask = rd32(se + kSIrqEn);
    // A stale watermark/last latch with an empty FIFO would re-wake us.
    // A second FIFO check after arming covers data racing the clear.
    wr32(se + kSIrqClear, kRxWakeData);
    wr32(se + kSIrqEn, kRxWakeCauses);
    fRxArmed = true;
    wr32(se + kSeIrqEn, kSeIrqSecondary);
    dsb();
  }
  IOSimpleLockUnlockEnableInterrupt(fRxLock, irq);
  return live && !(rd32(se + kRxFifoStatus) & kRxWordsMask) && !(rd32(se + kSIrqStatus) & kSRxFifoWriteError);
}

void PianoBluetooth::disarmRxWake()
{
  if (!fRxLock) return;
  const auto irq = IOSimpleLockLockDisableInterrupt(fRxLock);
  if (fRxArmed) {
    const uintptr_t se = gWin[kWinSe].va;
    wr32(se + kSeIrqEn, 0);
    wr32(se + kSIrqEn, fSavedRxMask);
    dsb();
    fRxArmed = false;
  }
  IOSimpleLockUnlockEnableInterrupt(fRxLock, irq);
}

void PianoBluetooth::rxInterrupt(void *context)
{
  auto *self = static_cast<PianoBluetooth *>(context);
  const auto irq = IOSimpleLockLockDisableInterrupt(self->fRxLock);
  bool armed = self->fRxArmed;
  bool rx = false;
  if (armed) {
    const uintptr_t se = gWin[kWinSe].va;
    rx = (rd32(se + kSIrqStatus) & kRxWakeCauses) != 0;
    // Mask the level source before EOI. Leave the status and FIFO to pump().
    wr32(se + kSeIrqEn, 0);
    dsb();
    if (rx) __atomic_add_fetch(&self->fRxIrqs, 1u, __ATOMIC_RELEASE);
  }
  IOSimpleLockUnlockEnableInterrupt(self->fRxLock, irq);
  if (!rx) self->fRxLine.stray();
  if (armed) transportWake(self);
}

void PianoBluetooth::waitForWork(uint32_t seen, uint32_t ms)
{
  // Register the wait and then recheck the generation. Host, display and IRQ
  // kicks can arrive between pump(), arming the UART and blocking here.
  IOLockUnlock(fLock);
  if (ms) fWake.wait(seen, ms);
  else fWake.wait(seen);
  IOLockLock(fLock);
}

// The state line for machdep.piano_bt_poll_state, at most once a second (and at each transition when forced).
void PianoBluetooth::pollPublish(uint64_t nowMs, bool force, IdleWait wait)
{
  if (!fTransport || (!force && wait == fIdleWait && nowMs - fPollPublishedAt < 1000)) return;
  fIdleWait = wait;
  fPollPublishedAt = nowMs;
  const bool parked = wait == IdleWait::host || wait == IdleWait::uart;
  const char *mode = wait == IdleWait::uart ? "uart" : wait == IdleWait::host ? "host" : wait == IdleWait::probe ? "probe" : "poll";
  char line[208];
  snprintf(line, sizeof line, "max=%u cur=%u base=%u wakeups/s=%u backoffs=%u resets=%u kicks=%u turns=%llu links=%u idle=%s rx-irqs=%u",
           fPoll.maxSeen, parked ? 0u : wait == IdleWait::probe ? kRxWakeProbeMs : fPoll.cur, fPoll.base, fPoll.perSecond,
           fPoll.backoffs, fPoll.resets, fPoll.kicks(), (unsigned long long)fPoll.turns,
           fAudio.bredrLinks() + fAudio.syncLinks() + fLeReady.liveLinks(), mode, __atomic_load_n(&fRxIrqs, __ATOMIC_ACQUIRE));
  qbt_transport_set_poll_state(line);
}

void PianoBluetooth::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (qbt_bt_wait_baseline) {
    note("bt-reset-baseline-v1: waiting for saved baseline");
    qbt_transport_wait_for_baseline();
    note("bt-reset-baseline-v1: released");
  }
  if (qbt_bt_trace_enabled) note("bt-reset-phase: delayed hardware survey begin");
  survey();
  if (gArgs.level < 2) {
    unmapRegion(gCore);
    unmapRegion(gCnfg);
    unmapRegion(gObsv);
    return;
  }
  IOLockLock(fLock);
  fWant = !fSuspended;
  fPoll.init(1);
  for (;;) {
    const uint32_t seen = fWake.now();
    if (hwCancelled(nullptr) || fSuspended || (!fWant && !fPowerRequest && (!fTransport || fBootError))) {
      waitForWork(seen, 0);
      continue;
    }
    bool hold = false;   // this turn did a bring-up or a power step: the next poll stays fast
    if (fTransport && qbt_transport_take_recovery()) {
      setProperty("piano-bt-host-ready", false);
      note("bt-path1: client closed; resetting the H4 controller before reopen");
      safeOff(gB, gHw, bringupOptions(4, false));
      resetTransportStream();
      fHostConfig.clear();   // the next client configures its controller itself
      fWant = true;
    }
    if (fWant) {
      fWant = false;
      hold = true;
      if (qbt_bt_trace_enabled) note("bt-reset-phase: hardware bring-up begin");
      levels();
      if (qbt_bt_trace_enabled) note("bt-reset-phase: hardware bring-up end error=%d", fBootError);
    } else if (fPowerRequest) {
      hold = true;
      transportResult();
    }
    fPowerRequest = false;
    const uint64_t io0 = gB.port.rxBytes + gB.port.txBytes;
    const bool attached = fTransport && qbt_transport_attached();
    if (attached && !fBootError && gB.up && !hwCancelled(nullptr)) pump();
    // Work: bytes moved on the wire this turn (a packet either way) or still queued above. Hold: a link exists (a keyboard, a
    // mouse, a headset, an A2DP stream) or the turn did a bring-up: the worker never backs off then.
    const bool work = gB.port.rxBytes + gB.port.txBytes != io0 || qbt_transport_tx_pending() != 0;
    const uint64_t nowMs = nowUs() / 1000;
    const uint32_t wasMs = fPoll.cur;
    const bool dark = __atomic_load_n(&fDark, __ATOMIC_ACQUIRE) != 0;
    const uint32_t cap = pollCap();
    const bool live = linksLive();
    const uint32_t ms = fPoll.step(cap, work, hold || live, nowMs);
    const bool ready = fTransport && !fBootError && gB.up && !hwCancelled(nullptr);
    const bool busy = work || hold || live || gB.port.rawHave;
    if (dark && ready && !busy && attached) rxWakeAvailable();
    const IdleWait idle = idleWait(dark, ready, busy, attached, fRxLine.live(),
                                   __atomic_load_n(&fRxIrqs, __ATOMIC_ACQUIRE) != fRxProofAt);
    if (idle == IdleWait::probe || idle == IdleWait::uart) {
      if (armRxWake()) {
        pollPublish(nowMs, ms != wasMs, idle);
        waitForWork(seen, idle == IdleWait::probe ? kRxWakeProbeMs : 0u);
      }
      disarmRxWake();
    } else {
      pollPublish(nowMs, ms != wasMs, idle);
      waitForWork(seen, idle == IdleWait::host ? 0u : ms);
    }
  }
}

// Off: whatever runs stops at its next poll, then everything this driver holds is let go (BtBringup.h safeOff). Synchronous: the
// engine's cancels, one SPMI write, the vote word and at most six rail transactions.
void PianoBluetooth::quiesce(const char *why, bool sleeping)
{
  // Fence the file and reject late boot results before waiting for a running
  // worker. The tty lock is released before acquiring fLock.
  PowerOff reason = sleeping ? PowerOff::sleep : PowerOff::shutdown;
  if (sleeping) {
    PowerOff expected = PowerOff::runtime;
    if (!__atomic_compare_exchange(&gPowerOff, &expected, &reason, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE) &&
        expected == PowerOff::shutdown) return;
  } else {
    __atomic_store(&gPowerOff, &reason, __ATOMIC_RELEASE);
  }
  if (fTransport) qbt_transport_suspend(sleeping, kOperBaud);
  IOLockLock(fLock);
  const bool wasUp = gB.up;
  fBootError = ENETDOWN;
  fSuspended = true;
  fWant = fPowerRequest = false;
  disarmRxWake();
  fRxProofAt = __atomic_load_n(&fRxIrqs, __ATOMIC_ACQUIRE);
  transportWake(this);
  if (fTransport) setProperty("piano-bt-host-ready", false);
  safeOff(gB, gHw, bringupOptions(gArgs.level, false), reason);
  const bool retained = gB.power.railsHeld;
  resetTransportStream();
  IOLockUnlock(fLock);
  if (retained) {
    note("%s: BT_EN low could not be confirmed; keeping the Bluetooth rail owner", why);
    return;
  }
  note("%s: the radio is off (%s; BT_EN low, the UART stopped, the clock votes and the rails let go; rails state %#x)", why,
       wasUp ? "it was up" : "it was not up", piano_wcn_load(&piano_wcn_rails_state));
}

IOReturn PianoBluetooth::setPowerState(unsigned long state, IOService *)
{
  if (!fLock || gArgs.level < 2) return pianopower::kAckNow;
  if (state == pianopower::kOff) {
    quiesce("system sleep", true);
    return pianopower::kAckNow;
  }
  IOLockLock(fLock);
  PowerOff expected = PowerOff::sleep, running = PowerOff::runtime;
  if (fSuspended && powerOffRequest() == expected && (!fTransport || qbt_transport_resume()) &&
      __atomic_compare_exchange(&gPowerOff, &expected, &running, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
    fSuspended = false;
    fWant = true;
    fBootError = EAGAIN;
    transportWake(this);
    note("wake: the ladder climbs again to level %u", gArgs.level > 4 ? 4 : gArgs.level);
  }
  IOLockUnlock(fLock);
  return pianopower::kAckNow;
}

void PianoBluetooth::systemWillShutdown(IOOptionBits specifier)
{
  if (fLock && gArgs.level >= 2) quiesce("shutdown or restart", false);
  IOService::systemWillShutdown(specifier);
}
