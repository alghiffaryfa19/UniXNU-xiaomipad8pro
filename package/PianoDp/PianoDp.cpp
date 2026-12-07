// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDp: USB-C DisplayPort Alt Mode for macOS 27 on piano (SM8750), native at EL1. Design, ladder and test plan:
// docs/drivers/displayport.md (B8). Facts and their sources: DpHw.h. Level 1 is read only:
//   piano-dp=1  D1, the survey (DpSurvey.h): PianoDpu's display gate, DISPCC's DP clocks, the DP controller's blocks each only with its
//               own clocks on (version, HPD and AUX state, link, stream), the QMP PHY's DP half only with the PHY's power domain and
//               clocks on (DP_COM mode and orientation, the DP PHY's revision, power-down, mode, status), the DPU's DP side (every CTL
//               and LM, MERGE_3D, INTF0/INTF3, the TOP words) and what of it is free for a DP path, the orientation and DIO4485 pins.
//               Every MMIO access is a load. Then D2, the port events: registered with PianoPower's client contract
//               (PianoAdspContract.h, piano_port_events), every USB-C port notification the DSP sends is decoded (DpPort.h) and its
//               changes logged per port: attach, detach, DisplayPort entry and exit, pin assignment, orientation, HPD up and down,
//               IRQ_HPD, with what a plug would program (logged, never written). Event-driven: the thread sleeps until PianoPower hands
//               it a notification (PianoPower must run at level 2 for any to come). The first HPD-high re-reads the survey's gates.
// Further arguments: piano-dp-survey=0 (no survey: no MMIO at all), piano-dp-raw=N (the bytes of the first N notifications, default
// 16), piano-dp-delay=S (wait S s before the survey, default 0). D6's arguments (piano-dp-fake*, DpFake.h) are NativeGopDisplay's; this
// kext only logs the configuration they make. The injectable AUX and combo-PHY engines are built as separate objects.
// The isolated Phase 2A profile also needs piano-dp-train=1 and piano-dp-live=1.
// Without piano-dp the driver declines in probe() and maps nothing.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <PianoAdspContract.h>
#include <PianoPowerContract.h>
#include <PianoUsbcArbiter.h>
#include "DpSurvey.h"
#include "DpPort.h"
#include "DpFake.h"
#include "DpAuxEngine.h"
#include "DpExternalModes.h"
#include "DpConnector.h"
#include "DpSleepGate.h"
#include "DpSm8750.h"
#include "DpSm8750Kernel.h"
#include "DpSession.h"
#include "../PianoDpu/DpuDpKernel.h"
#include "../PianoDpu/PianoDpuFlipClient.h"

using namespace pianodp;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_dp_stage = 0;
}

namespace {

struct Args {
  uint32_t level, survey, raw, delay, train;
  // The D1 survey reads DISPCC behind GCC's enabled and hardware-gated display AHB branch under PianoDpu's rule
  // (piano-dpu-ahb-vote=1, the level-2 default); the strict rule (else) reads nothing there.
  bool hwGatedAhb;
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
  gArgs.level = bootArg("piano-dp", pianoboot::kDefaultDpLevel);
  gArgs.train = gArgs.level > 1 ? bootArg("piano-dp-train", 1) : 0;
  gArgs.survey = bootArg("piano-dp-survey", 1);
  gArgs.raw = bootArg("piano-dp-raw", 16);
  if (gArgs.raw > 1000) gArgs.raw = 1000;
  gArgs.delay = bootArg("piano-dp-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  const uint32_t dpu = bootArg("piano-dpu", pianoboot::kDefaultDpuLevel);
  gArgs.hwGatedAhb = bootArg("piano-dpu-ahb-vote", dpu >= 2 ? 1 : 0) == 1;
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[480];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoDp: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_dp_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// The live sleep gate (DpSleepGate.h sleepGateRefuses): on a boot with system sleep (piano-sleep=1) a route is admitted only while
// sleep is disabled at run time (pmset disablesleep 1 sets the root domain's SleepDisabled) — unless this service is in the power tree
// with the X6 lane and the kernel lets a driver cancel a suspend (piano-sleep-cancel=1): then setPowerState(kOff) closes a live route
// on the worker's own ladder before the freeze, and a route that did not close cancels the suspend. Without both, a live route could be
// frozen mid-stream (the 2026-11-28 C0 rule, kept for a service that is not joined or cannot cancel).
bool dpSleepBlocked(bool joined)
{
  bool disabled = false;
  if (bootArg("piano-sleep", 0) == 1) {
    IOService *root = IOService::getPMRootDomain();
    OSObject *value = root ? root->copyProperty("SleepDisabled") : nullptr;
    disabled = value == kOSBooleanTrue;
    if (value) value->release();
  }
  return pianodp::sleepGateRefuses(bootArg("piano-sleep", 0) == 1, joined, bootArg("piano-sleep-cancel", 0) == 1, disabled);
}

bool liveWitness(uint64_t epoch, uint8_t orientation)
{
  const int gpio = dpBoardOrientation();
  PianoUsbcDpObservation sample{};
  piano_usbc_dp_observation(&sample);
  return sample.epoch == epoch && dpWitness(sample, nowMs(), gpio, orientation);
}

// Explicit ldr, as PianoDpu does. This file has no store helper.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// PianoDpu's scheme: a page is mapped (device memory, uncached) the first time one of its words is loaded, and every page is unmapped
// after the pass. The survey touches about 40 pages: GCC, TCSR, DISPCC, the DP controller, the QMP PHY, the DPU's TOP/CTL/LM/MERGE_3D/
// INTF pages, three TLMM pins.
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 48;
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

const char *onOff(uint32_t cbcr) { return pianodpu::branchOn(cbcr) ? "on" : "off"; }

// What a refused connect named (the DPU's answer, pianodpd::Result): the attended log's line per mode tried.
const char *scanoutResultName(pianodpd::Result result)
{
  using pianodpd::Result;
  switch (result) {
    case Result::offline: return "PianoDpu has no DP scanout (its arena is off this boot)";
    case Result::ok: return "accepted";
    case Result::stale: return "the generation retired during the connect";
    case Result::busy: return "the scanout is busy (the panel is not ready, or its lock is taken)";
    case Result::mode: return "the timing does not fit (wide bus, link cap, refresh)";
    case Result::resources:
      return "the DPU path is taken (a CTL, the mixer pair, MERGE_3D, or a free pipe: the cursor plane reserves DMA4 while it is enabled)";
    case Result::budget: return "the MDP clock or the bandwidth vote cannot carry it beside the panel";
    case Result::backend: return "the provider or the DPU failed while bringing it up";
    case Result::held: return "the previous lease is still held";
  }
  return "?";
}
constexpr unsigned kConnectTries = 4;   // connect attempts per trained link across the admitted modes

// ------------------------------------------------------------------------------------------------------------ the report
void reportGate(const Survey &s)
{
  const pianodpu::ClockGate &g = s.mdss;
  note("gate: %s (gcc disp ahb %08x, dispcc mdss gdsc %08x ahb %08x mdp %08x)", g.why, g.gccDispAhb, g.gdsc, g.ahb, g.mdp);
  if (!s.clocks.read) {
    note("dispcc dp clocks: not read (GCC's display AHB clock is off: DISPCC itself is not readable)");
    return;
  }
  const DpClocks &c = s.clocks;
  note("dispcc dp branches: aux %08x (%s) link %08x (%s) link_intf %08x (%s) pixel0 %08x (%s) pixel1 %08x (%s) crypto %08x (%s) "
       "usb_router_link_intf %08x (%s)", c.aux, onOff(c.aux), c.link, onOff(c.link), c.linkIntf, onOff(c.linkIntf), c.pixel0,
       onOff(c.pixel0), c.pixel1, onOff(c.pixel1), c.crypto, onOff(c.crypto), c.routerLinkIntf, onOff(c.routerLinkIntf));
  const Rcg aux = rcg(c.auxRcg[0], c.auxRcg[1]), link = rcg(c.linkRcg[0], c.linkRcg[1]), px0 = rcg(c.pixel0Rcg[0], c.pixel0Rcg[1]),
            px1 = rcg(c.pixel1Rcg[0], c.pixel1Rcg[1]);
  note("dispcc dp rcgs: aux %08x/%08x (%s, source %u, half-divider %u) link %08x/%08x (%s, source %u) pixel0 %08x/%08x (%s, source "
       "%u, mode %u, M %08x N %08x D %08x) pixel1 %08x/%08x (%s) link divider %08x", c.auxRcg[0], c.auxRcg[1],
       aux.on ? "root on" : "root off", aux.source, aux.halfDivider, c.linkRcg[0], c.linkRcg[1], link.on ? "root on" : "root off",
       link.source, c.pixel0Rcg[0], c.pixel0Rcg[1], px0.on ? "root on" : "root off", px0.source, px0.mode, c.pixel0Rcg[2],
       c.pixel0Rcg[3], c.pixel0Rcg[4], c.pixel1Rcg[0], c.pixel1Rcg[1], px1.on ? "root on" : "root off", c.linkDiv);
}

void reportCtrl(const Survey &s)
{
  const DpCtrl &d = s.ctrl;
  if (!d.core) {
    note("dp controller: %s", d.why);
    return;
  }
  const Version v = hwVersion(d.hwVersion);
  note("dp ahb: hw version %08x (%u.%u.%u), sw reset %08x, phy ctrl %08x, clk ctrl %08x active %08x, intr %08x %08x %08x %08x, mask4 %08x",
       d.hwVersion, v.major, v.minor, v.step, d.swReset, d.phyCtrl, d.clkCtrl, d.clkActive, d.intr[0], d.intr[1], d.intr[2], d.intr[3],
       d.intrMask4);
  note("dp aux: hpd ctrl %08x (detection %s), hpd int status %08x (state %s), mask %08x, reftimer %08x, event times %08x %08x; aux "
       "ctrl %08x (%s), trans ctrl %08x, timeout count %08x, limits %08x, status %08x", d.hpdCtrl, (d.hpdCtrl & 1u) ? "on" : "off",
       d.hpdIntStatus, hpdStateName(hpdState(d.hpdIntStatus)), d.hpdIntMask, d.hpdRefTimer, d.hpdEventTime[0], d.hpdEventTime[1],
       d.auxCtrl, (d.auxCtrl & 1u) ? "enabled" : "disabled", d.auxTransCtrl, d.auxTimeoutCount, d.auxLimits, d.auxStatus);
  if (d.link)
    note("dp link: mainlink ctrl %08x (%s), state ctrl %08x, configuration %08x (%u lanes), total %08x active %08x misc %08x, lane map "
         "%08x, mainlink ready %08x, levels %08x, tu %08x", d.mainlinkCtrl, (d.mainlinkCtrl & 1u) ? "enabled" : "off", d.stateCtrl,
         d.configCtrl, configuredLanes(d.configCtrl), d.totalHorVer, d.activeHorVer, d.misc, d.laneMap, d.mainlinkReady, d.levels, d.tu);
  if (d.stream)
    note("dp p0: bist %08x, timing engine %08x (%s), intf config %08x, hsync %08x, vsync period %08x, display hctl %08x, tpg %08x",
         d.p0Bist, d.p0TimingEn, (d.p0TimingEn & 1u) ? "on" : "off", d.p0IntfConfig, d.p0HsyncCtl, d.p0VsyncPeriod, d.p0DisplayHctl,
         d.p0Tpg);
  note("dp controller: %s", d.why);
}

void reportPhy(const Survey &s)
{
  const pianousbhost::Clocks &c = s.usb;
  if (!s.phy.read) {
    note("qmp: not read (the PHY's power domain or its aux/com_aux clock is off: usb3 phy gdsc %08x, aux %08x, com_aux %08x, pipe "
         "%08x, tcsr usb3 clkref %08x)", c.phyGdsc, c.aux, c.comAux, c.pipe, c.clkrefUsb3);
    return;
  }
  const DpPhy &p = s.phy;
  const pianousbhost::Qmp &q = p.com;
  const unsigned o = pianousbhost::qmpOrientation(q.typec);
  note("qmp dp_com: mode %08x (%s), sw reset %08x, power down %08x, swi %08x, typec %08x (%s), typec pwrdn %08x, reset ovrd %08x (dp "
       "reset %s, usb3 reset %s); usb3 pcs status %08x power down %08x start %08x", q.phyMode, pianousbhost::qmpModeName(q.phyMode),
       q.swReset, q.powerDown, q.swi, q.typec, o == 0 ? "lanes by the PHY's own CC input" : o == 1 ? "normal" : "reverse", q.typecPwrdn,
       q.resetOvrd, (q.resetOvrd & kOvrdDpReset) ? "held" : "released", (q.resetOvrd & kOvrdUsbReset) ? "held" : "released",
       q.pcsStatus1, q.pcsPowerDown, q.pcsStart);
  char pd[64];
  pdCtlText(p.pdCtl, pd, sizeof pd);
  note("qmp dp phy: revision %02x %02x %02x %02x, cfg %08x cfg_1 %08x, pd_ctl %08x (%s: %s), mode %08x, vco div %08x, status %08x "
       "(tsync %s, ready %s), aux int status %08x; dp serdes c_ready %08x (%s) cmn %08x (freq %s, pll %s)", p.revision[0] & 0xffu,
       p.revision[1] & 0xffu, p.revision[2] & 0xffu, p.revision[3] & 0xffu, p.cfg, p.cfg1, p.pdCtl, pd, pdCtlVerdict(p.pdCtl), p.mode,
       p.vcoDiv, p.status, (p.status & kPhyTsyncDone) ? "done" : "no", (p.status & kPhyReady) ? "yes" : "no", p.auxIntStatus,
       p.cReadyStatus, (p.cReadyStatus & kCReady) ? "ready" : "not ready", p.cmnStatus, (p.cmnStatus & kCmnFreqDone) ? "done" : "no",
       (p.cmnStatus & kCmnPllLocked) ? "locked" : "not locked");
  note("qmp dp phy aux_cfg0..9 as found: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", p.auxCfg[0] & 0xffu, p.auxCfg[1] & 0xffu,
       p.auxCfg[2] & 0xffu, p.auxCfg[3] & 0xffu, p.auxCfg[4] & 0xffu, p.auxCfg[5] & 0xffu, p.auxCfg[6] & 0xffu, p.auxCfg[7] & 0xffu,
       p.auxCfg[8] & 0xffu, p.auxCfg[9] & 0xffu);
}

void reportPath(const Survey &s, char *summary, size_t size)
{
  using namespace pianodpu;
  const SecondPath &p = s.path;
  if (!p.read) {
    note("dpu dp side: not read (the display gate is closed)");
    snprintf(summary, size, "dpu not read");
    return;
  }
  const PathView v = viewPath(p);
  if (!v.readable) {
    note("dpu dp side: resource snapshot incomplete");
    snprintf(summary, size, "dpu resource state unknown");
    return;
  }
  note("dpu top: intf sel %08x, dp phy intf sel %08x, intr en %08x (intf0 underrun %s vsync %s) status %08x", p.intfSel, p.dpPhyIntfSel,
       p.intrEn, ((p.intrEn >> kIntrIntfUnderrun[0]) & 1u) ? "on" : "off", ((p.intrEn >> kIntrIntfVsync[0]) & 1u) ? "on" : "off",
       p.intrStatus);
  for (unsigned i = 0; i < kCtlCount; ++i) {
    const CtlView c = viewCtl(p.ctls[i]);
    if (!((v.busyCtls >> i) & 1u) && i != 1) continue;   // the busy ones and CTL1 (the DP path's first choice)
    note("dpu ctl%u: top %08x (%s, group %u), intf %#x, lm %#x, pipes %#x fetch %#x, merge_3d %#x, dsc %#x, flush %08x%s", i,
         p.ctls[i].top, c.video ? "video" : "command", c.group, c.intfs, c.lms, c.pipes, c.fetch, c.merge3d, c.dsc, p.ctls[i].flush,
         (v.busyCtls >> i) & 1u ? "" : " (free)");
  }
  for (unsigned i = 0; i < kLmCount; ++i) {
    const LmView l = viewLm(p.lms[i]);
    if (!p.lms[i].outSize && !l.stagedPipes && !((v.busyLms >> i) & 1u)) continue;
    note("dpu lm%u: out %ux%u, op %08x%s, staged pipes %#x from stage %d%s", i, l.out.w, l.out.h, p.lms[i].opMode,
         l.right ? " (right of a pair)" : "", l.stagedPipes, l.firstStage, (v.busyLms >> i) & 1u ? "" : " (in no CTL: stale)");
  }
  note("dpu merge_3d: 0 %08x/%08x 1 %08x/%08x 2 %08x/%08x 3 %08x/%08x (mux/mode)", p.merge3d[0][0], p.merge3d[0][1], p.merge3d[1][0],
       p.merge3d[1][1], p.merge3d[2][0], p.merge3d[2][1], p.merge3d[3][0], p.merge3d[3][1]);
  for (unsigned k = 0; k < 2; ++k) {
    const IntfRegs &f = p.intf[k];
    const IntfTiming t = viewIntf(f);
    note("dpu intf%u (%s): en %08x (timing engine %s), config %08x config2 %08x, %ux%u (htotal %u vtotal %u), mux %08x, status %08x, "
         "frame count %08x, intr en %08x status %08x", k ? 3u : 0u, k ? "DP MST" : "DP", f.en, t.enabled ? "running" : "off", f.config,
         f.config2, t.hactive, t.vactive, t.htotal, t.vtotal, f.mux, f.status, f.frameCount, f.intrEn, f.intrStatus);
  }
  if (v.panelCtl >= 0)
    note("dpu: the panel's path is ctl%d (intf %#x, lm %#x, merge_3d %#x); busy: ctls %#x, lms %#x, merge_3d %#x, intfs %#x", v.panelCtl,
         v.panelIntfs, v.panelLms, v.panelMerge3d, v.busyCtls, v.busyLms, v.busyMerge3d, v.busyIntfs);
  else
    note("dpu: no CTL drives INTF1/INTF2 (the panel's path was not found); busy: ctls %#x, lms %#x", v.busyCtls, v.busyLms);
  if (v.fourK)
    note("dpu verdict: ctl%d, lm%d/lm%d, merge_3d 1 and intf0 appear idle in the snapshot",
         v.dpCtl, 2 * v.dpLmPair, 2 * v.dpLmPair + 1);
  else
    note("dpu verdict: DP path ctl %d, lm pair %d (lm%d/lm%d), merge_3d 1 %s, intf0 %s: %s", v.dpCtl, v.dpLmPair,
         v.dpLmPair >= 0 ? 2 * v.dpLmPair : -1, v.dpLmPair >= 0 ? 2 * v.dpLmPair + 1 : -1, v.merge3d1Free ? "free" : "taken",
         v.intf0Running ? "running" : v.intf0Free ? "free" : "taken",
         v.dpCtl >= 0 && v.dpLmPair >= 0 && v.intf0Free ? "narrow-path candidates appear idle" : "no idle DP path candidate");
  snprintf(summary, size, "panel ctl%d lm %#x; dp ctl%d lm pair %d merge_3d1 %s intf0 %s", v.panelCtl, v.panelLms, v.dpCtl, v.dpLmPair,
           v.merge3d1Free ? "free" : "taken", v.intf0Running ? "running" : v.intf0Free ? "free" : "taken");
}

void reportPins(const Survey &s)
{
  using namespace pianousbhost;
  const PinDecode o = decodePin(s.pins.orientation.cfg, s.pins.orientation.io), a = decodePin(s.pins.sda.cfg, s.pins.sda.io),
                  b = decodePin(s.pins.scl.cfg, s.pins.scl.io);
  note("pins: gpio%u (Type-C orientation) cfg %08x io %08x: in %u (%s), pull %s; gpio%u/gpio%u (DIO4485 I2C) function %u/%u, in %u/%u; "
       "the DIO4485 is not read (an I2C read takes the pins)", kGpioOrientation, s.pins.orientation.cfg, s.pins.orientation.io, o.in,
       o.in ? "reverse" : "normal or none", pullName(o.pull), kGpioMuxSda, kGpioMuxScl, a.function, b.function, a.in, b.in);
}

// One line for a re-read after a plug: the gates and the words that would change if anything lit the path.
void reportGatesAgain(const Survey &s, const char *why)
{
  note("%s: dispcc dp aux %s link %s pixel0 %s; dp controller %s; qmp %s%s%s; intf0 %s", why, s.clocks.read ? onOff(s.clocks.aux) : "?",
       s.clocks.read ? onOff(s.clocks.link) : "?", s.clocks.read ? onOff(s.clocks.pixel0) : "?", s.ctrl.core ? "clocked" : "not clocked",
       s.phy.read ? pianousbhost::qmpModeName(s.phy.com.phyMode) : "not read", s.phy.read ? ", dp pd_ctl " : "",
       s.phy.read ? pdCtlVerdict(s.phy.pdCtl) : "", s.path.read ? (pianodpu::viewIntf(s.path.intf[0]).enabled ? "running" : "off") : "?");
}

void reportFake()
{
  FakeArgs a;
  a.dp = gArgs.level;
  a.plug = bootArg("piano-dp-fake", 0);
  a.boot = bootArg("piano-dp-fake-boot", 0);
  a.unplug = bootArg("piano-dp-fake-unplug", 0);
  a.cycles = bootArg("piano-dp-fake-cycles", 0);
  a.primary = bootArg("piano-dp-fake-primary", 0);
  char mode[32] = {}, mm[32] = {};
  if (PE_parse_boot_arg_str("piano-dp-fake-mode", mode, sizeof mode)) a.mode = mode;
  if (PE_parse_boot_arg_str("piano-dp-fake-mm", mm, sizeof mm)) a.mm = mm;
  const FakeConfig c = fakeConfig(a);
  if (!c.armed) {
    if (a.plug || a.boot) note("D6 fake display: off (%s)", c.note);
    return;
  }
  char when[96];
  if (c.atBoot) snprintf(when, sizeof when, "connected from its start");
  else snprintf(when, sizeof when, "hot-plugged %u s after its start", c.plugS);
  char cycle[96] = "";
  if (c.unplugS) snprintf(cycle, sizeof cycle, ", then unplugged and plugged every %u s, %u plugs in all, ending plugged", c.unplugS, c.cycles);
  note("D6 fake display (NativeGopDisplay's second instance, RAM-backed, no hardware): %ux%u@%u, %ux%u mm, primary %u; %s%s%s%s",
       c.width, c.height, c.hz, c.widthMm, c.heightMm, c.primary, when, cycle, *c.note ? "; " : "", c.note);
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoDp : public IOService {
  OSDeclareDefaultStructors(PianoDp)

  // Port notifications from PianoPower's thread, drained by ours.
  static constexpr unsigned kRing = 16;
  IOSimpleLock *fLock = nullptr;
  PianoPortEvent fRing[kRing];
  DpConnector fConnector;
  bool fTrainingAvailable = false;
  pianodpd::Stream fStream = pianodpd::Stream::off;
  IOLock *fStreamLock = nullptr;
  IOService *fDpu = nullptr;
  DpAuxEngine *fAux = nullptr;
  StreamSession fSession;
  DpTrainingTicket fTicket;
  DpDiscovery fDiscovery;
  DpLink fLink{};
  pianodpd::Sink fSink;
  DpExternalModes fModes;
  uint64_t fNextConnect = 0;
  unsigned fConnectRetries = 0, fConnectTries = 0;
  bool fStreamOnline = false;
  uint32_t fFrame = 0;
  uint64_t fLastFrameMs = 0, fFrameReportDue = 0;
  unsigned fHead = 0, fCount = 0;
  uint32_t fDropped = 0, fDroppedLogged = 0;
  PortState fPorts[kPorts];
  uint32_t fEvents = 0, fInvalid = 0;
  bool fResurveyed = false;
  // The live switches (machdep.piano_usbc.dp/lanes/dio_usb, PianoUsbcArbiter.h) and the last admitted route for a re-admission.
  DpComboPhy *fCombo = nullptr;
  pianodp::SleepGate fSleep;   // X6: the power-tree sleep gate (DpSleepGate.h); joined only when the live structure is armed
  bool fPowerJoined = false;
  PortEvent fLastRoute{};
  DpTrainingTicket fLastTicket;
  bool fHaveLast = false, fKeepUsb2 = true, fRefused = false;
  unsigned fAppliedLevel = 0;
  uint32_t fAppliedKey = ~0u;
  int32_t fLanes = 0;
  const char *fLevelWhy = "";
  uint64_t fReportedEpoch = ~0ull;
  uint32_t fReported = ~0u;

  static void thread(void *self, wait_result_t);
  unsigned liveLevel();
  void reportPlan(const DpAuxEngine &aux, unsigned level);
  static void portEvent(void *context, const PianoPortEvent *event);
  void run();
  void runSurvey(bool full);
  void handle(const PianoPortEvent &e);
  bool trainLink(const PortEvent &e, DpAuxEngine &aux, const DpTrainingTicket &ticket);
  void logRaw(const PianoPortEvent &e);
  void publishPort(unsigned port);
  void connectStream();
  bool drainStream();
  bool serviceStream();
  IOReturn scanout(pianodpd::Request &, const void *connection = nullptr, const void *data = nullptr);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;   // X6 (DpSleepGate.h)
  using IOService::callPlatformFunction;
  IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
};

OSDefineMetaClassAndStructors(PianoDp, IOService)

IOService *PianoDp::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoDp::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  if (dpTrainingEnabled(gArgs.level, gArgs.train))
    note("start: piano-dp=%u: D3 discovery requested, D1 survey %s, D2 port events need piano-power=2",
         gArgs.level, gArgs.survey ? "enabled" : "disabled");
  else
    note("start: piano-dp=%u%s: read only: %s the port events (D2: needs piano-power=2, whose DSP sends them); nothing is written", gArgs.level,
         gArgs.level > 1 ? " (training disarmed)" : "",
         gArgs.survey ? "the D1 survey (DP controller, QMP DP half, the DPU's DP side, each block behind its clock gate), then"
                      : "no survey (piano-dp-survey=0: no MMIO at all), only");
  reportFake();
  setProperty("piano-dp", gArgs.level, 32);
  fLock = IOSimpleLockAlloc();
  if (!fLock) {
    stage(-1, "no port lock");
    return true;
  }
  fStream = pianodpd::streamProfile(bootArg);
  if (fStream != pianodpd::Stream::off) {
    fStreamLock = IOLockAlloc();
    if (!fStreamLock) fStream = pianodpd::Stream::off;
  }
  thread_t t = nullptr;
  retain(); // The worker and its port-event registration live for the boot.
  if (kernel_thread_start(&PianoDp::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    IOSimpleLockFree(fLock);
    fLock = nullptr;
    if (fStreamLock) IOLockFree(fStreamLock);
    fStreamLock = nullptr;
    fStream = pianodpd::Stream::off;
    release();
    return true;   // stays attached and does nothing more
  }
  thread_deallocate(t);
  if (fStream != pianodpd::Stream::off) registerService();
  return true;
}

void PianoDp::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-dp");
  auto *service = static_cast<PianoDp *>(self);
  service->run();
  service->release();
}

// X6 (DpSleepGate.h): the sleep lane. kOff blocks live admissions at once, wakes the worker and waits bounded for the worker's
// closed confirmation (its own ladder closes the route and drains the stream); an unconfirmed quiesce cancels the suspend instead
// of freezing a live DP route (piano-sleep-cancel, PianoPowerContract.h). asleep stays set through a refused cancellation, so no
// NEW admission can start; kOn clears it either way. Nothing here touches MMIO.
IOReturn PianoDp::setPowerState(unsigned long state, IOService *)
{
  if (state == pianopower::kOff) {
    if (!fPowerJoined || !fTrainingAvailable) return pianopower::kAckNow;
    fSleep.suspend();
    thread_wakeup((event_t)this);
    const uint64_t deadline = nowMs() + 700;
    while (!fSleep.mayFreeze() && nowMs() < deadline) IOSleep(20);
    if (!fSleep.mayFreeze()) {
      const IOReturn result = pianopower::cancelSystemSleep("PianoDp", "the DP route did not close for the suspend");
      if (result == kIOReturnSuccess) note("DP suspend cancelled: the route closes while awake (piano-sleep-cancel)");
      else note("DP suspend cancellation refused (%#x): asleep keeps new admissions off until kOn", result);
    }
    return pianopower::kAckNow;
  }
  if (fPowerJoined && fTrainingAvailable) {
    fSleep.resume();
    thread_wakeup((event_t)this);   // re-evaluate the live switches now, not at the next 1 s tick
  }
  return pianopower::kAckNow;
}

// PianoPower's thread: copy and wake ours (PianoAdspContract.h rule 2).
void PianoDp::portEvent(void *context, const PianoPortEvent *event)
{
  PianoDp *self = static_cast<PianoDp *>(context);
  IOSimpleLockLock(self->fLock);
  if (self->fTrainingAvailable && (event->length < 13 || event->data[12] == 0)) {
    PianoUsbcDpObservation sample{};
    piano_usbc_dp_observation(&sample);
    self->fConnector.ingest(decodeLivePortEvent(event->data, event->length), sample, nowMs());
  }
  if (self->fCount < kRing) {
    const unsigned slot = (self->fHead + self->fCount) % kRing;
    self->fRing[slot] = *event;
    self->fCount++;
  } else {
    self->fDropped++;
  }
  IOSimpleLockUnlock(self->fLock);
  thread_wakeup((event_t)self);
}

void PianoDp::runSurvey(bool full)
{
  Survey s;
  survey(s, load, gArgs.hwGatedAhb);
  if (full) {
    reportGate(s);
    reportCtrl(s);
    reportPhy(s);
    char summary[160];
    reportPath(s, summary, sizeof summary);
    reportPins(s);
    char line[240];
    snprintf(line, sizeof line, "dp %s; qmp %s; %s", s.ctrl.core ? "clocked" : "not clocked",
             s.phy.read ? pianousbhost::qmpModeName(s.phy.com.phyMode) : "not read", summary);
    setProperty("piano-dp-survey", line);
    note("summary: %s", line);
  } else {
    reportGatesAgain(s, "after the first HPD high, read again");
  }
  note("%s: %u MMIO loads, 0 stores; %u pages mapped, %u map failures", full ? "survey done" : "re-read done", s.loads, gPageCount,
       gMapFailures);
  unmapAll();
}

void PianoDp::logRaw(const PianoPortEvent &e)
{
  const uint8_t *d = e.data;
  char hex[3 * PIANO_PORT_EVENT_MAX + 1];
  unsigned at = 0;
  const uint32_t n = e.length < PIANO_PORT_EVENT_MAX ? e.length : PIANO_PORT_EVENT_MAX;
  for (uint32_t i = 0; i < n && at + 4 < sizeof hex; ++i) {
    static const char digits[] = "0123456789abcdef";
    if (i && (i % 4) == 0) hex[at++] = ' ';
    hex[at++] = digits[d[i] >> 4];
    hex[at++] = digits[d[i] & 15];
  }
  hex[at] = 0;
  note("event #%u: %u bytes: %s", e.sequence, e.length, hex);
}

void PianoDp::publishPort(unsigned port)
{
  const PortState &s = fPorts[port];
  char key[20], value[120];
  snprintf(key, sizeof key, "piano-dp-port%u", port);
  snprintf(value, sizeof value, "%s, mux %u, %s, pin %c, HPD %s; %u events, %u plugs, %u unplugs, %u IRQ_HPD",
           s.attached ? (s.dp ? "DisplayPort" : "attached") : "detached", s.mux, orientationName(s.orientation),
           pinInfo(s.pin).letter, s.hpd ? "high" : "low", s.events, s.plugs, s.unplugs, s.irqs);
  setProperty(key, value);
}

IOReturn PianoDp::scanout(pianodpd::Request &request, const void *connection, const void *data)
{
  return fDpu->callPlatformFunction(pianodpd::kScanoutFunction, false, &request, const_cast<void *>(connection),
                                    const_cast<void *>(data), this);
}

IOReturn PianoDp::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
  using namespace pianodpd;
  if (!name || !name->isEqualTo(kSubmitFunction))
    return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);
  auto *r = static_cast<Request *>(p1);
  if (!r || !valid(*r) || r->action != pianodpd::Action::present || !p2) return kIOReturnBadArgument;
  if (fStream != Stream::desktop) return kIOReturnUnsupported;
  if (!IOLockTryLock(fStreamLock)) return kIOReturnBusy;
  r->result = Result::offline;
  IOReturn status = kIOReturnSuccess;
  if (fStreamOnline && fSession.current(r->generation))
    status = scanout(*r, nullptr, p2);
  IOLockUnlock(fStreamLock);
  return status;
}

void PianoDp::connectStream()
{
  using namespace pianodpd;
  using namespace pianodpu::dp;
  fNextConnect = 0;
  if (!fTicket.current()) return;
  if (!fDpu) {
    auto *dict = IOService::serviceMatching(kPianoDpuServiceClass);
    if (dict) {
      fDpu = IOService::copyMatchingService(dict);
      dict->release();
    }
  }
  const Source source{
    this,
    [](void *p, uint64_t gen) { return static_cast<PianoDp *>(p)->fSession.current(gen); },
    [](void *p, uint32_t hz, const DpMsaTu &msa) {
      return dpBoard().startStream(static_cast<PianoDp *>(p)->fLink, hz, msa);
    },
    [](void *p) { return static_cast<PianoDp *>(p)->fAux->sendVideo(); },
    [](void *p) { return static_cast<PianoDp *>(p)->fAux->pushIdle(); },
    [](void *) { return dpBoard().stopStream(); },
  };
  Result reason = Result::busy;
  if (fDpu) {
    reason = Result::mode;
    for (size_t i = 0; i < fModes.count && fTicket.current(); ++i) {
      const auto &timing = fModes.modes[i];
      if (fStream == Stream::pattern && timing != kTest1080p60) continue;
      fSession.begin(fTicket);
      Request request{.action = pianodpd::Action::connect, .generation = fSession.generation()};
      const Connection connection{fSink, timing, fLink};
      ++fConnectTries;
      const IOReturn status = scanout(request, &connection, &source);
      reason = status == kIOReturnBusy ? Result::busy :
               status == kIOReturnSuccess ? request.result : Result::backend;
      if (reason != Result::ok && reason != Result::busy)
        note("D5: %ux%u@%u refused (try %u of %u): %s", timing.horizontal.active, timing.vertical.active,
             (timing.refresh16_16 + 32768) >> 16, fConnectTries, kConnectTries, scanoutResultName(reason));
      if (reason == Result::ok) {
        fStreamOnline = true;
        fLastFrameMs = nowMs();
        fFrameReportDue = fLastFrameMs + 1000;
        fFrame = 0;
        setProperty("piano-dp-stream-generation", fSession.generation(), 64);
        note("D%u: generation %llu, INTF_0 latched %ux%u at %u kHz", fStream == Stream::pattern ? 4 : 5,
             fSession.generation(), timing.horizontal.active, timing.vertical.active, timing.pixelHz / 1000);
        return;
      }
      fSession.revoke();
      if (reason == Result::held) break;
      fSession.drained();
      // A failure after the acquire (the provider or the stream) may still leave a narrower mode: the next one is tried, a bounded
      // number of times per trained link. A busy or a stale answer ends the pass.
      if (reason == Result::busy || reason == Result::stale || (reason == Result::backend && fConnectTries >= kConnectTries)) break;
    }
  }
  if (reason == Result::busy && fConnectRetries) {
    --fConnectRetries;
    fNextConnect = nowMs() + 100;
  } else {
    note("DP stream refused: %s (%u mode(s) admitted, %u connect attempt(s))", scanoutResultName(reason), unsigned(fModes.count),
         fConnectTries);
  }
}

bool PianoDp::drainStream()
{
  using namespace pianodpd;
  fNextConnect = 0;
  fStreamOnline = false;
  fSession.revoke();
  if (!fSession.generation()) return true;
  Request request{.action = pianodpd::Action::disconnect, .generation = fSession.generation()};
  if (scanout(request) != kIOReturnSuccess || request.result != Result::ok)
    return false;
  setProperty("piano-dp-stream-generation", 0ULL, 64);
  removeProperty("piano-dp-stream-frame");
  note("DP stream: generation %llu retired before link release", fSession.generation());
  fSession.drained();
  return true;
}

bool PianoDp::serviceStream()
{
  using namespace pianodpd;
  if (fNextConnect && nowMs() >= fNextConnect) connectStream();
  if (!fSession.generation()) return true;
  if (fStreamOnline) {
    Request request;
    const IOReturn status = scanout(request);
    if (status == kIOReturnBusy) return true;
    if (status == kIOReturnSuccess && request.head.generation == fSession.generation()) {
      if (request.head.frame != fFrame) {
        fFrame = request.head.frame;
        fLastFrameMs = nowMs();
        if (fLastFrameMs >= fFrameReportDue) {
          setProperty("piano-dp-stream-frame", fFrame, 32);
          fFrameReportDue = fLastFrameMs + 1000;
        }
      }
      if (nowMs() - fLastFrameMs < 250) return true;
    }
  }
  IOSimpleLockLock(fLock);
  fConnector.invalidateIfCurrent(fTicket.generation);
  IOSimpleLockUnlock(fLock);
  return fAux->close();
}

bool PianoDp::trainLink(const PortEvent &e, DpAuxEngine &aux, const DpTrainingTicket &ticket)
{
  const auto status = aux.trainingEvent(gArgs.train, e, ticket, fDiscovery);
  const auto &result = fDiscovery;
  char caps[48] = "";
  if (result.capsRetries)
    snprintf(caps, sizeof caps, "; receiver caps after %u retr%s", unsigned(result.capsRetries), result.capsRetries == 1 ? "y" : "ies");
  if (status == DpDiscoveryStatus::Trained) {
    fModes = buildDpExternalModes(result.edid, result.training.link, DpPixelFormat::Rgb8);
    note("D3: CR/EQ and alignment, %u lanes at %u kHz after %u attempts; DPCD %#x, EDID %u blocks, %u RGB8 timings, audio %s%s",
         result.training.link.lanes, result.training.link.rateKhz, result.training.attempts, result.caps.revision,
         1u + result.edid.extensionCount, unsigned(fModes.count), result.edid.hasAudio() ? "yes" : "no", caps);
    if (fStream != pianodpd::Stream::off && fModes.count && fAppliedLevel >= 3) {
      fTicket = ticket;
      fLink = result.training.link;
      fSink = displaySink(result.edid);
      fConnectRetries = 50;
      fConnectTries = 0;
      connectStream();
    }
  } else if (status == DpDiscoveryStatus::Probed) {
    note("D3: probed at machdep.piano_usbc.dp=1: DPCD %#x, EDID %u blocks (no link training); route restored%s%s", result.caps.revision,
         1u + result.edid.extensionCount, result.restorePending ? " pending" : "", caps);
  } else if (status == DpDiscoveryStatus::Disconnected) {
    note("D3: mainlink and AUX stopped, shared route restored");
  } else if (status != DpDiscoveryStatus::Ignored) {
    note("D3: discovery %u (EDID read %u, parse %u, training %u, AUX %u, caps retries %u)%s", unsigned(status),
         unsigned(result.edidRead), unsigned(result.edidParse), unsigned(result.training.status),
         unsigned(result.training.auxStatus), unsigned(result.capsRetries), result.restorePending ? ", shared route restore pending" : "");
  }
  return aux.restorePending();
}

void PianoDp::handle(const PianoPortEvent &raw)
{
  fEvents++;
  if (fEvents <= gArgs.raw) logRaw(raw);
  const PortEvent e = decodePortEvent(raw.data, raw.length);
  if (!e.valid) {
    if (++fInvalid <= 16) note("event #%u: not decoded: %s", raw.sequence, e.why);
    return;
  }
  note("port %u: SVID %#06x %s, mux %u (%s), orientation %s, %s%c, HPD %s, IRQ_HPD %u (vid %#06x, payload svid %#06x, ext %02x)", e.port,
       e.svid, svidName(e.svid), e.mux, muxName(e.mux), orientationName(e.orientation), e.dp ? "pin " : "no pin", e.dp ? pinInfo(e.pin).letter : ' ',
       e.hpd ? "high" : "low", e.irq ? 1u : 0u, e.vid, e.svidPayload, e.ext);
  PortState &s = fPorts[e.port];
  const PortStep r = portStep(s, e);
  const uint32_t ch = r.changes;
  const PinInfo pin = pinInfo(s.pin);
  if (ch & kChAttach) note("port %u: attach (%s, %s)", e.port, muxName(e.mux), orientationName(e.orientation));
  if (ch & kChOrientation)
    note("port %u: orientation %s -> %s", e.port, orientationName(r.before.orientation), orientationName(r.after.orientation));
  if (ch & kChMux) note("port %u: mux %s -> %s", e.port, muxName(r.before.mux), muxName(r.after.mux));
  if (ch & kChDpEnter) note("port %u: DisplayPort alt mode entered: pin %c (%u lanes%s)", e.port, pin.letter, pin.lanes,
                            pin.usb3 ? " + USB 3" : ", USB 2 only");
  if (ch & kChPin) note("port %u: pin assignment %c -> %c (%u lanes%s)", e.port, pinInfo(r.before.pin).letter, pin.letter, pin.lanes,
                        pin.usb3 ? " + USB 3" : ", USB 2 only");
  if (ch & kChUnsupportedPin)
    note("port %u: pin %c is not driven (A and B are legacy: the DIO4485's driver refuses them; none: no pin assignment)", e.port, pin.letter);
  if (ch & kChPinMuxMismatch)
    note("port %u: pin %c (%u lanes) does not match mux %s", e.port, pin.letter, pin.lanes, muxName(e.mux));
  if (ch & (kChDpEnter | kChPin | kChOrientation)) {
    const PlugPlan p = plugPlan(s);
    if (p.drive) {
      char modes[96] = {};
      unsigned at = 0;
      for (unsigned i = 0; i < kStdModeCount && at + 16 < sizeof modes; ++i)
        if ((p.modes >> i) & 1u) at += unsigned(snprintf(modes + at, sizeof modes - at, "%s%s", at ? ", " : "", kStdModes[i].name));
      note("port %u: plan (nothing written at level 1): DIO4485 enable %#04x select %#04x, QMP %s, DP %u lanes; at HBR2 8 bpc: %s",
           e.port, p.dioEnable, p.dioSelect, pianousbhost::qmpModeName(p.qmpMode), p.lanes, modes[0] ? modes : "no standard mode");
    }
  }
  if (ch & kChHpdUp) {
    if (fTrainingAvailable && e.port == 0) note("port %u: HPD high: a sink is there (plug %u)", e.port, s.plugs);
    else note("port %u: HPD high: a sink is there (plug %u); discovery disarmed", e.port, s.plugs);
    if (!fResurveyed && gArgs.survey) {
      fResurveyed = true;
      runSurvey(false);
    }
  }
  if (ch & kChIrqHpd) note("port %u: IRQ_HPD: the sink asks for attention", e.port);
  if (ch & kChIrqLow) note("port %u: IRQ_HPD with HPD low (not a DP event: ignored)", e.port);
  if (ch & kChHpdDown) note("port %u: HPD low: unplug %u", e.port, s.unplugs);
  if (ch & kChDpExit) note("port %u: DisplayPort alt mode left (%s)", e.port, s.attached ? muxName(s.mux) : "detached");
  if (ch & kChDetach) note("port %u: detach", e.port);
  if (ch & kChRepeat) note("port %u: no change (a repeat)", e.port);
  publishPort(e.port);
}

// The effective live dp level: 0 off (switch, dead-man, structure or the sleep gate), 1 AUX+DPCD+EDID, 2 + training, 3 + stream.
unsigned PianoDp::liveLevel()
{
  fLevelWhy = "";
  if (!fTrainingAvailable) {
    fLevelWhy = "boot structure missing (piano-dp=2 piano-dp-train=1 piano-dp-live=1)";
    return 0;
  }
  if (fSleep.blockLive()) {   // X6: the power thread's kOff; closes a route with the ladder below, admits none until kOn
    fLevelWhy = "asleep (system suspend)";
    return 0;
  }
  PianoUsbcPolicy policy{};
  piano_usbc_policy(&policy);
  const int32_t boot = fStream != pianodpd::Stream::off ? 3 : 2;
  int32_t level = pianousbc::policyGet(policy, PIANO_USBC_SW_DP, boot);
  if (level >= 3 && fStream == pianodpd::Stream::off) level = 2;   // the stream needs its boot structure (piano-dp-stream)
  fKeepUsb2 = pianousbc::policyGet(policy, PIANO_USBC_SW_DIO_USB, 1) != 0;
  fLanes = pianousbc::policyGet(policy, PIANO_USBC_SW_LANES, 0);
  if (level <= 0) {
    fLevelWhy = policy.expired ? "dead-man timer" : "machdep.piano_usbc.dp=0";
    return 0;
  }
  if (dpSleepBlocked(fPowerJoined)) {
    fLevelWhy = fPowerJoined ? "system sleep enabled without suspend cancel (piano-sleep=1, piano-sleep-cancel=0, no pmset disablesleep 1)"
                             : "system sleep enabled without the power-tree join (piano-sleep=1, no pmset disablesleep 1)";
    return 0;
  }
  return unsigned(level);
}

void PianoDp::reportPlan(const DpAuxEngine &aux, unsigned level)
{
  PianoUsbcPlan plan{};
  piano_usbc_plan(&plan);
  const uint32_t state = !fTrainingAvailable ? PIANO_USBC_HOLDER_STRUCTURAL : aux.restorePending() ? PIANO_USBC_HOLDER_HELD :
                         aux.active() ? PIANO_USBC_HOLDER_RUNNING : !level ? (fHaveLast ? PIANO_USBC_HOLDER_REFUSED : PIANO_USBC_HOLDER_OFF) :
                         fRefused ? PIANO_USBC_HOLDER_REFUSED : PIANO_USBC_HOLDER_WAITING;
  const uint32_t word = state << 8 | level;
  if (word == fReported && plan.epoch == fReportedEpoch) return;
  fReported = word;
  fReportedEpoch = plan.epoch;
  piano_usbc_plan_report(PIANO_USBC_FN_DP, plan.epoch, state, level);
  setProperty("piano-usbc-dp-state", uint64_t(word), 32);
}

void PianoDp::run()
{
  if (gArgs.delay) {
    note("waiting %u s first (piano-dp-delay)", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  if (gArgs.survey) {
    stage(1, gArgs.hwGatedAhb ? "D1 survey (read only; every block behind its clock gate; an enabled and hardware-gated GCC display AHB "
                                "counts as on, PianoDpu's piano-dpu-ahb-vote=1 rule)"
                             : "D1 survey (read only; every block behind its clock gate; strict: CLK_OFF must read clear)");
    runSurvey(true);
  } else {
    stage(1, "no survey (piano-dp-survey=0)");
  }
  DpComboPhy *combo = nullptr;
  if (dpTrainingEnabled(gArgs.level, gArgs.train)) {
    const bool fake = bootArg("piano-dp-fake", 0) || bootArg("piano-dp-fake-boot", 0);
    if (dpLiveProfile(gArgs.level, gArgs.train, bootArg("piano-dp-live", 1), fake))
      combo = &dpBoardCombo();
    fTrainingAvailable = combo != nullptr;
    fCombo = combo;
    note("D3: SM8750 combo-PHY provider %s", combo ? "armed, awaiting coherent PAN and UCSI status" : "disarmed by the boot profile");
    if (fTrainingAvailable) {
      // X6: the power-tree join (docs/power.md §4): IOPM takes PianoDp down (setPowerState kOff) before a suspend and up after
      // it, instead of the audit's "unknown" (sleep-wake-audit.md X6). Survey-only boots own no powered state and stay out.
      fPowerJoined = pianopower::join(this) == kIOReturnSuccess;
      const bool sleepBoot = bootArg("piano-sleep", 0) == 1, cancelBoot = bootArg("piano-sleep-cancel", 0) == 1;
      note("D3: power tree %s", fPowerJoined ?
             (!sleepBoot ? "joined (system sleep off this boot: piano-sleep=0)" :
              cancelBoot ? "joined with suspend cancel: a suspend closes a live route on this worker first, an unclosed route cancels it" :
                           "joined without suspend cancel (piano-sleep-cancel=0): a piano-sleep=1 boot still refuses the live path") :
             "join failed: no PM path (the C0 sleep gate still rules the live admission)");
    }
  }
  DpAuxEngine aux(gArgs.level, combo);
  if (fStreamLock) {
    fAux = &aux;
    aux.beforeClose([](void *p) { return static_cast<PianoDp *>(p)->drainStream(); }, this);
  }
  static const PianoPortClient client = {&PianoDp::portEvent};
  const int slot = piano_port_events(&client, this);
  if (slot < 0) {
    stage(-2, slot == -1 ? "port events: all of PianoPower's client slots are taken" : "port events: refused");
    return;
  }
  note("port events: registered with PianoPower (slot %d); it has received %u port notifications so far (they come only with "
       "piano-power=2, once its charger link is up and the port owner answered the enable)", slot, piano_port_seen());
  stage(2, "D2 port events: waiting for the DSP's notifications (event-driven)");
  uint64_t statusDue = nowMs() + 180000;
  constexpr unsigned kRestoreRetries = 3, kRestoreRetryMs = 100;
  unsigned restoreRetries = 0;
  uint64_t restoreDue = 0;
  for (;;) {
    bool needSample = false;
    for (unsigned drained = 0; drained < kRing; ++drained) {
      PianoPortEvent e;
      PortEvent training;
      bool have = false, haveTraining;
      uint32_t dropped = 0;
      DpTrainingTicket ticket;
      int gpio = -1;
      if (fTrainingAvailable && (!aux.restorePending() || restoreDue)) {
        IOSimpleLockLock(fLock);
        needSample = fConnector.needsSample();
        IOSimpleLockUnlock(fLock);
        if (needSample) gpio = dpBoardOrientation();
      }
      IOSimpleLockLock(fLock);
      if (fCount) {
        e = fRing[fHead];
        fHead = (fHead + 1) % kRing;
        fCount--;
        have = true;
      }
      if (needSample) {
        PianoUsbcDpObservation sample{};
        piano_usbc_dp_observation(&sample);
        fConnector.poll(sample, nowMs(), gpio);
      }
      needSample = (!aux.restorePending() || restoreDue) && fConnector.needsSample();
      haveTraining = !aux.restorePending() && fConnector.take(training, ticket, liveWitness);
      dropped = fDropped;
      IOSimpleLockUnlock(fLock);
      if (dropped != fDroppedLogged) {
        note("%u diagnostic port notifications dropped (the ring of %u was full)", dropped - fDroppedLogged, kRing);
        fDroppedLogged = dropped;
      }
      if (!have && !haveTraining) break;
      if (haveTraining) {
        // C0: the live admission (machdep.piano_usbc.dp/lanes/dio_usb, the sleep gate). A refused route is closed, never trained;
        // the event is kept so a later switch change re-admits it without a new PAN.
        const bool route = activeDpRoute(training) != 0;
        fHaveLast = route;
        if (route) {
          fLastRoute = training;
          fLastTicket = ticket;
        }
        const unsigned level = liveLevel();
        fAppliedLevel = level;
        fAppliedKey = level | uint32_t(fLanes) << 4 | uint32_t(fKeepUsb2) << 8;
        const bool refuse = route && (!level || !pianousbc::lanesAllowed(fLanes, training.pin));
        if (fCombo) fCombo->keepUsb2(fKeepUsb2);
        aux.setStage(level);
        if (fStreamLock) IOLockLock(fStreamLock);
        if (refuse) {
          if (!fRefused) note("D3: pin %c refused by the live policy: %s", pinInfo(training.pin).letter,
                              level ? "machdep.piano_usbc.lanes excludes it" : fLevelWhy);
          fRefused = true;
          restoreRetries = !aux.active() || aux.close() ? 0 : kRestoreRetries;
          aux.forget();
        } else {
          fRefused = false;
          restoreRetries = trainLink(training, aux, ticket) ? kRestoreRetries : 0;
        }
        if (fStreamLock) IOLockUnlock(fStreamLock);
        restoreDue = restoreRetries ? nowMs() + kRestoreRetryMs : 0;
      }
      if (have) handle(e);
    }
    // A live switch change (or the sleep gate) on an admitted route: a lower level closes the route first; a level above 0 re-admits
    // the last route of the same ticket (no new PAN needed).
    if (fTrainingAvailable && !aux.restorePending()) {
      const unsigned level = liveLevel();
      const uint32_t key = level | uint32_t(fLanes) << 4 | uint32_t(fKeepUsb2) << 8;
      if (key != fAppliedKey) {
        const unsigned before = fAppliedLevel;
        const bool routeChange = (key ^ fAppliedKey) & ~0xfu;   // lanes or the DIO route: a new route is needed
        fAppliedLevel = level;
        fAppliedKey = key;
        note("D3: live dp level %u -> %u, lanes %d, DIO4485 USB pair in C/E %s%s%s", before, level, int(fLanes), fKeepUsb2 ? "on" : "off",
             level ? "" : ": ", level ? "" : fLevelWhy);
        if (fCombo) fCombo->keepUsb2(fKeepUsb2);
        aux.setStage(level);
        if (fStreamLock) IOLockLock(fStreamLock);
        if (aux.active() && (level < before || routeChange)) {
          restoreRetries = aux.close() ? 0 : kRestoreRetries;
          restoreDue = restoreRetries ? nowMs() + kRestoreRetryMs : 0;
        }
        aux.forget();
        if (level && !aux.active() && !aux.restorePending() && fHaveLast && pianousbc::lanesAllowed(fLanes, fLastRoute.pin) &&
            fLastTicket.current()) {
          fRefused = false;
          restoreRetries = trainLink(fLastRoute, aux, fLastTicket) ? kRestoreRetries : 0;
          restoreDue = restoreRetries ? nowMs() + kRestoreRetryMs : 0;
        }
        if (fStreamLock) IOLockUnlock(fStreamLock);
      }
    }
    reportPlan(aux, fAppliedLevel);
    if (fStreamLock) IOLockLock(fStreamLock);
    uint32_t lostGeneration;
    if (aux.routeLost(lostGeneration)) {
      IOSimpleLockLock(fLock);
      fConnector.invalidateIfCurrent(lostGeneration);
      IOSimpleLockUnlock(fLock);
      restoreRetries = aux.close() ? 0 : kRestoreRetries;
      restoreDue = restoreRetries ? nowMs() + kRestoreRetryMs : 0;
    }
    if (fStreamLock && !aux.restorePending() && !serviceStream()) {
      restoreRetries = kRestoreRetries;
      restoreDue = nowMs() + kRestoreRetryMs;
    }
    if (restoreDue && nowMs() >= restoreDue) {
      const bool restored = aux.close();
      --restoreRetries;
      if (restored) note("D3: shared route restored on retry");
      else if (!restoreRetries) note("D3: shared route restore retry limit reached, lease retained");
      restoreDue = !restored && restoreRetries ? nowMs() + kRestoreRetryMs : 0;
    }
    // X6: the power thread waits for this confirmation (DpSleepGate.h): the route and the stream are down, no restore pending.
    if (fSleep.blockLive()) fSleep.confirm(aux.active() || fStreamOnline || fNextConnect, aux.restorePending());
    const bool streamPolling = fStreamOnline || fNextConnect;
    if (fStreamLock) IOLockUnlock(fStreamLock);
    // One status line 3 minutes in when nothing came.
    if (statusDue && nowMs() >= statusDue) {
      statusDue = 0;
      if (!fEvents) {
        PianoAdspHealth h = {};
        piano_adsp_health(&h);
        note("no port notification 3 minutes after the start (PianoPower stage %d, DSP %s, charger_pd %#x, %u seen): plug a DP "
             "monitor or dock (D2), with piano-power=2", h.stage, h.dsp_up ? "up" : "not up", h.charger_pd, piano_port_seen());
      }
    }
    uint64_t wakeDue = restoreDue && (!statusDue || restoreDue < statusDue) ? restoreDue : statusDue;
    if (needSample || streamPolling) {
      const uint64_t sampleDue = nowMs() + 50;
      if (!wakeDue || sampleDue < wakeDue) wakeDue = sampleDue;
    }
    if (fTrainingAvailable) {   // the live switches and the sleep gate are polled once a second
      const uint64_t policyDue = nowMs() + 1000;
      if (!wakeDue || policyDue < wakeDue) wakeDue = policyDue;
    }
    if (wakeDue) {
      const uint64_t now = nowMs();
      assert_wait_timeout((event_t)this, THREAD_UNINT, uint32_t(wakeDue > now ? wakeDue - now : 1), kMillisecondScale);
    } else {
      assert_wait((event_t)this, THREAD_UNINT);
    }
    IOSimpleLockLock(fLock);
    const bool pending = fCount != 0 || (!aux.restorePending() && fConnector.pending());
    IOSimpleLockUnlock(fLock);
    if (pending) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
  }
}
