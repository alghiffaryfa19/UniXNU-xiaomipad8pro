// SPDX-License-Identifier: GPL-2.0-or-later
// PianoUsbHost: USB host mode and the Type-C port of piano (SM8750: the DWC3 at usb@a600000 as an xHCI, the QMP USB3/DP combo PHY,
// the DIO4485 SBU/orientation switch, the PMIH010x Type-C block, the DSP's UCSI and port notifications) for macOS 27, native at EL1.
// Design, the macOS-side verdict, the ladder and the test plan: docs/drivers/usb-host.md. Facts and their sources: UsbHostHw.h.
// This is level 1 only, separate from PianoDwc3 (the device-mode debug console, which keeps the controller):
//   piano-usbhost=1  a read-only survey, logged as "PianoUsbHost: ..." lines: the Type-C state (PMIC Type-C block and the eUSB2
//                    repeater over the SPMI observer channel, the orientation line gpio61, the DIO4485's bus pins), the USB power
//                    domains and clocks, the DWC3 role (GCTL.PRTCAPDIR), PHY and glue words, the xHCI capability words (only with
//                    the core powered and clocked), the xHCI operational/port words and extended capabilities (only in host/OTG
//                    mode), the QMP PHY's Type-C mux and PCS words (only with its power domain and clocks on), and the role the
//                    policy of docs/drivers/usb-host.md section 6 would choose
//   piano-usbhost=2  the same, then a watch: the Type-C state, gpio61, the core's role and the PHY's mux re-read every
//                    piano-usbhost-period ms for piano-usbhost-watch s; a line for every change (plug, unplug, orientation)
// Levels 1 and 2 write nothing: every MMIO access is a load (UsbHostSurvey.h has no store); the only store is the SPMI observer
// channel's read command (package/PianoPower/SpmiObserver.h), as PianoPower's level 1. Not read: the DIO4485 (an I2C transaction
// needs the pins and the QUP engine set up), the DSP (UCSI and port notifications need PianoPower's level 2), the M31 PHY
// (PianoDwc3's probe reads it). Without piano-usbhost the driver declines in probe() and maps nothing.
//   piano-usbhost=5  (H5) the survey, then host mode with our own minimal xHCI probe (XhciHost.h, host-tested): the SMMU stream
//                    0x40 through a bypass bank (PianoDwc3's SmmuStream.h; in start(), on the matching thread), the DWC3 switched
//                    to host (the device controller stopped, the VBUS/session override cleared and the UTMI clock selected as the
//                    PIPE clock only with the glue clocks re-read on, DCTL.CSFTRST, PRTCAPDIR host), halt + HCRST, a command ring and
//                    an event ring in a non-cacheable DMA region, a No-Op command (completion code 1, its TRB's address), the root
//                    ports' power and connection, optionally a USB 2 port reset; a port watch; then halt + HCRST, and with
//                    piano-usbhost-back=S back to device mode after S s. Polled: no interrupt is enabled.
//   piano-usbhost=6  (H6 preparation, path A1) the same switch (and by default the No-Op probe first), then Apple's own AppleUSBXHCI
//                    on our PianoUsbHostNub (QcomDwc3's nub: usb-host0, the core's first 32 KiB, bus-number 0, interrupt source 0
//                    over SPI 133 or polled) through the codeless personality of tooling/k27/kext/PianoUsbHostStack.json, with the
//                    stream 0x40 identity-mapped write-back (SmmuIdentity.h) for coherency; the host stack's resource gate
//                    PianoUsbHostStack published first (the stack is linked only with PIANO_USBHOST_STACK=1, and its
//                    IOResources personalities wait for that gate). With piano-usbhost-a2=1 the client is **our own**
//                    PianoXhciHost instead (path A2: package/PianoXhciHost, three overrides of the collection's AppleUSBXHCI -
//                    always-on power, and the 64-bit register read/write pair a DWC3 needs; linked with PIANO_USBHOST_A2=1,
//                    whose collection has no A1 personality, so only one client can ever match the nub).
// Levels 5 and 6 refuse while PianoDwc3 owns the controller (piano-usb >= 2), except level 5 with piano-usbhost-back=S and a
// piano-usb-delay that starts PianoDwc3's takeover at least 30 s after the host session ends (a hand-off by time, no PianoDwc3 code).
// Other arguments: piano-usbhost-delay=S (wait first, default 0), piano-usbhost-xhci=0|1|2 (default 1; 2 walks the xHCI registers
// in device mode too), piano-usbhost-qmp=0 (skip the PHY), piano-usbhost-qmp-init=1 (strictly opt-in, default 0: a host session
// brings the QMP USB3 PHY up natively - the SuperSpeed lanes, the real PIPE clock and the Type-C port-select in both plug
// orientations; a failed PHYSTATUS poll unwinds to the plain UTMI loan, QmpPhy.h; the session holds the lease word's USB3 route
// and releases it on the way back), piano-usbhost-spmi=0|1 (default 1, 0 when piano-power is set: PianoPower
// reads the same Type-C block on its own schedule and one observer channel serves one reader at a time), piano-usbhost-watch=S
// (default 300; at levels 5/6 the host session's port watch), piano-usbhost-period=MS (default 1000, at least 100); levels 5/6:
// piano-usbhost-back=S (0: stay in host mode), -csr=0|1|2 (GCTL soft reset: never, always, Linux's rule; default 2), -utmi=0|1
// (default 1), -reset=0|1 (a connected USB 2 port reset, default 0), -smmu=0|1|2 (none, bypass, identity; default 1 at level 5,
// 2 at level 6), -slots=N (default 8); level 6: -attach=0|1|2 (nub only, the personality, a direct allocation; default 1),
// -irq=0|1 (polled, SPI 133; default 1; -attach=3 tries the personality and then the allocation, one boot for both),
// -probe=0|1 (our No-Op probe before Apple's driver, default 1), -a2=0|1 (default 0:
// Apple's class itself; 1: our PianoXhciHost subclass, which needs a PIANO_USBHOST_A2=1 collection).
// The real path (levels 3/4 with piano-usbhost-handoff=6, no piano-usbhost-test-loan; U1, the first real-device session): a fresh UCSI snapshot that says a
// UFP partner (a device, a hub, a dock's data side) lends the controller to Apple's xHCI for at most piano-usbhost-back s; the unplug,
// a role change, a stale snapshot or the deadline gives it back to PianoDwc3. By default only while we source VBUS (an OTG adapter, a
// bus-powered device); piano-usbhost-sinkhost=1 also while the partner powers the bus (a PD pass-through hub after its data-role
// swap). Nothing here sources VBUS: the DSP's firmware does that by itself on a sink's Rd (usb-host.md section 6.4).
#include "../include/PianoHaltTrace.h"
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOMessage.h>
#include <PianoPowerContract.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/libkern.h>
#include <libkern/OSKextLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include "ControllerLoan.h"
#include "Eusb2Repeater.h"
#include "UsbDomain.h"
#include "UsbHostLog.h"
#include "UsbHostSurvey.h"
#include "XhciHost.h"
#include "QmpPhy.h"           // the opt-in QMP USB3 bring-up (piano-usbhost-qmp-init=1)
#include "SmmuIdentity.h"
#include "NubIrqGate.h"
#include "AppleDmaReadback.h"
#include "SmmuStream.h"
#include "ChargerPmic.h"
#include "../common/PianoIrq.h"
#include "UcsiClient.h"       // levels 3/4: the UCSI client (H4)
#include "PortRole.h"         // the witnesses and the role switch
#include "UsbHandoff.h"       // PianoDwc3's side of the hand-off (package/PianoDwc3)
#include <PianoUsbcContract.h>   // PianoPower's USB-C relay (UCSI)
#include <PianoUsbcArbiter.h>    // PianoPower's connector plan and the live switches machdep.piano_usbc.* (stage C0)
#include <PianoUsbComboLease.h>  // the board port's lease word: USB2HOST locks PIPE=UTMI beside DP
#include <PianoAdspContract.h>   // PianoPower's USB-C port events (the port notifications, read only)

SYSCTL_DECL(_kern);

using namespace pianousbhost;
using pianopower::Window;

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last stage reached, negative when it failed there.
volatile int32_t piano_usbhost_stage = 0;
}

namespace {

struct Args {
  uint32_t level, delay, xhci, qmp, spmi, watch, period;
  uint32_t back, csr, utmi, reset, smmu, slots, attach, irq, probe, a2;   // levels 5 and 6 (a2: our own subclass, path A2)
  uint32_t handoff, debounce, uor;                                    // levels 3 and 4
  uint32_t sinkHost;                                                  // the real path: host also while we sink (a PD hub)
  bool teardownV2, strictGate, repeater, testLoan, sourcePermit, nopan;
  bool qmpInit;                                                       // the opt-in QMP USB3 (SuperSpeed) bring-up
};
Args gArgs;

// The live switches (machdep.piano_usbc.*, PianoPower's policy store), read at the top of every port-manager pass. Unset = the boot
// arguments above (today's behaviour). The port manager is the only reader and the only thread that starts or ends a loan.
struct LiveSwitches {
  unsigned host = 0;        // 0 off, 1 bounded loan, 2 attach-scoped
  uint32_t back = 0;        // the bounded loan's budget, s
  bool strict = false, sinkHost = false, repeater = false, source = false, nopan = false, expired = false;
  uint32_t serial = 0;
};
LiveSwitches gSw;
bool gStrict;               // gSw.strict, for the loan entry/exit helpers
uint64_t gHostDeadline;
bool gSleepRequested, gSleepUnsafe, gSleepWork;
uintptr_t gSleepRef;
IONotifier *gSleepInterest;
bool hostSleeping() { return __atomic_load_n(&gSleepRequested, __ATOMIC_ACQUIRE); }

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-usbhost", pianoboot::kDefaultUsbHostLevel);
  gArgs.delay = bootArg("piano-usbhost-delay", 0);
  if (gArgs.delay > 600) gArgs.delay = 600;
  gArgs.xhci = bootArg("piano-usbhost-xhci", 1);
  if (gArgs.xhci > 2) gArgs.xhci = 2;
  gArgs.qmp = bootArg("piano-usbhost-qmp", 1);
  // piano-usbhost-qmp-init=1: bring the QMP USB3 PHY up natively for a host session (5 Gbit/s SuperSpeed): GDSC/clocks/BCRs, the
  // DP_COM sequence with the orientation port-select, the sm8750 word lists, the PCS start and its PHYSTATUS poll, then the real
  // PIPE (pipe mux 0x39070 -> the PHY, the UTMI selects off, EXTRA_INP 0x1e4 SS_DISABLE clear). Default 0: the UTMI-as-PIPE loan
  // byte-identical to before (QmpPhy.h). A PHY that fails its ready poll unwinds to the plain UTMI loan.
  gArgs.qmpInit = bootArg("piano-usbhost-qmp-init", 1) != 0;
  gArgs.spmi = bootArg("piano-usbhost-spmi", bootArg("piano-power", pianoboot::kDefaultPowerLevel) ? 0 : 1);
  gArgs.watch = bootArg("piano-usbhost-watch", 300);
  if (gArgs.watch > 3600) gArgs.watch = 3600;
  gArgs.period = bootArg("piano-usbhost-period", 1000);
  if (gArgs.period < 100) gArgs.period = 100;
  if (gArgs.period > 60000) gArgs.period = 60000;
  gArgs.csr = bootArg("piano-usbhost-csr", 2);
  if (gArgs.csr > 2) gArgs.csr = 2;
  gArgs.utmi = bootArg("piano-usbhost-utmi", 1) != 0;
  gArgs.reset = bootArg("piano-usbhost-reset", 0) != 0;
  gArgs.smmu = bootArg("piano-usbhost-smmu", gArgs.level == 6 ? 2 : 1);
  if (gArgs.smmu > 2) gArgs.smmu = 2;
  gArgs.slots = bootArg("piano-usbhost-slots", 8);
  if (gArgs.slots < 1) gArgs.slots = 1;
  if (gArgs.slots > 255) gArgs.slots = 255;
  gArgs.attach = bootArg("piano-usbhost-attach", 1);   // 0 nub only, 1 the personality, 2 an allocation by name, 3 one then the other
  if (gArgs.attach > 3) gArgs.attach = 1;
  gArgs.irq = bootArg("piano-usbhost-irq", 1) != 0;
  gArgs.probe = bootArg("piano-usbhost-probe", 1) != 0;
  // piano-usbhost-a2=1 (level 6): the controller class is our own PianoXhciHost (path A2: three overrides of the collection's
  // AppleUSBXHCI, docs/drivers/usb-host.md §5.4), linked only into a PIANO_USBHOST_A2=1 collection. 0: Apple's class itself (A1).
  gArgs.a2 = bootArg("piano-usbhost-a2", 1) != 0;
  gArgs.handoff = bootArg("piano-usbhost-handoff", 6);   // levels 3/4: 0 the decision only, 5 host with our probe, 6 with Apple's xHCI
  gArgs.back = bootArg("piano-usbhost-back", gArgs.handoff == 6 ? 3600 : 0);
  if (gArgs.back > 3600) gArgs.back = 3600;
  if (gArgs.handoff != 5 && gArgs.handoff != 6) gArgs.handoff = 0;
  gArgs.debounce = bootArg("piano-usbhost-debounce", 1000);
  if (gArgs.debounce > 10000) gArgs.debounce = 10000;
  gArgs.uor = bootArg("piano-usbhost-uor", 0);           // level 4: SET_UOR once per generation (1 DFP, 2 UFP); a test switch
  if (gArgs.uor > 2) gArgs.uor = 0;
  // the real path's host gate (PortRole.h hostGate): 0 (default) host only while we source VBUS; 1 also while the partner powers
  // the bus (a hub or dock with PD pass-through after its data-role swap: we sink, the partner is a UFP)
  gArgs.sinkHost = bootArg("piano-usbhost-sinkhost", 1) != 0;
  gArgs.teardownV2 = bootArg("piano-usbhost-teardown-v2", 1) == 1;
  gArgs.strictGate = bootArg("piano-usbhost-strict-gate", 1) == 1;
  // The strict gate's no-PAN branch (USBHOST-GATE.md §5): for a UTMI host a PAN contributes only SS-lane mux policy and a second
  // orientation opinion — neither is a hazard for a no-altmode connector whose PAN this firmware never sends; the default admits.
  gArgs.nopan = bootArg("piano-usbhost-nopan", 1) != 0;
  gArgs.repeater = bootArg("piano-usbhost-repeater", 1) == 1;
  gArgs.testLoan = bootArg("piano-usbhost-test-loan", 0) != 0;
  if (gArgs.handoff && (gArgs.level == 3 || gArgs.level == 4)) {
    gArgs.smmu = bootArg("piano-usbhost-smmu", gArgs.handoff == 6 ? 2 : 1);
    if (gArgs.smmu > 2) gArgs.smmu = 2;
    if (gArgs.handoff == 5 && !gArgs.back) gArgs.back = gArgs.watch ? gArgs.watch : 300;
  }
}
// The level that runs: 1 and 2 (read only), 3 (the port notifications), 4 (the UCSI client too), 5 (our xHCI probe), 6 (Apple's xHCI
// on our nub); anything else runs as 2.
uint32_t runLevel(uint32_t level) { return level >= 1 && level <= 6 ? level : 2; }

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  // IOLog's limit includes the prefix, continuation marker and newline.
  constexpr char continued[] = "> ";
  constexpr size_t limit = kUsbHostLogLimit - sizeof kUsbHostLogPrefix - (sizeof continued - 1);
  const char *marker = "";
  for (char *part = line; ; marker = continued) {
    size_t count = strlen(part);
    if (count > limit) {
      count = limit;
      while (count && part[count] != ' ') --count;
      if (!count) count = limit;
    }
    const char tail = part[count];
    part[count] = '\0';
    IOLog("%s%s%s\n", kUsbHostLogPrefix, marker, part);
    part[count] = tail;
    part += count + (tail == ' ');
    if (!*part) break;
  }
}

void stage(int32_t value, const char *what)
{
  piano_usbhost_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// Explicit ldr/str, as the other piano kexts (a store's value always in a register, never the zero register: Qualcomm's trapped
// MMIO). At levels 1 and 2 the only str is the SPMI observer command (ioWr below); levels 5 and 6 store through store().
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }
inline void dsb() { __asm__ volatile("dsb sy" ::: "memory"); }

// ------------------------------------------------------------------------------------------------ MMIO pages, mapped on demand
// The survey decides which addresses it loads (UsbHostSurvey.h, host-tested); a page is mapped the first time one of its words is
// loaded (PianoAudio's scheme).
struct Page {
  uint64_t pa;
  IOMemoryMap *map;
  uintptr_t va;
};
constexpr unsigned kMaxPages = 32;
Page gPages[kMaxPages];
unsigned gPageCount, gMapFailures;
uint64_t gLoads, gStores;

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
// Levels 5 and 6 only (XhciHost.h decides what and when), each store followed by a dsb.
void store(uint64_t pa, uint32_t v)
{
  const uintptr_t va = pageVa(pa);
  if (!va) {
    ++gMapFailures;
    return;
  }
  ++gStores;
  wr32(va + uintptr_t(pa & 0xfff), v);
  dsb();
}

void unmapAll()
{
  for (unsigned i = 0; i < gPageCount; ++i) gPages[i].map->release();
  gPageCount = 0;
}

// ------------------------------------------------------------------------------------------------------------ SPMI
struct Region {
  IOMemoryMap *map;
  uintptr_t va;
};
Region gCore, gCnfg, gObsv;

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
// The observer channel's command word: the read request itself (SpmiObserver.h). No PMIC register is written.
void ioWr(void *, Window w, uint32_t offset, uint32_t value)
{
  __asm__ volatile("str %w0, [%1]" ::"r"(value), "r"(windowBase(w) + offset) : "memory");
}
void ioDelay(void *, unsigned us) { IODelay(us); }
const pianopower::Io gIo = {nullptr, ioRd, ioWr, ioDelay};

struct Spmi {
  bool up = false;
  pianopower::Arbiter arbiter;
  pianopower::ChargerLayout charger;
  int repeaterApid = -1;
};
Spmi gSpmi;

bool spmiByte(int apid, uint8_t reg, uint8_t &value)
{
  return pianopower::spmiRead(gIo, apid, reg, &value, 1) == pianopower::ReadResult::ok;
}

bool spmiMapWindows()
{
  using namespace pianopower;
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    note("spmi: the arbiter windows do not map");
    return false;
  }
  return true;
}

bool spmiUp()
{
  using namespace pianopower;
  if (!spmiMapWindows()) return false;
  gSpmi.arbiter = spmiArbiter(gIo);
  if (!gSpmi.arbiter.v7) {
    note("spmi: arbiter version %#x, %u APIDs: not the v7 layout, not read", gSpmi.arbiter.version, gSpmi.arbiter.count);
    return false;
  }
  gSpmi.charger = discoverCharger(gIo, gSpmi.arbiter);
  if (!gSpmi.charger.found) {
    note("spmi: charger PMIC: %s", gSpmi.charger.why);
    return false;
  }
  gSpmi.repeaterApid = spmiFindApid(gIo, gSpmi.arbiter, uint16_t(pianohw::kRepeaterPpid)).apid;
  note("spmi: arbiter %#x, %u APIDs; PMIH010x model %#x, charger %#x (subtype %#x), Type-C block %#x (APID %d, owner EE %u); "
       "eUSB2 repeater APID %d",
       gSpmi.arbiter.version, gSpmi.arbiter.count, gSpmi.charger.model, gSpmi.charger.charger.address, gSpmi.charger.subtype,
       gSpmi.charger.typec.address, gSpmi.charger.typec.apid, gSpmi.charger.typec.owner, gSpmi.repeaterApid);
  return true;
}

// Only used by an opted-in live loan after PianoDwc3 releases the controller.
struct RepeaterSpmi {
  Region channel = {};
  int apid = -1;

  bool open()
  {
    using namespace pianopower;
    if (!spmiMapWindows()) return false;
    const auto arbiter = spmiArbiter(gIo);
    if (!arbiter.v7) return false;
    const auto found = spmiFindApid(gIo, arbiter, uint16_t(pianohw::kRepeaterPpid));
    if (found.apid < 0 || found.owner != 0) return false;
    apid = found.apid;
    return mapRegion(channel, pianohw::kSpmiChnl + uint64_t(pianohw::kSpmiChnlStride) * unsigned(apid), 0x20);
  }
  bool read(uint8_t reg, uint8_t &value) { return spmiByte(apid, reg, value); }
  bool write(uint8_t reg, uint8_t value)
  {
    return pianospmi::write([this](uint32_t off) { return rd32(channel.va + off); },
                            [this](uint32_t off, uint32_t v) { wr32(channel.va + off, v); },
                            [](unsigned us) { IODelay(us); }, reg, &value, 1) == pianospmi::Result::ok;
  }
  void close()
  {
    unmapRegion(channel);
    unmapRegion(gCore);
    unmapRegion(gCnfg);
    unmapRegion(gObsv);
    apid = -1;
  }
};

Typec readTypec()
{
  Typec t;
  if (!gSpmi.up) return t;
  const int a = gSpmi.charger.typec.apid;
  uint8_t six[6] = {};
  if (pianopower::spmiRead(gIo, a, kTcSnkStatus, six, 6) != pianopower::ReadResult::ok) return t;
  t.snk = six[0];
  t.src = six[2];
  t.smState = six[3];
  t.smStatus = six[4];
  t.misc = six[5];
  t.ok = spmiByte(a, kTcLegacy, t.legacy) && spmiByte(a, kTcUusb, t.uusb) && spmiByte(a, kTcRtStatus, t.rt) &&
         spmiByte(a, kTcModeCfg, t.mode) && spmiByte(a, kTcVconn, t.vconn) && spmiByte(a, kTcCcout, t.ccout);
  return t;
}

// ------------------------------------------------------------------------------------------------------------- the report
void reportPins(const Pins &p)
{
  const PinWords *words[3] = {&p.orientation, &p.sda, &p.scl};
  const char *names[3] = {"orientation (pmic-glink orientation-gpios)", "DIO4485 SDA (i2c@a8c000)", "DIO4485 SCL (i2c@a8c000)"};
  const unsigned gpios[3] = {kGpioOrientation, kGpioMuxSda, kGpioMuxScl};
  for (unsigned i = 0; i < 3; ++i) {
    const PinDecode d = decodePin(words[i]->cfg, words[i]->io);
    note("pin gpio%u %s: cfg %08x io %08x: function %u pull %s %u mA output %s, in %u", gpios[i], names[i], words[i]->cfg,
         words[i]->io, d.function, pullName(d.pull), d.driveMa, d.outputEnable ? "enabled" : "disabled", d.in);
  }
}

void reportClocks(const Clocks &c)
{
  note("GCC usb30 gdsc %08x master %08x sleep %08x mock_utmi %08x cfg_noc_axi %08x aggre_axi %08x: core %s", c.usb30Gdsc, c.master,
       c.sleep, c.mockUtmi, c.cfgNoc, c.aggre, c.coreOn ? "powered and clocked" : "NOT powered/clocked (its registers are not loaded)");
  note("GCC usb3 phy gdsc %08x aux %08x com_aux %08x pipe %08x (mux %08x: %s); TCSR clkref usb2 %08x usb3 %08x: QMP PHY %s", c.phyGdsc,
       c.aux, c.comAux, c.pipe, c.pipeMux, pipeMuxName(c.pipeMux), c.clkrefUsb2, c.clkrefUsb3,
       c.phyOn ? "powered and clocked" : "NOT powered/clocked (not loaded)");
}

void reportCore(const Core &k)
{
  if (!k.read) {
    note("DWC3: not read (the core is not powered/clocked)");
    return;
  }
  note("DWC3 %s GSNPSID %08x GVERSION %08x: GCTL %08x PRTCAPDIR %u = %s%s, GSTS %08x (current mode %s)", ipName(k.gsnpsid), k.gsnpsid,
       k.gversion, k.gctl, prtcap(k.gctl), prtcapName(prtcap(k.gctl)), (k.gctl & kGctlCoreSoftReset) ? ", core soft reset held" : "",
       k.gsts, (k.gsts & kGstsCurmodMask) == 1 ? "host" : (k.gsts & kGstsCurmodMask) == 0 ? "device" : "other");
  note("DWC3 GUSB2PHYCFG %08x (susphy %u enblslpm %u) GUSB3PIPECTL %08x (susphy %u ux_exit_px %u dis_rxdet_inp3 %u) GUCTL %08x "
       "GSBUSCFG0 %08x; device DCTL %08x DSTS %08x",
       k.gusb2phycfg, (k.gusb2phycfg & kGusb2PhySusphy) != 0, (k.gusb2phycfg & kGusb2PhyEnblslpm) != 0, k.gusb3pipectl,
       (k.gusb3pipectl & kGusb3PipeSusphy) != 0, (k.gusb3pipectl & kGusb3PipeUxExitPx) != 0,
       (k.gusb3pipectl & kGusb3PipeDisRxDetInP3) != 0, k.guctl, k.gsbuscfg0, k.dctl, k.dsts);
  note("QSCRATCH general %08x (UTMI clock as PIPE clock: %s) hs_phy %08x ss_phy %08x extra_inp %08x (SS_DISABLE %u): VBUS/session "
       "override %u of 3 bits (%s)",
       k.qsGeneral, utmiAsPipe(k) ? "yes" : "no", k.qsHsPhy, k.qsSsPhy, k.qsExtraInp, unsigned(ssDisabled(k.qsExtraInp)),
       vbusOverride(k), vbusOverride(k) == 3 ? "device role" : vbusOverride(k) == 0 ? "host role or untouched" : "mixed");
}

void reportXhci(const Xhci &x)
{
  if (!x.caps) {
    note("xHCI: not read (%s)", x.why);
    return;
  }
  note("xHCI caps %08x %08x %08x %08x %08x %08x %08x %08x: %s", x.cap[0], x.cap[1], x.cap[2], x.cap[3], x.cap[4], x.cap[5],
       x.cap[6], x.cap[7], x.sane ? "an xHCI" : "NOT an xHCI's (nothing followed)");
  if (!x.sane) return;
  note("xHCI version %x.%02x, caplength %#x, %u slots, %u interrupters, %u ports, AC64 %u CSZ %u PPC %u, xECP %#x, doorbells %#x, "
       "runtime %#x",
       x.hciVersion >> 8, x.hciVersion & 0xff, x.capLength, x.maxSlots, x.maxIntrs, x.maxPorts, x.ac64, x.csz, x.ppc, x.xecp * 4,
       x.dbOff, x.rtsOff);
  if (!x.walked) {
    note("xHCI: operational and port registers not read (%s)", x.why);
    return;
  }
  note("xHCI USBCMD %08x USBSTS %08x (%s%s%s) PAGESIZE %08x CONFIG %08x", x.usbCmd, x.usbSts, (x.usbSts & kUsbStsHalted) ? "halted" : "running",
       (x.usbSts & kUsbStsCnr) ? ", not ready" : "", (x.usbSts & kUsbStsHce) ? ", host controller error" : "", x.pageSize, x.config);
  char ids[160];
  size_t n = 0;
  ids[0] = 0;
  for (unsigned i = 0; i < x.xcapCount && n < sizeof ids; ++i)
    n += size_t(snprintf(ids + n, sizeof ids - n, "%s%u %s", i ? ", " : "", x.xcapIds[i], xcapName(x.xcapIds[i])));
  note("xHCI extended capabilities: %s%s%s", ids, *x.why ? "; " : "", x.why);
  for (unsigned i = 0; i < x.protocolCount; ++i) {
    const Protocol &p = x.protocols[i];
    char ids[160];
    size_t n = 0;
    ids[0] = 0;
    for (unsigned e = 0; e < p.speedIdCount && n < sizeof ids; ++e) {
      const SpeedId &s = p.speedIds[e];
      const uint32_t mbps = speedIdMbps(s);
      if (mbps) n += size_t(snprintf(ids + n, sizeof ids - n, "%sPSID %u = %u Mb/s", e ? ", " : "", s.psid, mbps));
      else n += size_t(snprintf(ids + n, sizeof ids - n, "%sPSID %u (PSIV %u)", e ? ", " : "", s.psid, s.psiv));
    }
    note("xHCI protocol USB %x.%02x (name %08x): ports %u..%u%s%s%s", p.major, p.minor, p.name, p.portOffset,
         p.portCount ? p.portOffset + p.portCount - 1 : p.portOffset, p.speedIdCount ? ", speed IDs: " : "", ids,
         !p.speedIdCount ? " (the five default IDs: 4 = SuperSpeed)" : "");
  }
  for (unsigned i = 0; i < x.portCount; ++i) {
    const uint32_t v = x.portsc[i];
    note("xHCI port %u PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s", i + 1, v,
         (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0, (v & kPortPr) != 0, (v & kPortOca) != 0, portLinkState(v),
         speedName(portSpeed(v)));
  }
}

void reportQmp(const Qmp &q, const Clocks &c)
{
  if (!q.read) {
    note("QMP combo PHY: not read (%s)", gArgs.qmp ? (c.phyOn ? "?" : "its power domain or clocks are off") : "piano-usbhost-qmp=0");
    return;
  }
  note("QMP DP_COM mode %08x (%s) sw_reset %08x power_down %08x swi %08x typec %08x (%s, %s) typec_pwrdn %08x reset_ovrd %08x",
       q.phyMode, qmpModeName(q.phyMode), q.swReset, q.powerDown, q.swi, q.typec,
       (q.typec & kTypecPortSelectMux) ? "software lane select" : "lane select from the PHY's own input",
       orientationName(qmpOrientation(q.typec)), q.typecPwrdn, q.resetOvrd);
  note("QMP USB3 PCS sw_reset %08x status1 %08x (%s) power_down %08x start %08x; DP PHY pd_ctl %08x mode %08x", q.pcsSwReset,
       q.pcsStatus1, (q.pcsStatus1 & kPcsPhyStatus) ? "PHY not ready" : "PHY ready", q.pcsPowerDown, q.pcsStart, q.dpPdCtl, q.dpMode);
}

void reportTypec(const Typec &t, const TypecView &v)
{
  if (!t.ok) {
    note("Type-C: not read (%s)", gArgs.spmi ? "the SPMI read failed" : "piano-usbhost-spmi=0");
    return;
  }
  note("Type-C snk %02x src %02x sm_state %02x sm_status %02x misc %02x legacy %02x u_usb %02x rt %02x mode %02x (%s) vconn %02x ccout %02x",
       t.snk, t.src, t.smState, t.smStatus, t.misc, t.legacy, t.uusb, t.rt, t.mode, portModeName(t.mode), t.vconn, t.ccout);
  if (!v.attached) {
    note("Type-C: nothing attached%s%s", v.vbus ? " (VBUS detected)" : "", v.water ? ", water detected" : "");
    return;
  }
  note("Type-C: attached on CC%u, %s: %s%s; VBUS %s%s%s", v.cc, v.sourceMode ? "we are the source" : "we are the sink",
       partnerName(v.partner), v.rpMa ? (v.rpMa == 3000 ? ", Rp 3.0 A" : v.rpMa == 1500 ? ", Rp 1.5 A" : ", Rp default USB") : "",
       v.vbus ? "detected" : "absent", (t.smStatus & kSmVsafe5v) ? " (vSafe5V)" : "", v.vbusError ? ", VBUS error" : "");
}

void reportRepeater()
{
  if (!gSpmi.up || gSpmi.repeaterApid < 0) {
    note("eUSB2 repeater: not read");
    return;
  }
  uint8_t st = 0, en = 0, fe = 0, fv = 0, tune[4] = {};
  const int a = gSpmi.repeaterApid;
  bool ok = spmiByte(a, kRepStatus, st) && spmiByte(a, kRepEnable, en) && spmiByte(a, kRepForceEn5, fe) && spmiByte(a, kRepForceVal5, fv);
  for (unsigned i = 0; i < 4 && ok; ++i) ok = spmiByte(a, kRepTune[i], tune[i]);
  if (!ok) {
    note("eUSB2 repeater: a read failed");
    return;
  }
  note("eUSB2 repeater status %02x enable %02x force_en_5 %02x force_val_5 %02x (%s), tune [51] %02x [54] %02x [56] %02x [57] %02x",
       st, en, fe, fv, ((fe & kRepForce19p2) && (fv & kRepForce19p2)) ? "host: 19.2 MHz forced" : "device setting", tune[0], tune[1],
       tune[2], tune[3]);
}

// One compact line: the summary property and the watch's comparison.
void summary(const TypecView &v, bool typecOk, const Pins &p, const Clocks &c, const Core &k, const Qmp &q, const RoleDecision &r,
             char *line, size_t size)
{
  const Orientation o = orientation(v, p, q);
  char tc[96];
  if (!typecOk) snprintf(tc, sizeof tc, "typec unread");
  else if (!v.attached) snprintf(tc, sizeof tc, "typec detached vbus %u", v.vbus);
  else
    snprintf(tc, sizeof tc, "typec cc%u %s %s vbus %u", v.cc, v.sourceMode ? "source" : "sink",
             v.partner == Partner::source ? "rp" : v.partner == Partner::usbDevice ? "rd" : v.partner == Partner::audio ? "audio" : "other",
             v.vbus);
  snprintf(line, size, "%s | gpio61 %u | core %s%s%s | phy %s%s | orientation %s%s | role %s", tc,
           decodePin(p.orientation.cfg, p.orientation.io).in, c.coreOn ? "on " : "off", c.coreOn && k.read ? prtcapName(prtcap(k.gctl)) : "",
           c.coreOn && k.read ? (vbusOverride(k) == 3 ? " override" : "") : "", c.phyOn ? "on " : "off",
           q.read ? qmpModeName(q.phyMode) : "", o.known ? orientationName(o.pmic ? o.pmic : o.gpio ? o.gpio : o.qmp) : "-",
           o.known && !o.agree ? " (witnesses DISAGREE)" : "", roleName(r.role));
}

// ---------------------------------------------------------------------------------------------- levels 5 and 6: the hardware
// The DMA region of our own xHCI probe: physically contiguous, 64 KiB aligned, below 4 GiB when possible (then every high half is
// 0 and the 64-bit write order cannot matter), else below 2^36. The core reaches it without cache coherence (a bypass bank): the
// CPU uses a second, write-combined (Normal non-cacheable) mapping only, after the cacheable alias is cleaned out of the caches
// (PianoDwc3's and PianoWifi's pattern). Kept for the life of the kernel once the controller has seen it.
struct Dma {
  IOBufferMemoryDescriptor *buffer;
  IOMemoryMap *map;
  uint8_t *va;
  uint64_t bus;
  uint32_t bytes;
  bool below4g;
};
Dma gDma;

void cleanToPoc(const void *start, size_t length)
{
  uint64_t ctr = 0;
  __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
  const uintptr_t line = uintptr_t(4) << ((ctr >> 16) & 15);
  for (uintptr_t a = uintptr_t(start) & ~(line - 1); a < uintptr_t(start) + length; a += line) __asm__ volatile("dc civac, %0" ::"r"(a) : "memory");
  dsb();
}

bool dmaAlloc(uint32_t bytes)
{
  if (gDma.va) return gDma.bytes >= bytes && (gArgs.smmu != 2 || identityRange(gDma.bus, gDma.bytes));
  const uint64_t masks[2] = {0x00000000ffff0000ull, 0x0000000fffff0000ull};
  for (unsigned i = 0; i < 2 && !gDma.va; ++i) {
    IOBufferMemoryDescriptor *b = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), bytes, masks[i]);
    if (!b) continue;
    if (b->prepare() != kIOReturnSuccess) {
      b->release();
      continue;
    }
    IOByteCount contiguous = 0;
    const uint64_t pa = b->getPhysicalSegment(0, &contiguous, kIOMemoryMapperNone);
    uint8_t *cached = static_cast<uint8_t *>(b->getBytesNoCopy());
    if (!pa || (pa & (kRegionAlign - 1)) || contiguous < bytes || !cached || (gArgs.smmu == 2 && !identityRange(pa, bytes))) {
      b->complete();
      b->release();
      continue;
    }
    bzero(cached, bytes);
    cleanToPoc(cached, bytes);
    IOMemoryMap *m = b->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
    if (!m) {
      b->complete();
      b->release();
      continue;
    }
    gDma = {b, m, reinterpret_cast<uint8_t *>(m->getVirtualAddress()), pa, bytes, i == 0};
  }
  return gDma.va != nullptr;
}

template <class Read> bool usbGlueClocked(Read read)
{
  using namespace pianohw;
  return gdscOn(read(kGccUsb30Gdsc)) && branchOn(read(kGccUsb30Master)) && branchOn(read(kGccUsb30Sleep)) &&
         branchOn(read(kGccCfgNocUsb3Axi)) && branchOn(read(kGccAggreUsb3Axi));
}

// XhciHost.h's Hal: MMIO through the on-demand pages (load/store), the DMA region through its write-combined mapping.
struct KernelHal {
  uint32_t rd(uint64_t pa) { return load(pa); }
  void wr(uint64_t pa, uint32_t v) { store(pa, v); }
  void delayUs(uint32_t us) { IODelay(us); }
  void sleepMs(uint32_t ms) { IOSleep(ms); }
  // The USB30 GDSC and the four branch clocks of the core and its glue, re-read now (the QSCRATCH store gate, K:7dffd78b342d).
  bool glueClocked()
  {
    return usbGlueClocked([](uint32_t offset) { return load(pianohw::kGcc + offset); });
  }
  uint32_t memRd(uint32_t off) { return off + 4 <= gDma.bytes ? rd32(uintptr_t(gDma.va) + off) : 0; }
  void memWr(uint32_t off, uint32_t v)
  {
    if (off + 4 <= gDma.bytes) wr32(uintptr_t(gDma.va) + off, v);
  }
  void memBarrier() { dsb(); }
  uint64_t dmaBus() const { return gDma.bus; }
};
KernelHal gHal;

// The SMMU stream 0x40: 1 a bypass bank (PianoDwc3's SmmuStream.h: fine for our non-cacheable rings), 2 an identity-mapped stage 1
// bank, write-back (SmmuIdentity.h: coherent, for Apple's xHCI). In start(), on the matching thread, as PianoDwc3 does (the
// stream-match registers are not touched later from another thread).
Region gSmmu;
IOBufferMemoryDescriptor *gSmmuTable;
uint32_t smmuRd(uint32_t off) { return rd32(gSmmu.va + off); }
void smmuWr(uint32_t off, uint32_t v)
{
  wr32(gSmmu.va + off, v);
  dsb();
}
bool smmuSetup(uint32_t mode)
{
  using namespace pianohw;
  if (!mapRegion(gSmmu, kSmmu, kSmmuBytes)) {
    note("smmu: the apps SMMU does not map: stream %#x left alone", kUsbStream);
    return false;
  }
  const uint64_t deadline = nowMs() + 100;
  const auto expired = [deadline] { return nowMs() >= deadline; };
  if (mode == 1) {
    const pianousb::SmmuPlan p = pianousb::planSmmuStream(kUsbStream, kSmmuBytes, smmuRd);
    const char *failure = pianousb::applySmmuStream(p, kUsbStream, smmuRd, smmuWr, expired);
    note("smmu: stream %#x: %s (groups %u banks %u; slot %u bank %u%s; smr %08x s2cr %08x)", kUsbStream,
         failure ? failure : p.keep ? "kept: it already bypasses" : "through a bypass bank (non-coherent: our rings are non-cacheable)",
         p.groups, p.banks, p.slot, p.bank, p.reuse ? ", the existing entry" : "", p.slot < 128 ? smmuRd(0x800 + 4 * p.slot) : 0,
         p.slot < 128 ? smmuRd(0xc00 + 4 * p.slot) : 0);
    return failure == nullptr;
  }
  gSmmuTable = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
      kernel_task, IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous), 4096, 0x0000000ffffff000ull);
  if (!gSmmuTable || gSmmuTable->prepare() != kIOReturnSuccess) {
    note("smmu: no page for the identity table: stream %#x left alone", kUsbStream);
    return false;
  }
  uint64_t *table = static_cast<uint64_t *>(gSmmuTable->getBytesNoCopy());
  const uint64_t tablePa = gSmmuTable->getPhysicalSegment(0, nullptr, kIOMemoryMapperNone);
  bzero(table, 4096);
  identityTable([table](unsigned i, uint64_t d) { table[i] = d; });
  cleanToPoc(table, 4096);
  const IdentityPlan p = planSmmuIdentity(kUsbStream, kSmmuBytes, smmuRd);
  IdentityTxn tx;
  const char *failure = applySmmuIdentity(p, kUsbStream, tablePa, smmuRd, smmuWr, expired, tx,
      [](uint32_t o, uint32_t w, uint32_t g, uint32_t m) { note("usb-a2b S1 off %x want %08x got %08x mask %08x", o, w, g, m); });
  if (failure && tx.bank) {
    const uint64_t end = nowMs() + 100;
    note("usb-a2b standalone unwind %u", unwindSmmuIdentity(p, smmuRd, smmuWr, [end] { return nowMs() >= end; }, tx));
  }
  const uint32_t cb = (p.pages + p.bank) * 4096;
  note("smmu: stream %#x: %s (groups %u banks %u; slot %u bank %u%s; table %#llx; sctlr %08x fsr %08x)", kUsbStream,
       failure ? failure : "identity map of DRAM from 2 GiB, write-back inner shareable (coherent)", p.groups, p.banks, p.slot, p.bank,
       p.reuse ? ", the existing entry redirected" : "", (unsigned long long)tablePa, p.bank < 128 ? smmuRd(cb + kCbSctlr) : 0,
       p.bank < 128 ? smmuRd(cb + kCbFsr) : 0);
  return failure == nullptr;
}

// ------------------------------------------------------------------------------------------------- levels 5 and 6: the steps
HostPolicy policy()
{
  HostPolicy p;
  p.coreSoftReset = gArgs.csr;
  p.utmiAsPipe = gArgs.utmi != 0;
  return p;
}

bool hostSwitchLogged(SwitchResult &sw)
{
  if (!gHostDeadline || nowMs() >= gHostDeadline) {
    stage(-10, "host switch refused without a live deadline");
    return false;
  }
  stage(10, "host switch: the device controller stopped, the glue (override off, UTMI as PIPE), soft reset, PRTCAPDIR host");
  sw = hostSwitch(gHal, policy());
  const CoreWords &f = sw.found, &n = sw.now;
  note("host switch: %s GSNPSID %08x GVERSION %08x; found GCTL %08x (PRTCAPDIR %u) DCTL %08x (run/stop %u, halted %u in %u us) GEVNTSIZ "
       "%08x, override %u of 3, UTMI as PIPE %u; DCTL.CSFTRST %s in %u us, GCTL soft reset %s",
       ipName(sw.gsnpsid), sw.gsnpsid, sw.gversion, f.gctl, prtcap(f.gctl), f.dctl, sw.wasRunning, sw.devHalted, sw.haltUs, f.gevntsiz,
       unsigned((f.qsHs & pianohw::kQsUtmiOtgVbusValid) != 0) + unsigned((f.qsHs & pianohw::kQsSwSessvldSel) != 0) +
           unsigned((f.qsSs & pianohw::kQsLane0PwrPresent) != 0),
       unsigned(utmiAsPipeBits(f.qsGeneral)), sw.csftrst ? "cleared" : "-", sw.csftrstUs, sw.gctlReset ? "pulsed 100 ms" : "not needed");
  note("host switch: now GCTL %08x (PRTCAPDIR %u) GSTS %08x (CURMOD %u after %u us) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x; "
       "QSCRATCH general %08x hs %08x ss %08x; %u stores (%u QSCRATCH, each after the clocks read on): %s",
       n.gctl, prtcap(n.gctl), n.gsts, n.gsts & 3u, sw.curmodUs, n.gusb2, n.gusb3, n.guctl, n.qsGeneral, n.qsHs, n.qsSs, sw.stores,
       sw.glueStores, sw.ok ? "host mode" : sw.why);
  if (!sw.ok) stage(-10, sw.why);
  return sw.ok;
}

struct Probe {
  Xhci x;
  Rings rings;
  bool running = false, noopOk = false;
};

Xhci readHostCaps()
{
  const Clocks clocks = surveyClocks(load);
  return surveyXhci(clocks, surveyCore(clocks, load), 1, load);
}

// Our own xHCI probe up to a running controller and the No-Op command (stages 11..17). False: stopped at a stage (logged).
bool xhciProbe(Probe &pr)
{
  stage(11, "xHCI capabilities");
  pr.x = readHostCaps();
  RingLayout l = ringLayout(pr.x, gArgs.slots);
  note("xHCI version %x.%02x, caplength %#x, %u slots (%u used), %u ports, %u scratchpad buffers, ERST max %u, AC64 %u CSZ %u PPC %u; "
       "doorbells %#x runtime %#x; protocols %u; region %#x bytes%s%s",
       pr.x.hciVersion >> 8, pr.x.hciVersion & 0xff, pr.x.capLength, pr.x.maxSlots, l.slots, pr.x.maxPorts, hcsScratchpads(pr.x.cap[2]),
       hcsErstMax(pr.x.cap[2]), pr.x.ac64, pr.x.csz, pr.x.ppc, pr.x.dbOff, pr.x.rtsOff, pr.x.protocolCount, l.bytes, l.error ? ": " : "",
       l.error ? l.error : "");
  if (l.error) {
    stage(-11, l.error);
    return false;
  }
  stage(12, "DMA region");
  if (!dmaAlloc(l.bytes)) {
    stage(-12, "no 64 KiB aligned contiguous DMA region");
    return false;
  }
  note("dma: %#x bytes at %#llx (%s), write-combined CPU mapping %p", gDma.bytes, (unsigned long long)gDma.bus,
       gDma.below4g ? "below 4 GiB: the 64-bit halves' order cannot matter" : "above 4 GiB: high halves first", gDma.va);
  pr.rings.l = l;
  pr.rings.bus = gDma.bus;
  stage(13, "xHCI halt and HCRST");
  const ResetResult rs = xhciReset(gHal, pr.x);
  note("xHCI reset: USBCMD %08x USBSTS %08x (was running %u; CNR %u us, halt %u us, HCRST + CNR %u us): %s", rs.usbcmd, rs.usbsts,
       rs.wasRunning, rs.cnrUs, rs.haltUs, rs.resetUs, rs.ok ? "ok" : rs.why);
  if (!rs.ok) {
    stage(-13, rs.why);
    return false;
  }
  stage(14, "xHCI rings: DCBAA, command ring, event ring, ERST, scratchpads");
  const InitResult in = xhciInit(gHal, pr.x, pr.rings);
  note("xHCI rings: DCBAAP %#llx CRCR %#llx ERSTBA %#llx ERDP %#llx CONFIG %08x PAGESIZE %08x USBSTS %08x: %s",
       (unsigned long long)in.dcbaap, (unsigned long long)in.crcr, (unsigned long long)in.erstba, (unsigned long long)in.erdp, in.config,
       in.pageSize, in.usbsts, in.ok ? "read back" : in.why);
  if (!in.ok) {
    stage(-14, in.why);
    return false;
  }
  stage(15, "root port power");
  const PortsResult ports = portsUp(gHal, pr.x);
  note("ports: %u, %u switched on (PPC %u)", ports.count, ports.powered, pr.x.ppc);
  stage(16, "run (RS 1, polled: no interrupt enabled)");
  const RunResult run = xhciRun(gHal, pr.x);
  note("xHCI run: USBCMD %08x USBSTS %08x after %u us: %s", run.usbcmd, run.usbsts, run.waitedUs, run.ok ? "running" : run.why);
  if (!run.ok) {
    stage(-16, run.why);
    return false;
  }
  pr.running = true;
  stage(17, "No-Op command");
  const NoopResult n = noop(gHal, pr.x, pr.rings);
  note("No-Op: event %08x %08x %08x %08x: type %u code %u for TRB %#llx (expected %#llx) after %u us, %u other events (ports %#x), "
       "USBSTS %08x: %s",
       n.completion.d[0], n.completion.d[1], n.completion.d[2], n.completion.d[3], n.completion.type(), n.completion.code(),
       (unsigned long long)n.completion.pointer(), (unsigned long long)n.trb, n.waitedUs, n.other, n.portEvents, n.usbsts,
       n.ok ? "PASS" : n.why);
  if (!n.ok) stage(-17, n.why);
  pr.noopOk = n.ok;
  return n.ok;
}

void portLine(const Xhci &x, unsigned port, uint32_t v, const char *what)
{
  note("port %u (USB %u)%s%s PORTSC %08x: connected %u enabled %u power %u reset %u over-current %u, link state %u, speed %s (ID %u), changes %03x",
       port, portMajor(x, port), *what ? " " : "", what, v, (v & kPortCcs) != 0, (v & kPortPed) != 0, (v & kPortPp) != 0, (v & kPortPr) != 0,
       (v & kPortOca) != 0, portLinkState(v), speedName(portSpeed(v)), portSpeed(v), (v & kPortChangeBits) >> 17);
}

// The root ports: each one's state; a connected USB 2 port reset (piano-usbhost-reset=1); the change bits acknowledged.
void portsReport(Probe &pr, char *summaryOut, size_t size)
{
  stage(18, "root ports: connection (and, with piano-usbhost-reset=1, a USB 2 port reset)");
  size_t used = 0;
  summaryOut[0] = 0;
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(pr.x, i));
    portLine(pr.x, i, v, "");
    const char *state = (v & kPortCcs) ? "connected" : "-";
    if ((v & kPortCcs) && gArgs.reset && portMajor(pr.x, i) == 2) {
      const PortResetResult r = portReset(gHal, pr.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "", r.ok ? " speed" : "");
      state = r.ok ? speedName(portSpeed(r.after)) : "reset failed";
    } else {
      portAck(gHal, pr.x, i, v);
    }
    if (used < size) used += size_t(snprintf(summaryOut + used, size - used, "%s%u:%s", i > 1 ? " " : "", i, state));
  }
  uint32_t ports = 0;
  const unsigned events = drainEvents(gHal, pr.x, pr.rings, &ports);
  if (events) note("events: %u more (port status changes for ports %#x), acknowledged", events, ports);
}

// The host session's watch: PORTSC re-read every period, a line per change; events drained.
void portWatch(Probe &pr, uint32_t seconds)
{
  if (!seconds) return;
  stage(19, "port watch (plug and unplug now)");
  const unsigned count = pr.x.maxPorts < 16 ? pr.x.maxPorts : 16;
  uint32_t last[16] = {};
  for (unsigned i = 1; i <= count; ++i) last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
  const uint64_t start = nowMs(), end = gHostDeadline ? gHostDeadline : start + uint64_t(seconds) * 1000;
  unsigned changes = 0;
  while (nowMs() < end) {
    IOSleep(gArgs.period);
    uint32_t ports = 0;
    drainEvents(gHal, pr.x, pr.rings, &ports);
    for (unsigned i = 1; i <= count; ++i) {
      const uint32_t v = gHal.rd(portscAt(pr.x, i));
      if ((v & ~kPortChangeBits) == last[i - 1] && !(v & kPortChangeBits)) continue;
      const uint64_t at = nowMs() - start;
      char what[32];
      snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
      if ((v & ~kPortChangeBits) != last[i - 1]) {
        ++changes;
        portLine(pr.x, i, v, what);
      }
      last[i - 1] = v & ~kPortChangeBits;
      if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(pr.x, i) == 2) {
        const PortResetResult r = portReset(gHal, pr.x, i);
        note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
             r.ok ? speedName(portSpeed(r.after)) : "");
        last[i - 1] = gHal.rd(portscAt(pr.x, i)) & ~kPortChangeBits;
      } else {
        portAck(gHal, pr.x, i, v);
      }
    }
  }
  note("port watch done: %u changes in %u s; USBSTS %08x", changes, seconds, gHal.rd(xhciAt(pr.x).op + kOpUsbSts));
}

// The end of a host session: the controller halted and reset (it forgets the rings); with piano-usbhost-back, device mode.
bool hostEnd(Probe *pr, const SwitchResult &sw, bool back)
{
  // A failed RUN acknowledgement can still leave RS=1. Stop every probed
  // controller, including partial starts, before changing role.
  if (pr && pr->x.sane) {
    const StopResult st = xhciStop(gHal, pr->x);
    note("xHCI stop: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
    if (!st.ok) { stage(-20, "xHCI stop unconfirmed: device reclaim forbidden"); return false; }
    pr->running = false;
  }
  if (!back) {
    note("host mode kept (piano-usbhost-back=0): the core stays in the host role until the next boot");
    return true;
  }
  stage(20, "back to device mode (piano-usbhost-back)");
  const BackResult b = backToDevice(gHal, sw, policy());
  note("back: GCTL %08x (PRTCAPDIR %u) GUSB2PHYCFG %08x GUSB3PIPECTL %08x GUCTL %08x QSCRATCH hs %08x ss %08x; GCTL soft reset %u, "
       "override restored %u; %u stores: %s",
       b.now.gctl, prtcap(b.now.gctl), b.now.gusb2, b.now.gusb3, b.now.guctl, b.now.qsHs, b.now.qsSs, b.gctlReset, b.overrideRestored,
       b.stores, b.ok ? "device role (PianoDwc3's takeover programs the rest)" : b.why);
  if (!b.ok) stage(-20, b.why);
  return b.ok;
}

// -------------------------------------------------------------------------------------------- the opt-in QMP bring-up (H7)
// The session-scoped state of the QMP USB3 PHY (piano-usbhost-qmp-init=1, QmpPhy.h): tried = the PHY was programmed (the caller
// owes qmpDown before the device reclaim), locked = its ready poll passed (false: unwound, the session went on on UTMI),
// leased = the lease word's USB3 route held for the session.
struct QmpSession {
  bool tried = false, locked = false, leased = false, flipped = false;
  QmpUpResult up;
  QmpDownResult down;
};
// gpio61 (the pmic-glink orientation line): high = reverse (LNX ucsi_glink's reading).
bool gpio61High()
{
  const Pins p = surveyPins(load);
  return decodePin(p.orientation.cfg, p.orientation.io).in;
}
bool qmpUpLogged(QmpSession &q, bool flipped)
{
  q.flipped = flipped;
  q.up = qmpUp(gHal, flipped);
  q.tried = q.up.tried;
  q.locked = q.up.ok;
  note("qmp: bring-up %s: gdsc was off %u, aux %u, com_aux %u, clkref %u; BCRs pulsed %u; DP_COM mode %08x typec %08x (%s)",
       q.up.ok ? "started" : q.up.fallback ? "FAILED (unwound)" : "REFUSED", unsigned(q.up.gdscWasOff), unsigned(q.up.auxWasOff),
       unsigned(q.up.comAuxWasOff), unsigned(q.up.refWasOff), unsigned(q.up.bcrPulsed), q.up.phyMode, q.up.typec,
       flipped ? "reverse" : "normal");
  note("qmp: %u stores (%u on QSCRATCH), %u word-list entries; PCS_STATUS1 %08x, PHYSTATUS %s after %u us", q.up.stores,
       q.up.glueStores, q.up.tableWords, q.up.pcsStatus1, q.up.ok ? "clear" : "stuck", q.up.lockUs);
  if (q.up.ok)
    note("qmp: pipe mux %u (%s), pipe branch %08x, QSCRATCH general %08x, extra_inp %08x: the real PIPE is the QMP's",
         q.up.pipeMux, pipeMuxName(q.up.pipeMux), q.up.pipeBranch, q.up.qsGeneral, q.up.extraInp);
  else
    note("qmp: %s: %s", q.up.fallback ? "unwound to the UTMI loan (the session goes on at high speed)" : "nothing written", q.up.why);
  return q.up.ok;
}
void qmpDownLogged(QmpSession &q)
{
  if (!q.tried) return;
  q.down = qmpDown(gHal);
  if (q.down.ok) q.tried = false;   // a refused teardown keeps tried: the controller stays held and qmpDown is still owed
  note("qmp: down: PCS start %08x power_down %08x; pipe mux %u, QSCRATCH general %08x (UTMI as PIPE), extra_inp %08x (SS_DISABLE "
       "%u); %u stores: %s",
       q.down.pcsStart, q.down.pcsPowerDown, q.down.pipeMux, q.down.qsGeneral, q.down.extraInp,
       unsigned((q.down.extraInp & kQscratchSsDisable) != 0), q.down.stores,
       q.down.ok ? "the core back on the UTMI loan's footing" : q.down.why);
  if (!q.down.ok) note("qmp: the teardown did not confirm: the controller is held for its boot guard");
}
// The end of a host session with a programmed QMP (the safety order): the xHCI's confirmed stop first - a still-running
// controller is never powered down under; then a DP2 dock's pin on the USB3 lane defers the power-down with the device
// reclaim; the power-down must confirm before backToDevice. Anything short of that holds the controller (tried stays set:
// qmpDown is still owed) and forbids the reclaim. Nothing programmed (default off, a refusal, a verified fallback): hostEnd
// unchanged.
bool hostEndWithQmp(QmpSession &q, Probe *pr, const SwitchResult &sw, bool back)
{
  if (!q.tried || !back) return hostEnd(pr, sw, back);
  const bool stopped = pr && pr->x.sane ? hostEnd(pr, sw, false) : true;
  switch (qmpDownAdmission(stopped, piano_usbc_combo_lease.word())) {
  case QmpDownAdmission::holdStop:
    stage(-20, "xHCI stop unconfirmed: the QMP teardown is forbidden, the device reclaim with it");
    return false;
  case QmpDownAdmission::holdPin:
    stage(-20, "the lease word's DP claim pins the USB3 route: the QMP teardown is deferred, the device reclaim with it");
    return false;
  case QmpDownAdmission::admit: break;
  }
  qmpDownLogged(q);
  if (!q.down.ok) {
    stage(-20, "the QMP teardown did not confirm: the device reclaim is forbidden");
    return false;
  }
  return hostEnd(nullptr, sw, true);
}

}  // namespace

// --------------------------------------------------------------------------------------------- level 6: PianoUsbHostNub (A1)
// The provider Apple's AppleUSBXHCI gets instead of a PCI device, after QcomDwc3's QcomDwc3Nub (BSD-2-Clause-Patent; facts and
// shape, written anew): the core's first 32 KiB as device memory 0, the name usb-host0, a 4-byte bus-number 0, and interrupt
// source 0 in the IOService terms an IOInterruptEventSource uses (type, register, enable, disable). The line is SPI 133 through
// ArmCpu's armcpu_spi_attach (PianoIrq.h's SpiLine: one handler per INTID, no detach): enable/disable are the distributor's
// set-enable / clear-enable bits (write-one, no read-modify-write); a storm (20000 entries in 100 ms) disables it for good. With
// piano-usbhost-irq=0, or when the line is taken (PianoDwc3's piano-usb-irq=1), a thread calls the handler every millisecond while
// it is enabled, with interrupts off as a primary handler would run.
class PianoUsbHostNub : public IOService {
  OSDeclareDefaultStructors(PianoUsbHostNub)

 public:
  IOReturn getInterruptType(int source, int *interruptType) override;
  IOReturn registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon) override;
  IOReturn unregisterInterrupt(int source) override;
  IOReturn enableInterrupt(int source) override;
  IOReturn disableInterrupt(int source) override;
};
OSDefineMetaClassAndStructors(PianoUsbHostNub, IOService)

namespace {

constexpr const char *kStackGate = "PianoUsbHostStack";   // the IOResources gate of the stack's resource personalities
struct NubIrq {
  IOInterruptAction action;
  OSObject *target;
  void *refCon;
  PianoUsbHostNub *nub;
  pianousbhost::NubIrqGate gate;   // enabled / inFlight / quiescing
  volatile bool polled, pollThread;
  pianoirq::SpiLine line;
  pianoirq::StormGuard storm;
  volatile uint64_t entries, strays, polls, registers, enables, disables;
  uintptr_t faultPorts;
  uintptr_t clockPage;
  unsigned faultPortCount;
  uint32_t overcurrent;
};
NubIrq gNubIrq;

bool watchAppleOvercurrent(const Xhci &x)
{
  // The caps check limits MaxPorts to 16, so all PORTSC words fit in this mapped page.
  const uintptr_t page = pageVa(kXhci);
  if (!page) return false;
  gNubIrq.faultPorts = page + x.capLength + kOpPortBase;
  __atomic_store_n(&gNubIrq.overcurrent, 0u, __ATOMIC_RELAXED);
  __atomic_store_n(&gNubIrq.faultPortCount, x.maxPorts, __ATOMIC_RELEASE);
  return true;
}

void lineMask()
{
  NubIrq &q = gNubIrq;
  if (q.line.up && q.line.gicd) {
    wr32(q.line.gicd + pianoirq::gicdIcenabler(q.line.id), pianoirq::gicdBit(q.line.id));
    dsb();
  }
}
void lineUnmask()
{
  NubIrq &q = gNubIrq;
  if (q.line.up && q.line.gicd && !q.line.tripped) {
    wr32(q.line.gicd + 0x100 + 4 * (q.line.id / 32), pianoirq::gicdBit(q.line.id));   // GICD_ISENABLER
    dsb();
  }
}
void nubDeliver(bool polled = false)
{
  NubIrq &q = gNubIrq;
  if (q.gate.enter()) {
    const auto action = __atomic_load_n(&q.action, __ATOMIC_ACQUIRE);
    const uintptr_t clockPage = q.clockPage;
    if (!action || (clockPage && !usbGlueClocked([clockPage](uint32_t offset) { return rd32(clockPage + (offset & 0xfff)); }))) {
      q.gate.leave();
      return;
    }
    // Capture OCC before Apple's work loop can acknowledge it.
    const unsigned count = polled ? __atomic_load_n(&q.faultPortCount, __ATOMIC_ACQUIRE) : 0;
    if (count && !__atomic_load_n(&q.overcurrent, __ATOMIC_RELAXED)) {
      uint32_t overcurrent = 0;
      for (unsigned i = 0; i < count; ++i) overcurrent |= portOvercurrentBits(rd32(q.faultPorts + i * kOpPortStride));
      if (overcurrent) __atomic_store_n(&q.overcurrent, overcurrent, __ATOMIC_RELEASE);
    }
    action(q.target, q.refCon, q.nub, 0);
  }
  q.gate.leave();
}
// appleDown()'s one-way teardown latch (quiescing stays set until appleUp()).
bool nubDrain() { return gNubIrq.gate.teardownDrain([] { lineMask(); }, [] { return nowMs(); }, [] { IOSleep(1); }); }
// unregisterInterrupt()'s drain: does NOT latch quiescing (Apple unregisters and re-registers the source during start).
bool nubUnregisterDrain() { return gNubIrq.gate.unregisterDrain([] { lineMask(); }, [] { return nowMs(); }, [] { IOSleep(1); }); }

// Primary interrupt context (ArmCpu's handler, before the EOI): Apple's filter runs here and disables the source until its work
// loop has run (IOFilterInterruptEventSource's disableInterruptOccurred calls disableInterrupt below).
void nubPrimary(void *)
{
  NubIrq &q = gNubIrq;
  pianoirq::bump(q.entries);
  if (q.storm.stray(mach_absolute_time())) {
    if (!q.line.tripped) q.line.disable();
    return;
  }
  if (!q.gate.enabled()) {
    pianoirq::bump(q.strays);
    lineMask();
    return;
  }
  nubDeliver();
}
void nubPoll(void *, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-usbhost-poll");
  NubIrq &q = gNubIrq;
  for (;;) {
    IOSleep(1);
    if (!q.gate.enabled()) continue;
    const boolean_t was = ml_set_interrupts_enabled(FALSE);
    nubDeliver(true);
    ml_set_interrupts_enabled(was);
    pianoirq::bump(q.polls);
  }
}
void startPolling()
{
  NubIrq &q = gNubIrq;
  q.polled = true;
  if (q.pollThread) return;
  thread_t t = nullptr;
  if (kernel_thread_start(nubPoll, nullptr, &t) == KERN_SUCCESS) {
    thread_deallocate(t);
    q.pollThread = true;
  }
}

}  // namespace

IOReturn PianoUsbHostNub::getInterruptType(int source, int *interruptType)
{
  if (source != 0 || !interruptType) return kIOReturnNoInterrupt;
  *interruptType = kIOInterruptTypeLevel;
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::registerInterrupt(int source, OSObject *target, IOInterruptAction handler, void *refCon)
{
  NubIrq &q = gNubIrq;
  if (source != 0 || !handler) return kIOReturnNoInterrupt;
  if (__atomic_load_n(&q.action, __ATOMIC_ACQUIRE)) return kIOReturnNoResources;
  q.target = target;
  q.refCon = refCon;
  q.nub = this;
  q.gate.disable(lineMask);
  pianoirq::bump(q.registers);
  if (!q.polled && !q.line.up) {
    uint64_t window = 0;
    nanoseconds_to_absolutetime(100 * 1000 * 1000ull, &window);
    q.storm = pianoirq::stormGuard(window, 20000);
    const IOReturn r = q.line.attach(pianoirq::intid(pianohw::kDwc3Spi), false, nubPrimary, nullptr);
    if (r == kIOReturnSuccess) {
      lineMask();   // until enableInterrupt
      note("nub: interrupt 0 registered by %s: SPI %u (INTID %u, level) attached, readback %#x router %#llx; masked until enabled",
           target ? target->getMetaClass()->getClassName() : "?", pianohw::kDwc3Spi, q.line.id, q.line.readback,
           (unsigned long long)q.line.router);
    } else {
      note("nub: interrupt 0 registered by %s: SPI %u attach failed (%#x: taken by PianoDwc3's piano-usb-irq=1?): polled every 1 ms",
           target ? target->getMetaClass()->getClassName() : "?", pianohw::kDwc3Spi, r);
      startPolling();
    }
  } else if (q.polled) {
    note("nub: interrupt 0 registered by %s: polled every 1 ms (piano-usbhost-irq=0)", target ? target->getMetaClass()->getClassName() : "?");
    startPolling();
  }
  __atomic_store_n(&q.action, handler, __ATOMIC_RELEASE);
  q.gate.registered();
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::unregisterInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  if (!nubUnregisterDrain()) return kIOReturnBusy;
  q.target = nullptr;
  q.refCon = nullptr;
  __atomic_store_n(&q.action, IOInterruptAction(nullptr), __ATOMIC_RELEASE);
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::enableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  pianoirq::bump(q.enables);
  if (!__atomic_load_n(&q.action, __ATOMIC_ACQUIRE) || !q.gate.enable(lineUnmask)) return kIOReturnNotReady;
  return kIOReturnSuccess;
}

IOReturn PianoUsbHostNub::disableInterrupt(int source)
{
  NubIrq &q = gNubIrq;
  if (source != 0) return kIOReturnNoInterrupt;
  pianoirq::bump(q.disables);
  q.gate.disable([] { lineMask(); });
  return kIOReturnSuccess;
}

namespace {

PianoUsbHostNub *gNub;
IOService *gAppleXhci;   // retained once seen

// The nub, attached to the platform expert as QcomDwc3 does (the provider chain Apple's family sees above a PCI controller ends
// at the platform too). Not registered yet.
PianoUsbHostNub *makeNub()
{
  PianoUsbHostNub *nub = OSTypeAlloc(PianoUsbHostNub);
  IODeviceMemory *range = IODeviceMemory::withRange(kXhci, kXhciBytes);
  const OSObject *object = range;
  OSArray *ranges = range ? OSArray::withObjects(&object, 1) : nullptr;
  OSData *zero = OSData::withBytes("\0\0\0\0", 4);
  bool ok = nub && nub->init() && ranges && zero;
  if (ok) {
    nub->setDeviceMemory(ranges);
    nub->setName("usb-host0");
    nub->setProperty("bus-number", zero);
    nub->setProperty("piano-usbhost-nub", "DWC3 usb@a600000 xHCI window, SPI 133 (docs/drivers/usb-host.md H6)");
    ok = nub->attach(IOService::getPlatform());
  }
  OSSafeReleaseNULL(ranges);
  OSSafeReleaseNULL(range);
  OSSafeReleaseNULL(zero);
  if (!ok) OSSafeReleaseNULL(nub);
  return nub;
}

IOService *copyClient(IOService *nub)
{
  IOService *found = nullptr;
  if (OSIterator *it = nub->getClientIterator()) {
    while (OSObject *o = it->getNextObject())
      if ((found = OSDynamicCast(IOService, o))) {
        found->retain();
        break;
      }
    it->release();
  }
  return found;
}

// What Apple's stack enumerated: how many IOUSBHostDevice services, the last one's vendor and product (QcomDwc3's hostStats).
unsigned usbDevices(uint32_t *vidPid)
{
  unsigned count = 0;
  OSDictionary *match = IOService::serviceMatching("IOUSBHostDevice");
  OSIterator *devices = match ? IOService::getMatchingServices(match) : nullptr;
  while (OSObject *o = devices ? devices->getNextObject() : nullptr) {
    IORegistryEntry *e = OSDynamicCast(IORegistryEntry, o);
    bool ours = false;
    for (IORegistryEntry *parent = e; parent; parent = parent->getParentEntry(gIOServicePlane))
      if (parent == gNub) { ours = true; break; }
    if (!ours) continue;
    ++count;
    OSNumber *vendor = e ? OSDynamicCast(OSNumber, e->getProperty("idVendor")) : nullptr;
    OSNumber *product = e ? OSDynamicCast(OSNumber, e->getProperty("idProduct")) : nullptr;
    if (vendor && product) *vidPid = vendor->unsigned32BitValue() << 16 | (product->unsigned32BitValue() & 0xffffu);
  }
  OSSafeReleaseNULL(devices);
  OSSafeReleaseNULL(match);
  return count;
}

// The controller class level 6 attaches to the nub: Apple's own (path A1) or our three-override subclass (path A2,
// piano-usbhost-a2=1; docs/drivers/usb-host.md §5.4), each with the kext that defines it.
const char *controllerClass() { return gArgs.a2 ? "PianoXhciHost" : "AppleUSBXHCI"; }
const char *controllerKext() { return gArgs.a2 ? "com.unixnu.driver.PianoXhciHost" : "com.apple.driver.usb.AppleUSBXHCI"; }

// The controller class's kext and metaclass: Apple's is loaded on demand (its libraries: IOUSBHostFamily, IOAccessoryManager,
// IOPortFamily, ...); ours is in the collection and loaded at boot (it names those libraries itself), so the load is a no-op.
bool controllerClassPresent()
{
  const OSReturn loaded = OSKextLoadKextWithIdentifier(controllerKext());
  const OSSymbol *name = OSSymbol::withCString(controllerClass());
  const OSMetaClass *meta = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
  if (name) name->release();
  note("%s: kext load %#x, class %s (instance size %u)%s", controllerClass(), loaded, meta ? "registered" : "NOT registered",
       meta ? meta->getClassSize() : 0,
       meta ? (gArgs.a2 ? " (path A2: our subclass of the collection's AppleUSBXHCI; 3976 = 0xf88 is the original's size)" : "")
            : (gArgs.a2 ? ": this collection has no PianoXhciHost (PIANO_USBHOST_A2=1 links it)"
                        : ": the host stack is not in this kernel collection (PIANO_USBHOST_STACK=1)"));
  return meta != nullptr;
}

// piano-usbhost-attach=2: the class by name, as QcomDwc3 starts its subclass (init, attach, start), without one.
IOService *attachDirect(PianoUsbHostNub *nub)
{
  OSObject *object = OSMetaClass::allocClassWithName(controllerClass());
  IOService *driver = OSDynamicCast(IOService, object);
  if (!driver) {
    note("attach: allocClassWithName(%s) gave %s: an abstract class?%s", controllerClass(), object ? "no IOService" : "nothing",
         gArgs.a2 ? " (our own subclass is concrete: a missing class means it is not in this collection)"
                  : " (A1 cannot work then; path A2 gives a concrete subclass: piano-usbhost-a2=1)");
    OSSafeReleaseNULL(object);
    return nullptr;
  }
  OSDictionary *table = OSDictionary::withCapacity(4);
  if (table) {
    const char *const pairs[3][2] = {{"IOClass", controllerClass()}, {"IOProviderClass", "PianoUsbHostNub"},
                                     {"CFBundleIdentifier", controllerKext()}};
    for (const auto &pair : pairs) {
      const OSSymbol *value = OSSymbol::withCStringNoCopy(pair[1]);
      if (value) {
        table->setObject(pair[0], value);
        value->release();
      }
    }
  }
  const bool initialised = driver->init(table);
  OSSafeReleaseNULL(table);
  bool started = false;
  if (initialised && driver->attach(nub)) {
    started = driver->start(nub);
    if (!started) driver->detach(nub);
  }
  note("attach: %s allocated (%u bytes), init %u, start %s", controllerClass(), driver->getMetaClass()->getClassSize(), initialised,
       started ? "true" : "FALSE");
  if (!started) {
    driver->release();
    return nullptr;
  }
  driver->registerService();
  return driver;   // retained (allocation reference)
}

struct AppleState {
  uint32_t usbcmd, usbsts, portsc[4], power, devices, vidPid;
  uint64_t dcbaap, erstba, erdp;
};
AppleState appleState(const Xhci &x)
{
  AppleState s = {};
  const XhciAt at = xhciAt(x);
  s.usbcmd = load(at.op + kOpUsbCmd);
  s.usbsts = load(at.op + kOpUsbSts);
  for (unsigned i = 0; i < 4 && i < x.maxPorts; ++i) s.portsc[i] = load(portscAt(x, i + 1));
  s.dcbaap = rd64(gHal, at.op + kOpDcbaap);
  s.erstba = rd64(gHal, at.rt + kRtIr0 + kIrErstba);
  s.erdp = rd64(gHal, at.rt + kRtIr0 + kIrErdp) & ~0xfull;
  s.power = gAppleXhci ? uint32_t(gAppleXhci->getPowerState()) : ~0u;
  s.devices = usbDevices(&s.vidPid);
  return s;
}
void appleLine(const char *when, const AppleState &s)
{
  const NubIrq &q = gNubIrq;
  note("Apple xHCI %s: USBCMD %08x USBSTS %08x PORTSC %08x %08x DCBAAP %#llx ERSTBA %#llx ERDP %#llx; power state %d; "
       "USB devices %u (last %04x:%04x)",
       when, s.usbcmd, s.usbsts, s.portsc[0], s.portsc[1], (unsigned long long)s.dcbaap, (unsigned long long)s.erstba,
       (unsigned long long)s.erdp, int(s.power), s.devices, s.vidPid >> 16, s.vidPid & 0xffff);
  note("xHCI IRQ %s: %s; interrupt %s: %llu entries %llu strays %llu polls, %llu enables %llu disables",
       when, ((s.dcbaap | s.erstba | s.erdp) >> 32) ? "64-bit addresses: the write order matters" : "below 4 GiB",
       q.polled ? "polled" : q.line.up ? "SPI 133" : "not registered",
       (unsigned long long)q.entries, (unsigned long long)q.strays, (unsigned long long)q.polls, (unsigned long long)q.enables,
       (unsigned long long)q.disables);
}

// Level 6 after the switch: the gate, the nub, Apple's xHCI on it (stages 30..32); appleTick is one sample of the watch (stage 33).
bool appleUp()
{
  gNubIrq.gate.reopen();
  stage(30, "the host stack's gate resource PianoUsbHostStack (IOUSBHostFamily's and IOUSBMassStorageDriver's resource personalities)");
  IOService::publishResource(kStackGate);
  // AppleUSBHostResources and AppleUSBHostResourcesTypeC share one match category on IOResources: one of them starts.
  IOService *resources = nullptr;
  const char *const names[2] = {"AppleUSBHostResources", "AppleUSBHostResourcesTypeC"};
  for (unsigned i = 0; i < 2 && !resources; ++i) {
    OSDictionary *match = IOService::serviceMatching(names[i]);
    resources = match ? IOService::waitForMatchingService(match, (i ? 1ull : 10ull) * kSecondScale) : nullptr;
    OSSafeReleaseNULL(match);
  }
  note("stack: %s %s", resources ? resources->getMetaClass()->getClassName() : "AppleUSBHostResources",
       resources ? "up (IOUSBHostFamily loaded through the gate)" :
                   "not up within 11 s (no IOUSBHostFamily in this kernel collection: PIANO_USBHOST_STACK=1, or its personality's gate)");
  const bool resourcesReady = resources != nullptr;
  OSSafeReleaseNULL(resources);
  if (!resourcesReady || !controllerClassPresent()) return false;
  const OSObject *cable = IOService::getResourceService()->getProperty("AppleUSBCableType");
  const OSString *cableName = OSDynamicCast(OSString, cable);   // an OSSymbol too
  note("stack: resource AppleUSBCableType %s", cableName ? cableName->getCStringNoCopy() : cable ? "(not a string)" : "(none)");
  const bool present = controllerClassPresent();
  stage(31, "PianoUsbHostNub: usb-host0, the core's first 32 KiB, bus-number 0, interrupt source 0");
  gNubIrq.polled = !gArgs.irq;
  gNub = makeNub();
  if (!gNub) {
    stage(-31, "the nub could not be made or attached");
    return false;
  }
  note("nub: %s attached to the platform expert (memory %#llx + %#x, interrupt 0 = %s)", gNub->getName(), (unsigned long long)kXhci,
       kXhciBytes, gArgs.irq ? "SPI 133 through ArmCpu" : "polled (piano-usbhost-irq=0)");
  char what[160] = "nub only (piano-usbhost-attach=0)";
  if (gArgs.attach == 1)
    snprintf(what, sizeof what, "%s through its personality (registerService)", controllerClass());
  else if (gArgs.attach == 2)
    snprintf(what, sizeof what, "%s allocated by name, init/attach/start (no personality)", controllerClass());
  else if (gArgs.attach == 3)
    snprintf(what, sizeof what, "%s through its personality, then allocated by name if no client matched (one boot answers both)",
             controllerClass());
  stage(32, what);
  if (gArgs.attach == 0) {
    note("attach: none (piano-usbhost-attach=0): the nub is not registered");
  } else if (!present) {
    note("attach: skipped: no %s class", controllerClass());
  } else if (gArgs.attach == 2) {
    gAppleXhci = attachDirect(gNub);
  } else {
    gNub->registerService();
    for (unsigned i = 0; i < 100 && !gAppleXhci; ++i) {
      IOSleep(100);
      gAppleXhci = copyClient(gNub);
    }
    note("attach: %s", gAppleXhci ? "a client on the nub" :
         gArgs.attach == 3 ? "no client within 10 s (the personality did not match, or its start failed): allocating the class by "
                             "name now (piano-usbhost-attach=3)"
                           : "no client within 10 s (the personality did not match, or its start failed: "
                             "piano-usbhost-attach=2 logs the allocation and start)");
    // piano-usbhost-attach=3: one boot answers both questions - did IOKit matching find our personality, and does the class's
    // start() accept this nub at all (the matching path keeps IOKit's own reasons out of sight).
    if (!gAppleXhci && gArgs.attach == 3) note("attach: no direct fallback while asynchronous matching may still own the nub");
  }
  if (gAppleXhci)
    note("attach: client %s, power state %u", gAppleXhci->getMetaClass()->getClassName(), unsigned(gAppleXhci->getPowerState()));
  if (!gAppleXhci) return false;
  return strcmp(gAppleXhci->getMetaClass()->getClassName(), controllerClass()) == 0;
}

volatile uint32_t gAppleStarted;
void appleStartThread(void *, wait_result_t)
{
  const bool ok = appleUp();
  __atomic_store_n(&gAppleStarted, ok ? 1u : 2u, __ATOMIC_RELEASE);
}
// Returns -1 while a start is still executing: caller must retain the controller.
int appleUpBounded(uint64_t deadline, bool (*keep)(void *) = nullptr, void *context = nullptr)
{
  __atomic_store_n(&gAppleStarted, 0u, __ATOMIC_RELEASE);
  thread_t t = nullptr;
  if (kernel_thread_start(appleStartThread, nullptr, &t) != KERN_SUCCESS) return 0;
  thread_deallocate(t);
  const uint64_t local = nowMs() + 25000;
  const uint64_t end = deadline < local ? deadline : local;
  uint64_t stoppingAt = end;
  while (!__atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE) && nowMs() < stoppingAt) {
    const uint64_t stop = nowMs() + 2000;
    if ((hostSleeping() || (keep && !keep(context))) && stop < stoppingAt) stoppingAt = stop;
    IOSleep(10);
  }
  const uint32_t result = __atomic_load_n(&gAppleStarted, __ATOMIC_ACQUIRE);
  return result == 1 ? 1 : result == 2 ? 0 : -1;
}

struct AppleWatch {
  AppleState last;
  uint64_t start, lastLine;
};
void appleWatchBegin(const Xhci &x, AppleWatch &w)
{
  stage(33, "watch of Apple's xHCI (registers from our side, interrupt counts, IOUSBHostDevice services)");
  w.last = appleState(x);
  appleLine("+0 s", w.last);
  w.start = w.lastLine = nowMs();
}
// One sample: a line when something changed, or every 30 s.
void appleTick(const Xhci &x, AppleWatch &w)
{
  const AppleState s = appleState(x);
  const AppleState &last = w.last;
  const bool changed = s.usbcmd != last.usbcmd || (s.usbsts & ~kUsbStsEint) != (last.usbsts & ~kUsbStsEint) || s.portsc[0] != last.portsc[0] ||
                       s.portsc[1] != last.portsc[1] || s.dcbaap != last.dcbaap || s.erstba != last.erstba || s.power != last.power ||
                       s.devices != last.devices || s.vidPid != last.vidPid;
  if (changed || nowMs() - w.lastLine >= 30000) {
    char when[32];
    const uint64_t at = nowMs() - w.start;
    snprintf(when, sizeof when, "+%llu.%01llu s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
    appleLine(when, s);
    w.lastLine = nowMs();
  }
  w.last = s;
}
// The end of Apple's session: the nub terminated (Apple's family stops its devices and the controller), then halted and reset.
bool loanMediaPresent();
volatile uint32_t gAppleTerminated;
bool gAppleForceStop;
void appleTerminate(void *arg, wait_result_t)
{
  auto *nub = static_cast<PianoUsbHostNub *>(arg);
  if (gArgs.teardownV2 && !gAppleForceStop && loanMediaPresent()) {
    __atomic_store_n(&gAppleTerminated, 3u, __ATOMIC_RELEASE);
    nub->release();
    return;
  }
  const IOOptionBits options = kIOServiceSynchronous | (gAppleForceStop ? kIOServiceRequired : 0);
  const bool ok = nub->terminate(options);
  __atomic_store_n(&gAppleTerminated, ok ? 1u : 2u, __ATOMIC_RELEASE);
  nub->release();
}
bool appleTerminateBounded(uint32_t waitMs, void (*check)(void *) = nullptr, void *context = nullptr)
{
  if (!gNub) return true;
  __atomic_store_n(&gAppleTerminated, 0u, __ATOMIC_RELEASE);
  thread_t thread = nullptr;
  gNub->retain();
  if (kernel_thread_start(appleTerminate, gNub, &thread) != KERN_SUCCESS) { gNub->release(); return false; }
  thread_deallocate(thread);
  const uint64_t end = nowMs() + waitMs;
  for (;;) {
    if (check) check(context);
    const uint32_t result = __atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE);
    if (result >= 2) return false;
    // IOKit can accept termination while a client still has deferred stop.
    const auto retired = [](IOService *service) {
      return !service || (service->isInactive() && !service->getClient() && !service->getProvider());
    };
    if (result == 1 && (!gArgs.teardownV2 || (retired(gNub) && retired(gAppleXhci))))
      return true;
    if (nowMs() >= end) return false;
    IOSleep(10);
  }
}

bool appleDown(const Xhci &x, bool force = true, bool *deferred = nullptr,
               void (*check)(void *) = nullptr, void *context = nullptr)
{
  if (!gHal.glueClocked()) {
    nubDrain();
    note("usb-a2b clocks unavailable during retirement; controller held");
    return false;
  }
  gAppleForceStop = force && gArgs.teardownV2;
  const AppleDownResult result = appleDownOrder(gArgs.teardownV2, nubDrain,
      [check, context](uint32_t waitMs) { return appleTerminateBounded(waitMs, check, context); });
  if (result == AppleDownResult::drainUnconfirmed) {
    note("usb-a2b poll callback drain unconfirmed; controller held");
    return false;
  }
  if (result == AppleDownResult::terminationUnconfirmed) {
    if (deferred && __atomic_load_n(&gAppleTerminated, __ATOMIC_ACQUIRE) == 3u) {
      *deferred = true;
      return false;
    }
    note("usb-a2b Apple termination unconfirmed; controller/DMA held for boot guard");
    return false;
  }
  if (gStrict) __atomic_store_n(&gNubIrq.faultPortCount, 0u, __ATOMIC_RELEASE);
  const StopResult st = xhciStop(gHal, x);
  note("xHCI stop: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
  if (!st.ok) return false;
  if (gNub) {
    note("usb-a2b nub terminated: Apple stop completed");
    OSSafeReleaseNULL(gNub);
  }
  OSSafeReleaseNULL(gAppleXhci);
  return true;
}

void appleStack(const Xhci &x, uint32_t seconds)
{
  appleUp();
  AppleWatch w;
  appleWatchBegin(x, w);
  const uint64_t end = gHostDeadline ? gHostDeadline : w.start + uint64_t(seconds) * 1000;
  while (nowMs() < end) {
    IOSleep(gArgs.period);
    appleTick(x, w);
  }
}

// Levels 5 and 6 after the survey: one host session; *line gets its one-line summary (the piano-usbhost-host property).
void hostSession(char *line, size_t size)
{
  const uint32_t session = gArgs.back;
  gHostDeadline = session ? nowMs() + uint64_t(session) * 1000 : 0;
  QmpSession qmp;
  bool usb2Lease = false;   // the UTMI fallback's own claim: a session never switches the PIPE without holding the lease word
  if (gArgs.qmpInit) {   // strictly opt-in: claim the lease word's USB3 route first (DP4 or another USB3 route refuses); a
    qmp.flipped = gpio61High();   // refused USB3 claim puts the session on the UTMI loan - which holds USB2HOST, or is refused
    if ((qmp.leased = piano_usbc_combo_lease.claimUsb3(qmp.flipped)))
      note("qmp: the lease word holds the USB3 route (%s)", qmp.flipped ? "flipped" : "normal");
    else if ((usb2Lease = piano_usbc_combo_lease.claimUsb2Host()))
      note("qmp: the lease word refuses USB3 (word %#x): the UTMI loan holds USB2HOST, no QMP bring-up", piano_usbc_combo_lease.word());
    else {
      note("qmp: the lease word refuses USB3 and USB2HOST (word %#x): the session is refused, the PIPE untouched",
           piano_usbc_combo_lease.word());
      snprintf(line, size, "switch not started (the lease word refuses the PIPE)");
      return;
    }
  }
  // The session's claims go back only when the session really ended (a held controller keeps its route for the boot guard;
  // the USB2HOST bit the same).
  const auto giveBack = [&](bool ended) {
    if (ended && qmp.leased) {
      piano_usbc_combo_lease.releaseUsb3(qmp.flipped);
      qmp.leased = false;
    }
    if (ended && usb2Lease) {
      piano_usbc_combo_lease.releaseUsb2Host();
      usb2Lease = false;
    }
  };
  SwitchResult sw;
  if (!hostSwitchLogged(sw)) {
    giveBack(true);
    snprintf(line, size, "switch FAILED (%s)", sw.why);
    if (gArgs.back && sw.stores) hostEnd(nullptr, sw, true);
    return;
  }
  if (qmp.leased) qmpUpLogged(qmp, qmp.flipped);
  if (qmp.leased && !qmpXhciAllowed(qmp.up)) {
    // Neither a locked PHY nor a verified UTMI unwind: no probe, no xHCI start (the session aborts; a programmed-but-unconfirmed
    // PHY still owes its teardown, and hostEndWithQmp holds the controller when that does not confirm either).
    stage(-20, "the QMP bring-up neither locked nor verified its UTMI unwind: no xHCI start");
    snprintf(line, size, "switch ok | qmp %s | held", qmp.up.fallback ? "unwound" : "refused");
    giveBack(gArgs.back != 0 && hostEndWithQmp(qmp, nullptr, sw, true));
    return;
  }
  if (gArgs.level == 5) {
    Probe pr;
    const bool ok = xhciProbe(pr);
    char ports[96] = "-";
    if (pr.running) {
      portsReport(pr, ports, sizeof ports);
      portWatch(pr, session);
    }
    const char *probe = ok ? "PASS" : pr.running ? "FAIL" : "not reached";
    const bool stopped = hostEndWithQmp(qmp, &pr, sw, gArgs.back != 0);
    giveBack(stopped && gArgs.back);
    const char *qmpField = gArgs.qmpInit ? (qmp.locked ? " | qmp ss" : " | qmp utmi") : "";
    snprintf(line, size, "switch ok | No-Op %s | ports %s | smmu %s | dma %s%s | %s", probe,
             ports, gArgs.smmu == 2 ? "identity" : gArgs.smmu ? "bypass" : "untouched", !gDma.va ? "none" : gDma.below4g ? "<4G" : ">4G",
             qmpField, !stopped ? "held" : gArgs.back ? "back to device" : "host kept");
    return;
  }
  const Xhci x = readCaps(gHal);
  if (!x.sane) {
    stage(-11, "the capability words are not an xHCI's");
    snprintf(line, size, "switch ok | xHCI capability words not sane");
    if (gArgs.back) giveBack(hostEndWithQmp(qmp, nullptr, sw, true));
    return;
  }
  const char *probe = "skipped";
  if (gArgs.probe) {
    Probe pr;
    probe = xhciProbe(pr) ? "PASS" : pr.running ? "FAIL" : "not reached";
    if (pr.x.sane) {
      const StopResult st = xhciStop(gHal, pr.x);
      note("xHCI stop before %s: halted and reset: USBSTS %08x: %s", gArgs.a2 ? "our subclass of Apple's driver" : "Apple's driver",
           st.usbsts, st.ok ? "ok" : st.why);
      if (!st.ok) {
        stage(-20, "probe stop unconfirmed: Apple start forbidden");
        snprintf(line, size, "switch ok | probe %s | held", probe);
        return;
      }
    }
  }
  appleStack(x, session);
  uint32_t vidPid = 0;
  const unsigned devices = usbDevices(&vidPid);
  const bool nubUp = gNub != nullptr, attached = gAppleXhci != nullptr;
  const char *irq = gNubIrq.polled ? "polled" : gNubIrq.line.up ? "SPI 133" : "-";
  bool returned = false;
  if (gArgs.back && appleDown(x)) returned = hostEndWithQmp(qmp, nullptr, sw, true);
  giveBack(returned);
  const char *qmpField = gArgs.qmpInit ? (qmp.locked ? " | qmp ss" : " | qmp utmi") : "";
  snprintf(line, size, "switch ok | probe %s | nub %s | %s %s | USB devices %u (last %04x:%04x) | interrupt %s%s | %s", probe,
           nubUp ? "up" : "none", controllerClass(), attached ? "attached" : "not attached", devices, vidPid >> 16,
           vidPid & 0xffff, irq, qmpField, returned ? "back to device" : gArgs.back ? "held" : "host kept");
}

// ------------------------------------------------------------------------------------- levels 3 and 4: the port manager (H3/H4)
// The DSP's view of the port: level 3 the port notifications only (owner 0x800c, which PianoPower enables and acknowledges and hands to
// watchers as port events, PianoAdspContract.h), level 4 also our UCSI client (UcsiClient.h) on owner 0x800b through PianoPower's
// USB-C relay (package/include/PianoUsbcContract.h). At each
// status the orientation line gpio61 is read (a TLMM load). The role decision, the power direction (do we source VBUS: the DSP's own
// OTG boost after PianoPower's board configuration) and the orientation with its witnesses are published as properties of this
// service and logged on every change. Event-driven: the thread sleeps without a timeout while nothing is in flight (no poll when
// nothing is attached); a command's completion, the reset's CCI polls and, during a host session, the port watch are the only timers.
// piano-usbhost-handoff=5|6 (default 6) lets the decision switch the controller (PortRole.h's RoleSwitch): host with our probe (5)
// or Apple's xHCI on the nub (6), PianoDwc3 released first and reclaimed after (UsbHandoff.h, piano-usb-handoff=1 on its side).

// The relay's and the port events' callbacks (PianoPower's thread): copied, then this thread is woken.
struct RelayMessage {
  uint32_t length;
  uint8_t kind;   // 0 UCSI, 1 port notification
  uint8_t data[PIANO_USBC_MAX_MESSAGE];
};
constexpr unsigned kRelayRing = 8;
struct RelayRx {
  IOSimpleLock *lock;
  RelayMessage ring[kRelayRing];
  unsigned head, count, dropped;
  volatile uint32_t ready, generation, stateMoves, ucsiActivity;
  bool shared;
  PanWitness pan;
};
RelayRx gRx;
pianoirq::Waiter gPortWake;

void rxPush(uint8_t kind, const uint8_t *data, uint32_t length, const PanWitness *pan = nullptr)
{
  if (!gRx.lock || length > PIANO_USBC_MAX_MESSAGE) return;
  IOSimpleLockLock(gRx.lock);
  if (pan) gRx.pan = *pan;
  if (kind == 0) __atomic_add_fetch(&gRx.ucsiActivity, 1u, __ATOMIC_RELEASE);
  if (gRx.count < kRelayRing) {
    RelayMessage &m = gRx.ring[(gRx.head + gRx.count) % kRelayRing];
    m.kind = kind;
    m.length = length;
    memcpy(m.data, data, length);
    gRx.count++;
  } else {
    gRx.dropped++;
  }
  IOSimpleLockUnlock(gRx.lock);
  gPortWake.kick();
}
bool rxPop(RelayMessage &out)
{
  IOSimpleLockLock(gRx.lock);
  const bool any = gRx.count != 0;
  if (any) {
    out = gRx.ring[gRx.head];
    gRx.head = (gRx.head + 1) % kRelayRing;
    gRx.count--;
  }
  IOSimpleLockUnlock(gRx.lock);
  return any;
}
void relayState(void *, int ready, uint32_t generation)
{
  __atomic_store_n(&gRx.generation, generation, __ATOMIC_RELEASE);
  __atomic_store_n(&gRx.ready, ready ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_add_fetch(&gRx.stateMoves, 1, __ATOMIC_ACQ_REL);
  gPortWake.kick();
}
void relayUcsi(void *, const uint8_t *data, uint32_t length) { rxPush(0, data, length); }
// PianoPower's port events (PianoAdspContract.h): each port notification as received (at most its first 32 bytes, the whole of it).
void portEvent(void *, const PianoPortEvent *e)
{
  const uint32_t kept = e->length < PIANO_PORT_EVENT_MAX ? e->length : PIANO_PORT_EVENT_MAX;
  if (kept < 13 || e->data[12] == 0) {   // the PAN witness is kept always: machdep.piano_usbc.strict is live
    uint32_t generation = __atomic_load_n(&gRx.generation, __ATOMIC_ACQUIRE);
    if (gRx.shared) {
      PianoUsbcObservation observed = {};
      piano_usbc_observation(&observed);
      generation = observed.generation;
    }
    const PanWitness pan = receivePan(e->data, e->length, generation, nowMs());
    rxPush(1, e->data, kept, &pan);
    return;
  }
  rxPush(1, e->data, kept);
}

bool liveStrictGate(bool fresh, PortWitnesses w, bool sinkHost, uint32_t generation, uint64_t panAfter,
                    HostRoute *route = nullptr, bool loanActive = false, bool *noPanAdmit = nullptr)
{
  // Sample GPIO and the latest PAN again after release, including frames received
  // while this thread waited for the gadget or while the log queue was full.
  const uint32_t gpio = load(tlmmIo(kGpioOrientation));
  w.gpioRead = gpio != ~0u;
  w.gpioHigh = (gpio & 1u) != 0;
  IOSimpleLockLock(gRx.lock);
  const PanWitness pan = gRx.pan;
  IOSimpleLockUnlock(gRx.lock);
  // The arbiter's plan: an epoch-committed PAN needs no receipt age, and the route carries the connector epoch. Without any PAN of
  // this generation the same plan can admit the host directly (the strict gate's no-PAN branch, machdep.piano_usbc.nopan).
  PianoUsbcPlan plan{};
  piano_usbc_plan(&plan);
  const bool committed = planCommitsPan(plan, pan, generation);
  return strictHostGate(fresh, w, sinkHost, pan, generation, nowMs(), panAfter, route, loanActive, committed,
                        plan.version == PIANO_USBC_PLAN_VERSION ? plan.epoch : 0, gSw.nopan, &plan, noPanAdmit);
}

// The port-manager pass's view of the live switches. Structural limits stay: host needs a booted hand-off, source the boot reverse-VBUS
// arm (PianoPower's gate), and strict stays on while a source permit can be requested (the boot rule of the real loan).
void readSwitches()
{
  PianoUsbcPolicy p{};
  piano_usbc_policy(&p);
  using pianousbc::policyGet;
  LiveSwitches n;
  n.host = gArgs.handoff ? unsigned(policyGet(p, PIANO_USBC_SW_HOST, 1)) : 0;
  const int32_t back = policyGet(p, PIANO_USBC_SW_HOST_DEADLINE_S, int32_t(gArgs.back));
  n.back = gArgs.back ? uint32_t(back < 1 ? 1 : back > 3600 ? 3600 : back) : 0;
  n.sinkHost = policyGet(p, PIANO_USBC_SW_SINKHOST, gArgs.sinkHost) != 0;
  n.repeater = policyGet(p, PIANO_USBC_SW_REPEATER, gArgs.repeater) != 0;
  n.source = gArgs.sourcePermit && policyGet(p, PIANO_USBC_SW_SOURCE, 1) != 0;
  n.strict = policyGet(p, PIANO_USBC_SW_STRICT, gArgs.strictGate) != 0 || n.source;
  n.nopan = policyGet(p, PIANO_USBC_SW_NOPAN, gArgs.nopan ? 1 : 0) != 0;
  n.expired = p.expired != 0;
  n.serial = p.serial;
  // One line per effective change (a renewal alone bumps the serial and is not logged).
  static bool logged;
  if (!logged || n.host != gSw.host || n.strict != gSw.strict || n.sinkHost != gSw.sinkHost || n.source != gSw.source ||
      n.repeater != gSw.repeater || n.back != gSw.back || n.nopan != gSw.nopan || n.expired != gSw.expired)
    note("usbc live: host %u deadline-s %u strict %u sinkhost %u repeater %u source %u nopan %u%s (policy serial %u) [PianoUsbcLiveV1]", n.host,
         n.back, n.strict, n.sinkHost, n.repeater, n.source, n.nopan, n.expired ? " DEAD-MAN EXPIRED" : "", n.serial);
  logged = true;
  gSw = n;
  gStrict = n.strict;
}

// Sleeps until woken or the deadline (ms since boot; 0: no timeout at all).
void portWait(uint32_t seen, uint64_t deadline)
{
  if (deadline) {
    const uint64_t now = nowMs();
    gPortWake.wait(seen, deadline > now ? uint32_t(deadline - now < 600000 ? deadline - now : 600000) : 1);
    return;
  }
  assert_wait((event_t)(uintptr_t)&gPortWake.gen, THREAD_UNINT);
  if (gPortWake.now() != seen) clear_wait(current_thread(), THREAD_AWAKENED);
  else thread_block(THREAD_CONTINUE_NULL);
}

// ---- PianoDwc3 (UsbHandoff.h)
IOService *gDwc3;
// The ask's answer: PianoDwc3's state (kHoOff when it is not there or the switch is off on its side).
void dwc3Find()
{
  if (!gDwc3) {
    if (OSDictionary *match = IOService::serviceMatching("PianoDwc3")) {
      gDwc3 = IOService::copyMatchingService(match);
      match->release();
    }
  }
}
uint32_t dwc3Ask(uint32_t ask, uint32_t waitMs)
{
  dwc3Find();
  if (!gDwc3) return pianousb::kHoOff;
  uint32_t state = pianousb::kHoOff;
  const IOReturn r = gDwc3->callPlatformFunction(pianousb::kHandoffFunction, false, reinterpret_cast<void *>(uintptr_t(ask)), &state,
                                                 reinterpret_cast<void *>(uintptr_t(waitMs)), nullptr);
  return r == kIOReturnSuccess ? state : uint32_t(pianousb::kHoOff);
}

bool sharedDomain(bool baseline)
{
  dwc3Find();
  pianousb::DomainInfo info;
  const bool ok = gDwc3 && gDwc3->callPlatformFunction(pianousb::kDomainFunction, false, &info, nullptr, nullptr, nullptr) == kIOReturnSuccess;
  note("usb-a2b borrower domain %s bank %u ASID %u CDC %u net %u baseline-required %u", ok ? "ready" : "NOT ready",
       info.bank, info.asid, info.configured, info.net, baseline);
  note("usb-a2b domain fault raw %08x fault_bits %08x", info.fsr, info.fsr & kFsrFaults);
  return loanDomainReady(ok, baseline, info.configured, info.net);
}

bool loanDmaReady()
{
  using namespace pianohw;
  if (gArgs.smmu == 2) return sharedDomain(false);
  if (!gArgs.smmu) return true;
  if (!mapRegion(gSmmu, kSmmu, kSmmuBytes)) return false;
  const auto p = pianousb::planSmmuStream(kUsbStream, kSmmuBytes, smmuRd);
  return !p.error && p.keep;
}

volatile uint32_t gLoanRequest;
uint64_t gLoanRequestAt;
int loanSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int value = int(__atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &value, 0, req);
  if (err || !req->newptr) return err;
  if (value != 1 || gArgs.handoff != 6 || !gArgs.back || !gArgs.testLoan) return EINVAL;
  __atomic_store_n(&gLoanRequestAt, nowMs() + 2000, __ATOMIC_RELEASE);
  uint32_t expected = 0;
  if (!__atomic_compare_exchange_n(&gLoanRequest, &expected, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
  gPortWake.kick();
  return 0;
}
struct sysctl_oid gLoanOid;
void registerLoanSysctl()
{
  gLoanOid.oid_parent = &sysctl__kern_children;
  gLoanOid.oid_number = OID_AUTO;
  gLoanOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gLoanOid.oid_name = "piano_usbhost_loan";
  gLoanOid.oid_handler = loanSysctl;
  gLoanOid.oid_fmt = "I";
  gLoanOid.oid_descr = "Request one bounded USB diagnostic loan";
  gLoanOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gLoanOid);
}
uint64_t gReleaseState; // loan session in the high bits, release request in bit 0
struct sysctl_oid gReleaseOid;
int releaseSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
  uint64_t session = __atomic_load_n(&gReleaseState, __ATOMIC_ACQUIRE);
  int value = int(session & 1u);
  const int error = sysctl_handle_int(oid, &value, 0, req);
  if (error || !req->newptr) return error;
  if (value != 1) return EINVAL;
  if (!session || !__atomic_compare_exchange_n(&gReleaseState, &session, session | 1u, false,
                                               __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return EBUSY;
  gPortWake.kick();
  return 0;
}
void registerReleaseSysctl()
{
  gReleaseOid.oid_parent = &sysctl__kern_children;
  gReleaseOid.oid_number = OID_AUTO;
  gReleaseOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gReleaseOid.oid_name = "piano_usbhost_release";
  gReleaseOid.oid_handler = releaseSysctl;
  gReleaseOid.oid_fmt = "I";
  gReleaseOid.oid_descr = "Release the USB host loan after ejecting its media";
  gReleaseOid.oid_version = SYSCTL_OID_VERSION;
  sysctl_register_oid(&gReleaseOid);
}

bool loanMediaPresent()
{
  if (!gNub) return false;
  auto *children = IORegistryIterator::iterateOver(gNub, gIOServicePlane, kIORegistryIterateRecursively);
  if (!children) return true;
  bool busy = false;
  while (auto *child = children->getNextObject()) {
    IOService *media = OSDynamicCast(IOService, child);
    // A published disk can be opened after isOpen() and before IOKit starts
    // termination. Ejection removes its media before the voluntary handoff.
    if (media && media->metaCast("IOMedia") && (!media->isInactive() || media->isOpen())) {
      busy = true;
      break;
    }
  }
  busy |= !children->isValid();
  children->release();
  return busy;
}

IOReturn hostSleepInterest(void *, void *, UInt32 message, IOService *, void *argument, vm_size_t)
{
  if (message == kIOMessageSystemWillRestart || message == kIOMessageSystemWillPowerOff) piano_halt_stage(PH_USBHOST);
  if (message == kIOMessageSystemWillSleep) {
    __atomic_store_n(&gSleepRequested, true, __ATOMIC_SEQ_CST);
    if (argument && __atomic_load_n(&gSleepWork, __ATOMIC_SEQ_CST)) {
      auto *notice = static_cast<IOPowerStateChangeNotification *>(argument);
      notice->returnValue = 15 * 1000 * 1000;
      __atomic_store_n(&gSleepRef, reinterpret_cast<uintptr_t>(notice->powerRef), __ATOMIC_RELEASE);
    }
    gPortWake.kick();
  } else if (message == kIOMessageSystemHasPoweredOn || message == kIOMessageSystemWillNotSleep) {
    __atomic_store_n(&gSleepRequested, false, __ATOMIC_RELEASE);
    gPortWake.kick();
  }
  return kIOReturnSuccess;
}

void acknowledgeHostSleep(bool unsafe)
{
  __atomic_store_n(&gSleepUnsafe, unsafe, __ATOMIC_RELEASE);
  if (uintptr_t ref = __atomic_exchange_n(&gSleepRef, uintptr_t(0), __ATOMIC_ACQ_REL))
    acknowledgeSleepWakeNotification(reinterpret_cast<void *>(ref));
}

struct SourceLease {
  uint32_t ticket = 0, nextTicket = 0, generation = 0;
  uint64_t until = 0, renewedUntil = 0;
  bool begin(uint32_t owner, uint64_t now)
  {
    ticket = ++nextTicket;
    generation = owner;
    renewedUntil = 0;
    until = now + 10000;  // admission budget, before releasing DWC3
    if (renew(now)) return true;
    ticket = 0;
    return false;
  }
  bool renew(uint64_t now)
  {
    if (renewedUntil > now + 7000) return true;
    if (!piano_usbc_source_request(generation, ticket, now + 8000)) return false;
    renewedUntil = now + 8000;
    return true;
  }
  bool check()
  {
    if (!ticket) return true;
    PianoUsbcObservation observed = {};
    piano_usbc_observation(&observed);
    const uint64_t now = nowMs();
    if (valid(observed, now) && renew(now)) return true;
    revoke();
    return false;
  }
  bool valid(const PianoUsbcObservation &observed, uint64_t now) const
  {
    return generation == observed.generation && piano_usbc_source_valid(&observed, ticket, now);
  }
  void revoke() const
  {
    if (ticket) piano_usbc_source_request(generation, ticket, 0);
  }
  bool retire()
  {
    if (!ticket) return true;
    revoke();
    const uint64_t end = nowMs() + 2000;
    do {
      PianoUsbcObservation observed = {};
      piano_usbc_observation(&observed);
      if (observed.source_retired == ticket) {
        ticket = 0;
        return true;
      }
      IOSleep(20);
    } while (nowMs() < end);
    return false;
  }
};

ControllerLoan gLoan;
bool gReturnSafe = true;
const char *gLoanFailure = "none";

void loanFailure(const char *step)
{
  gLoanFailure = step;
  note("usb-a2d loan FAIL step=%s stage=%d now-ms=%llu deadline-ms=%llu [PianoUsbLoanA2d]", step,
       piano_usbhost_stage, (unsigned long long)nowMs(), (unsigned long long)gLoan.deadline);
}

// ---- the live host session (the switch's "host")
struct LiveHost {
  bool active = false;
  SwitchResult sw;
  Probe pr;
  Xhci x;
  AppleWatch apple;
  uint64_t nextPoll = 0, start = 0;
  uint32_t last[16] = {};
  unsigned changes = 0, sessions = 0;
  Eusb2Repeater repeater;
  RepeaterSpmi repeaterBus;
  bool repeaterArmed = false;   // machdep.piano_usbc.repeater as the loan began (its exit restores what its entry forced)
  QmpSession qmp;               // the opt-in SuperSpeed bring-up (piano-usbhost-qmp-init=1; empty otherwise)
};
LiveHost gLive;

bool liveRestoreRepeater(LiveHost &h)
{
  if (!h.repeaterArmed) return true;
  if (!h.repeater.restore(h.repeaterBus)) {
    note("eUSB2 repeater: pre-loan clock force unconfirmed; device reclaim forbidden");
    return false;
  }
  h.repeaterBus.close();
  return true;
}

bool liveHostEnd(LiveHost &h, Probe *pr = nullptr)
{
  return hostEndWithQmp(h.qmp, pr, h.sw, true) && liveRestoreRepeater(h);
}

// Host mode now (the switch, then our probe or Apple's xHCI). False: it did not work and the core is back in device mode.
// orientation: the loan route's Type-C witness (1 normal, 2 reverse, 0 unknown): a SuperSpeed loan brings the QMP USB3 PHY up
// with it (piano-usbhost-qmp-init=1); anything else is the plain UTMI loan, byte-identical to before.
bool liveUp(LiveHost &h, SourceLease &source, unsigned orientation = 0)
{
  h.sessions++;
  gReturnSafe = true;
  if (hostSleeping() || !gLoan.deadline || nowMs() >= gLoan.deadline) { loanFailure("loan-deadline"); return false; }
  if (!loanDmaReady()) { loanFailure("shared-domain"); return false; }
  if (gArgs.handoff == 6) {
    if (!controllerClassPresent()) { loanFailure("apple-class"); return false; }
  }
  note("hand-off: host session %u: %s", h.sessions, gArgs.handoff == 6 ? "the switch, then Apple's xHCI on the nub" : "the switch, then our xHCI probe");
  gHostDeadline = gLoan.deadline;
  h.repeaterArmed = gSw.repeater;
  if (h.repeaterArmed && (!h.repeaterBus.open() || !h.repeater.enter(true, h.repeaterBus))) {
    loanFailure("repeater-host-force");
    gReturnSafe = liveRestoreRepeater(h);
    return false;
  }
  if (!hostSwitchLogged(h.sw)) {
    loanFailure("dwc3-role-switch");
    gReturnSafe = h.sw.stores ? liveHostEnd(h) : liveRestoreRepeater(h);
    return false;
  }
  if (orientation && gArgs.qmpInit) {
    // The SuperSpeed loan: the PHY brought up on the loan route's orientation. The xHCI starts only on a locked PHY or a
    // verified UTMI unwind (a failed ready poll that really read back on UTMI): anything else aborts the session here -
    // a programmed-but-unconfirmed PHY must not run a probe, and it still owes its teardown (liveHostEnd runs it; when the
    // teardown does not confirm either, the controller is held for its boot guard).
    h.qmp.locked = qmpUpLogged(h.qmp, orientation == 2);
    if (!qmpXhciAllowed(h.qmp.up)) {
      loanFailure("qmp-bring-up");
      gReturnSafe = liveHostEnd(h);
      return false;
    }
  }
  if (gArgs.handoff == 6) {
    h.x = readHostCaps();
    if (!h.x.sane) {
      stage(-11, "the capability words are not an xHCI's");
      loanFailure("xhci-capabilities");
      gReturnSafe = liveHostEnd(h);
      return false;
    }
    if (gArgs.probe) {
      Probe pr;
      const bool ok = xhciProbe(pr);
      if (pr.x.sane) {
        const StopResult st = xhciStop(gHal, pr.x);
        note("xHCI stop before Apple's driver: halted and reset: USBSTS %08x: %s", st.usbsts, st.ok ? "ok" : st.why);
        if (!st.ok) { loanFailure("h5-stop"); gReturnSafe = false; return false; }
      }
      if (!ok) {
        loanFailure("h5-probe");
        gReturnSafe = liveHostEnd(h);
        return false;
      }
    }
    gNubIrq.clockPage = pageVa(pianohw::kGcc + pianohw::kGccUsb30Gdsc);
    if (!gNubIrq.clockPage || (gStrict && !watchAppleOvercurrent(h.x))) {
      loanFailure("xhci-overcurrent-watch");
      gReturnSafe = liveHostEnd(h);
      return false;
    }
    if (hostSleeping() || !source.check()) {
      loanFailure("source-or-sleep-before-apple");
      gReturnSafe = liveHostEnd(h);
      return false;
    }
    const int started = nowMs() >= gLoan.deadline ? 0 : appleUpBounded(gLoan.deadline,
        [](void *lease) { return static_cast<SourceLease *>(lease)->check(); }, &source);
    if (started != 1) {
      loanFailure(started < 0 ? "apple-start-unconfirmed" : "apple-start");
      source.revoke();
      if (started < 0) { gReturnSafe = false; note("usb-a2b Apple start unconfirmed; held for boot guard"); }
      else gReturnSafe = appleDown(h.x) && liveHostEnd(h);
      return false;
    }
    const XhciAt at = xhciAt(h.x);
    const uint64_t readyEnd = nowMs() + 1000;
    while ((gHal.rd(at.op + kOpUsbSts) & kUsbStsHalted) && nowMs() < readyEnd && nowMs() < gLoan.deadline) IOSleep(10);
    bool portsPowered = h.x.maxPorts != 0;
    for (unsigned i = 1; i <= h.x.maxPorts; ++i) {
      const uint32_t port = gHal.rd(portscAt(h.x, i));
      portsPowered &= !h.x.ppc || (port & kPortPp);
      portLine(h.x, i, port, "Apple root port:");
    }
    const uint32_t cmd = gHal.rd(at.op + kOpUsbCmd), sts = gHal.rd(at.op + kOpUsbSts);
    const char *notReady = hostSleeping() || !source.check() ? "source-or-sleep-after-apple" :
                          (sts & (kUsbStsHce | kUsbStsHse | kUsbStsCnr)) ? "apple-usbsts" :
                          !(cmd & kUsbCmdRun) ? "apple-run" : (sts & kUsbStsHalted) ? "apple-halted" :
                          !portsPowered ? "apple-root-power" : nowMs() >= gLoan.deadline ? "apple-ready-deadline" : nullptr;
    if (notReady) {
      note("usb-a2d Apple ready USBCMD %08x USBSTS %08x ports %u PPC %u powered %u", cmd, sts, h.x.maxPorts, h.x.ppc, portsPowered);
      loanFailure(notReady);
      source.revoke();
      gReturnSafe = appleDown(h.x) && liveHostEnd(h);
      return false;
    }
    const AppleDmaReadback dma = appleDmaReadback(gHal, h.x);
    const char *dmaFailure = dma.failure(h.x);
    note("usb-a2d Apple DMA readable-covered %u DCBAAP %#llx ERSTBA %#llx ERDP %#llx CRCR-raw %#llx (pointer read-as-zero; not an address) [PianoUsbDmaReadbackA2d]",
         !dmaFailure, (unsigned long long)dma.dcbaap, (unsigned long long)dma.erstba, (unsigned long long)dma.erdp, (unsigned long long)dma.crcr);
    if (dmaFailure) {
      loanFailure(dmaFailure);
      source.revoke();
      gReturnSafe = appleDown(h.x) && liveHostEnd(h);
      return false;
    }
    appleWatchBegin(h.x, h.apple);
  } else {
    h.pr = Probe();
    if (!xhciProbe(h.pr)) {
      loanFailure("h5-probe");
      gReturnSafe = liveHostEnd(h, &h.pr);
      return false;
    }
    char ports[96];
    portsReport(h.pr, ports, sizeof ports);
    note("hand-off: host ports %s", ports);
    h.x = h.pr.x;
    const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
    for (unsigned i = 1; i <= count; ++i) h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
  }
  h.active = true;
  gLoan.started();
  note("usb-a2b loan HOST deadline-ms %llu root-port-up", (unsigned long long)gLoan.deadline);
  h.start = nowMs();
  h.nextPoll = h.start + gArgs.period;
  h.changes = 0;
  return true;
}

// One pass of the host session's watch (every piano-usbhost-period ms while it lasts): our probe's ports (a line per change, a new
// USB 2 connection reset with piano-usbhost-reset=1), or one sample of Apple's xHCI.
void livePoll(LiveHost &h)
{
  if (gArgs.handoff == 6) {
    appleTick(h.x, h.apple);
    return;
  }
  uint32_t ports = 0;
  drainEvents(gHal, h.pr.x, h.pr.rings, &ports);
  const unsigned count = h.x.maxPorts < 16 ? h.x.maxPorts : 16;
  for (unsigned i = 1; i <= count; ++i) {
    const uint32_t v = gHal.rd(portscAt(h.x, i));
    if ((v & ~kPortChangeBits) == h.last[i - 1] && !(v & kPortChangeBits)) continue;
    const uint64_t at = nowMs() - h.start;
    char what[32];
    snprintf(what, sizeof what, "+%llu.%01llu s:", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100));
    if ((v & ~kPortChangeBits) != h.last[i - 1]) {
      ++h.changes;
      portLine(h.x, i, v, what);
    }
    h.last[i - 1] = v & ~kPortChangeBits;
    if ((v & kPortCcs) && !(v & kPortPed) && (v & kPortCsc) && gArgs.reset && portMajor(h.x, i) == 2) {
      const PortResetResult r = portReset(gHal, h.x, i);
      note("port %u: reset: PORTSC %08x -> %08x in %u ms: %s%s", i, r.before, r.after, r.waitedMs, r.ok ? "enabled, " : r.why,
           r.ok ? speedName(portSpeed(r.after)) : "");
      h.last[i - 1] = gHal.rd(portscAt(h.x, i)) & ~kPortChangeBits;
    } else {
      portAck(gHal, h.x, i, v);
    }
  }
}

// Device mode again: the controller halted and reset, the core back in the device role (each glue store behind its clock gate).
bool liveDown(LiveHost &h, SourceLease &source, bool force, bool &deferred)
{
  if (!h.active) return true;
  note("hand-off: host session %u ends after %llu s (%u port changes): back to device mode", h.sessions,
       (unsigned long long)((nowMs() - h.start) / 1000), h.changes);
  if (gArgs.handoff == 6) {
    const auto checkSource = [](void *lease) {
      auto &active = *static_cast<SourceLease *>(lease);
      if (!gHal.glueClocked() || __atomic_load_n(&gNubIrq.overcurrent, __ATOMIC_ACQUIRE)) active.revoke();
      else active.check();
    };
    gReturnSafe = appleDown(h.x, force, &deferred, !force && source.ticket ? +checkSource : nullptr, &source) && liveHostEnd(h);
  } else {
    gReturnSafe = liveHostEnd(h, &h.pr);
  }
  h.active = deferred;
  return gReturnSafe;
}

// ---- the published view
const char *orientationWord(unsigned o) { return o == 1 ? "normal" : o == 2 ? "reverse" : "-"; }

void publishPort(IOService *self, const pianoucsi::Client &c, bool ucsiOn, bool shared, const PortWitnesses &w, const PortView &v,
                 const RoleSwitch &rs, char *line, size_t size)
{
  using namespace pianoucsi;
  char ucsi[200];
  if (!ucsiOn) snprintf(ucsi, sizeof ucsi, "off (level 3: port notifications only)");
  else if (shared)
    snprintf(ucsi, sizeof ucsi, "PianoPower read-only: %s [PianoUsbUcsiSharedA2c]", w.ucsiReady ? "fresh" : "waiting/stale");
  else if (c.phase == Phase::ready)
    snprintf(ucsi, sizeof ucsi, "ready: UCSI %x.%02x (%u-byte mailbox), %u connector(s), PD %x.%x, features %#x, notifications %#llx",
             c.version >> 8, c.version & 0xff, c.answerBytes, c.cap.connectors, c.cap.pdVersion >> 8, (c.cap.pdVersion >> 4) & 0xf,
             c.cap.features, (unsigned long long)c.enabled);
  else if (c.phase == Phase::failed)
    snprintf(ucsi, sizeof ucsi, "failed at %s: %s (CCI %#x, attempt %u of %u)", stepName(c.failedStep), c.failure, c.failedCci, c.attempts,
             kAttempts);
  else if (c.phase == Phase::init)
    snprintf(ucsi, sizeof ucsi, "starting (%s)", stepName(c.currentStep()));
  else
    snprintf(ucsi, sizeof ucsi, "waiting for PianoPower's DSP channel (piano-power=2, charger_pd up, the board configuration through)");
  self->setProperty("piano-usbhost-ucsi", ucsi);
  char port[220];
  if (!v.known) snprintf(port, sizeof port, "unknown (no witness yet)");
  else if (!v.connected) snprintf(port, sizeof port, "nothing attached");
  else
    snprintf(port, sizeof port, "%s%s%s, %s, %s", w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "a partner",
             w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagUsb) ? " (USB)" : "", w.ucsiReady && (w.ucsi.partnerFlags & kPartnerFlagAltMode) ? " (alt mode)" : "",
             v.vbus == 1 ? "we source VBUS" : v.vbus == 0 ? "we sink" : "power direction unknown",
             w.ucsiReady ? powerModeName(w.ucsi.powerMode) : w.panSeen ? muxName(w.pan.mux) : "-");
  self->setProperty("piano-usbhost-port", port);
  char orient[160];
  snprintf(orient, sizeof orient, "%s (UCSI %s, port notification %s, gpio61 %s, PMIC %s)%s", orientationWord(v.orientation),
           !w.ucsiReady ? "-" : w.ucsiVersion >= kV2_0 ? orientationWord(v.ucsiO) : "- (1.x)", orientationWord(v.panO),
           orientationWord(v.gpioO), orientationWord(v.pmicO), v.orientationKnown && !v.agree ? ": the witnesses DISAGREE" : "");
  self->setProperty("piano-usbhost-orientation", orient);
  self->setProperty("piano-usbhost-role", roleName(v.role.role));
  self->setProperty("piano-usbhost-role-why", v.role.why);
  self->setProperty("piano-usbhost-vbus", v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-");
  char hand[120];
  if (!rs.enabled)
    snprintf(hand, sizeof hand, "off (piano-usbhost-handoff=0)%s", v.role.role == Role::host ? ": would switch to host" : "");
  else
    snprintf(hand, sizeof hand, "%s: controller %s, %u to host, %u to device, %u failed", gArgs.handoff == 6 ? "Apple's xHCI" : "our probe",
             roleName(rs.current), rs.toHost, rs.toDevice, rs.failures);
  self->setProperty("piano-usbhost-handoff", hand);
  snprintf(line, size, "ucsi %s | port %s | orientation %s%s | vbus %s | role %s | hand-off %s",
           !ucsiOn ? "off" : shared ? (w.ucsiReady ? "shared fresh" : "shared waiting/stale") : c.phase == Phase::ready ? "ready" : c.phase == Phase::failed ? "failed" : c.phase == Phase::init ? "starting" : "waiting",
           !v.known ? "?" : !v.connected ? "empty" : w.ucsiReady ? partnerTypeName(w.ucsi.partnerType) : "connected",
           orientationWord(v.orientation), v.orientationKnown && !v.agree ? " (DISAGREE)" : "",
           v.vbus == 1 ? "source" : v.vbus == 0 ? "sink" : "-", roleName(v.role.role), !rs.enabled ? "off" : roleName(rs.current));
  self->setProperty("piano-usbhost-summary", line);
}

void logUcsiEvents(const pianoucsi::Client &c, uint32_t e)
{
  using namespace pianoucsi;
  if (e & kEvReady)
    note("ucsi: ready: UCSI %x.%02x, %u-byte mailbox, %u connector(s) (attributes %#x, features %#x, %u alternate modes, BC %x.%02x, PD "
         "%x.%02x, Type-C %x.%02x); connector 1 capability %#x (%s%s%s%s%s); notifications %#llx; %u commands, completions %u notified "
         "%u polled, %u busy",
         c.version >> 8, c.version & 0xff, c.answerBytes, c.cap.connectors, c.cap.attributes, c.cap.features, c.cap.altModes,
         c.cap.bcVersion >> 8, c.cap.bcVersion & 0xff, c.cap.pdVersion >> 8, c.cap.pdVersion & 0xff, c.cap.typecVersion >> 8,
         c.cap.typecVersion & 0xff, c.concap.bits, (c.concap.bits & kOpDrp) ? "DRP" : (c.concap.bits & kOpDfp) ? "DFP" : (c.concap.bits & kOpUfp) ? "UFP" : "?",
         (c.concap.bits & kOpUsb3) ? ", USB3" : "", (c.concap.bits & kOpAltMode) ? ", alt modes" : "", (c.concap.bits & kCapProvider) ? ", provider" : "",
         (c.concap.bits & kCapSwapToDfp) ? ", swaps to DFP" : "", (unsigned long long)c.enabled, c.count.commands, c.count.byNotify,
         c.count.byPoll, c.count.busy);
  if ((e & kEvStatus) && c.status.valid) {
    const ConnectorStatus &s = c.status;
    note("ucsi: connector 1 status %02x%02x%02x%02x %02x%02x%02x%02x %02x: %s%s, partner %s (flags %#x), %s, power mode %s, changes %#x, "
         "RDO %#x, battery charging %u%s",
         s.raw[3], s.raw[2], s.raw[1], s.raw[0], s.raw[7], s.raw[6], s.raw[5], s.raw[4], s.raw[8], s.connected ? "connected" : "nothing attached",
         s.orientation >= 0 ? (s.orientation ? ", reverse" : ", normal") : "", partnerTypeName(s.partnerType), s.partnerFlags,
         s.connected ? (s.provider ? "we are the provider (we source VBUS)" : "we are the consumer (we sink)") : "-", powerModeName(s.powerMode),
         s.change, s.rdo, s.battery, c.count.changes ? "" : " (the init's)");
  }
  if (e & kEvFailed)
    note("ucsi: FAILED at %s: %s (CCI %#x; attempt %u of %u%s; %u reads, %u writes, %u notifications, %u timeouts)", stepName(c.failedStep),
         c.failure, c.failedCci, c.attempts, kAttempts, c.phase == Phase::failed && c.attempts < kAttempts ? ", again in 10 s" : "",
         c.count.reads, c.count.writes, c.count.notifies, c.count.timeouts);
  if (e & kEvGaveUp) note("ucsi: no attempt left for this DSP generation: the client waits for the next one (nothing polls)");
  if (e & kEvError)
    note("ucsi: %s ended with %s%s%s", commandName(c.lastErrorCommand), c.lastError ? "ERROR: " : "NOT SUPPORTED or ERROR",
         c.lastError ? errorName(c.lastError) : "", c.lastError ? "" : " (no error status)");
  if (e & kEvUserDone)
    note("ucsi: %s (piano-usbhost-uor): %s", commandName(c.userCommand),
         c.userResult == 0 ? "done" : c.userResult == 1 ? "rejected (error)" : c.userResult == 2 ? "not supported" : "no answer");
  if (e & kEvBogus) note("ucsi: a change reported for a connector other than our port (CCI %#x): ignored", c.cci);
  if (e & kEvStorm) note("ucsi: more than %u connector changes in %u s: not followed until the next notification", kStormChanges, kStormWindowMs / 1000);
}

// Levels 3 and 4: runs for the rest of the boot.
void portManager(IOService *self)
{
  using namespace pianoucsi;
  const bool ucsiOn = gArgs.level == 4;
  const bool shared = ucsiOn && bootArg("piano-power", pianoboot::kDefaultPowerLevel) >= 2 &&
      (bootArg("piano-power-policy", 1) || bootArg("piano-power-b4pd", 0));
  const bool testLoan = gArgs.testLoan;
  const bool realAppleLoan = gArgs.handoff == 6 && !testLoan;
  stage(40, ucsiOn ? "port manager: the UCSI client over PianoPower's USB-C relay, the port notifications from its port events"
                   : "port manager: the port notifications from PianoPower's port events (no UCSI command)");
  gRx.lock = IOSimpleLockAlloc();
  gRx.shared = shared;
  static const PianoUsbcClient client = {relayState, relayUcsi};
  // With charging policy, PianoPower is the ONLY command owner. Do not
  // attach a second client, even while its first snapshot is still pending.
  const int attached = !gRx.lock ? -2 : shared ? 0 : piano_usbc_attach(&client, nullptr);
  if (attached) {
    stage(-40, attached == -1 ? "the USB-C relay has another client" : "the USB-C relay refused the client");
    return;
  }
  static const PianoPortClient portClient = {portEvent};
  const int portSlot = piano_port_events(&portClient, nullptr);
  note("port: attached to PianoPower's USB-C relay (%s) and its port events (%s, %u seen before); the role switch %s",
       shared ? "read-only connector snapshots; PianoPower owns UCSI [PianoUsbUcsiSharedA2c]" : ucsiOn ? "the UCSI owner 0x800b" : "the ready state only: level 3 sends no UCSI command",
       portSlot >= 0 ? "slot taken" : "NO SLOT: no port notification will be seen", piano_port_seen(),
       gArgs.handoff ? (gArgs.handoff == 6 ? "is ON: host with Apple's xHCI on the nub (piano-usbhost-handoff=6)" : "is ON: host with our probe (piano-usbhost-handoff=5)")
                     : "is off (piano-usbhost-handoff=0: the decision is published, nothing is switched)");
  RoleSwitch rs;
  readSwitches();
  rs.enabled = gArgs.handoff != 0 && gSw.host != 0;
  rs.debounceMs = gArgs.debounce;
  // Only this boot-lifetime worker consumes the mailbox.
  static Client c;
  static RelayMessage msg;
  PortWitnesses w;
  PortView v;
  bool ready = false, uorSent = false;
  int lastGateWhy = 0;
  bool lastSettleWait = false;
  uint32_t generation = 0, moves = 0, panLogged = 0;
  uint8_t lastPan[3] = {0xff, 0xff, 0xff};
  char line[400], lastLine[400] = "";
  if (realAppleLoan) registerReleaseSysctl();
  if (gArgs.handoff == 6) {
    // Resolve the real library closure while CDC still runs. A missing class
    // must never consume a controller loan or erase its own failure evidence.
    if (!controllerClassPresent()) { stage(-40, "A2 class unavailable before release"); return; }
    if (testLoan) {
      registerLoanSysctl();
      note("usb-host2: real loan OFF (piano-usbhost-test-loan=1: diagnostic sysctl only); piano-usbhost-back=%u s; "
           "piano-usbhost-sinkhost=%u; no VBUS write [PianoUsbHost2V1]", gArgs.back, gArgs.sinkHost);
    } else {
      note(kRealLoanArmedFormat, gArgs.back, gArgs.sinkHost);
    }
  }
  PianoUsbcObservation previous = {};
  HostRoute loanRoute;
  QmpLoanLease lease;              // this worker's claim on the lease word: the USB2HOST bit (PIPE=UTMI locked) or, with
                                   // piano-usbhost-qmp-init=1, the USB3 route (the SuperSpeed PIPE, orientation recorded at
                                   // claim time; a refused release keeps the claim for the next pass)
  bool usb3ReleaseStuck = false;   // the release is refused while a DP claim pins the route: noted once, retried every pass
  uint32_t reportedHost = ~0u;
  uint64_t reportedEpoch = ~0ull;
  SourceLease source;
  bool slept = false;
  uint64_t panAfter = 0, wakeAt = 0;
  if (shared && gArgs.uor) note("ucsi: SET_UOR disabled: PianoPower owns the mailbox");
  stage(41, "port manager: running (event-driven)");
  bool first = true;   // the properties from the start ("waiting for PianoPower's DSP channel")
  for (;;) {
    const uint32_t seen = gPortWake.now();
    const uint64_t now = nowMs();
    const bool sleeping = hostSleeping();
    readSwitches();
    rs.enabled = gArgs.handoff != 0 && gSw.host != 0;
    PianoUsbcPlan plan{};
    piano_usbc_plan(&plan);
    const uint64_t planEpoch = plan.version == PIANO_USBC_PLAN_VERSION ? plan.epoch : 0;
    if (sleeping && slept) {
      // The priority notification was acknowledged. Wait for the full power-on
      // notification before accessing the controller or refreshing a role.
      acknowledgeHostSleep(gLoan.phase == LoanPhase::held || gLive.active);
      portWait(seen, 0);
      continue;
    }
    if (!sleeping && slept) {
      slept = false;
      __atomic_store_n(&gSleepUnsafe, false, __ATOMIC_RELEASE);
      if (!gLive.active) wakeAt = panAfter = now;
      if (gLoan.phase == LoanPhase::parked) {
        const auto reclaim = gSw.strict ? pianousb::kAskReclaimFault : pianousb::kAskReclaim;
        const bool reclaimed = dwc3Ask(reclaim, 5000) == pianousb::kHoDevice;
        gLoan.returned(true, true, reclaimed);
        note("USB host wake: %s", reclaimed ? "PianoDwc3 reclaimed" : "controller held");
      }
    }
    const uint32_t ucsiActivity = gSw.strict ? __atomic_load_n(&gRx.ucsiActivity, __ATOMIC_ACQUIRE) : 0;
    bool viewDirty = first;
    first = false;
    // The relay's ready flag: start over on every new generation (the PPM is back on its defaults).
    const uint32_t m = __atomic_load_n(&gRx.stateMoves, __ATOMIC_ACQUIRE);
    if (!shared && m != moves) {
      moves = m;
      const bool r = __atomic_load_n(&gRx.ready, __ATOMIC_ACQUIRE) != 0;
      const uint32_t g = __atomic_load_n(&gRx.generation, __ATOMIC_ACQUIRE);
      if (r != ready || (r && g != generation)) {
        ready = r;
        generation = g;
        note("port: the DSP's USB-C owners are %s (generation %u)%s", r ? "ready" : "not ready", g,
             r && ucsiOn ? ": the UCSI client starts (PPM_RESET first)" : "");
        w.ucsiReady = false;
        w.ucsi = ConnectorStatus();
        if (r) {
          w.panSeen = false;
          uorSent = false;
        }
        if (ucsiOn) {
          if (r) c.start(g, now);
          else c.stop();
        }
        viewDirty = true;
      }
    }
    // Messages from the relay.
    while (rxPop(msg)) {
      if (msg.kind == 0) {
        if (ucsiOn) c.receive(msg.data, msg.length, now);
        continue;
      }
      const PortNotification p = decodePort(msg.data, msg.length);
      if (!p.ok || p.port != 0) continue;
      w.panSeen = true;
      w.pan = p;
      viewDirty = true;
      if ((p.orientation != lastPan[0] || p.mux != lastPan[1] || uint8_t(p.svid) != lastPan[2]) || panLogged < 4) {
        panLogged++;
        note("port: notification: port %u, orientation %u (%s), mux %u (%s), SVID %#06x%s, %u bytes", p.port, p.orientation,
             portOrientation(p.orientation) == 0 ? "normal" : portOrientation(p.orientation) == 1 ? "reverse" : "none", p.mux, muxName(p.mux),
             p.svid, p.svid == kSvidDp ? " (DisplayPort: B8)" : "", msg.length);
        lastPan[0] = p.orientation;
        lastPan[1] = p.mux;
        lastPan[2] = uint8_t(p.svid);
      }
    }
    if (shared) {
      PianoUsbcObservation observed = {};
      piano_usbc_observation(&observed);
      const bool fresh = observed.updated_ms >= wakeAt && observePort(w, observed, nowMs());
      if (!fresh) w.ucsiReady = false;
      if (gSw.strict && fresh && !w.ucsi.connected && observed.updated_ms >= panAfter) panAfter = observed.updated_ms + 1;
      if (fresh != ready || observed.generation != previous.generation || observed.seq != previous.seq) {
        if (observed.generation != previous.generation) w.panSeen = false;
        ready = fresh;
        viewDirty = true;
        note("usb-a2c UCSI shared fresh %u owned %u ready %u gen %u seq %u connector %u connected %u provider %u partner %u [PianoUsbUcsiSharedA2c]",
             fresh, observed.owned, observed.ready, observed.generation, observed.seq, observed.connector,
             w.ucsi.connected, w.ucsi.provider, w.ucsi.partnerType);
      }
      previous = observed;
    } else if (ucsiOn) {
      c.tick(now);
      Request q;
      while (c.take(q, now)) {
        const int r = piano_usbc_send(q.data, q.length);
        c.sent(r == 0, now);
        if (r) break;
      }
      const uint32_t e = c.takeEvents();
      if (e) logUcsiEvents(c, e);
      if (e & (kEvReady | kEvStatus | kEvFailed | kEvGaveUp)) {
        w.ucsiReady = c.phase == Phase::ready && c.status.valid;
        w.ucsiVersion = c.version;
        w.ucsi = c.status;
        if (gSw.strict && w.ucsiReady && !w.ucsi.connected) panAfter = now + 1;
        viewDirty = true;
      }
      // piano-usbhost-uor=1|2 (a test switch): once per generation, at the first connected status, ask for the DFP (host) or UFP role.
      if (gArgs.uor && !uorSent && c.phase == Phase::ready && c.status.valid && c.status.connected) {
        uorSent = true;
        const bool queued = c.request(setUor(kConnector, gArgs.uor == 1, false));
        note("ucsi: SET_UOR %s (piano-usbhost-uor=%u): %s", gArgs.uor == 1 ? "DFP (we host)" : "UFP (we are the device)", gArgs.uor,
             queued ? "asked" : "refused by the client");
      }
    }
    if (viewDirty) {
      // gpio61 at each status, as ucsi_glink reads it (meaningful with a cable in).
      const Pins pins = surveyPins(load);
      w.gpioRead = true;
      w.gpioHigh = decodePin(pins.orientation.cfg, pins.orientation.io).in;
      const PortView nv = portView(w);
      if (nv.role.role != v.role.role || nv.connected != v.connected || nv.known != v.known)
        note("role: %s: %s%s", roleName(nv.role.role), nv.role.why,
             !rs.enabled && nv.role.role == Role::host ? " (would switch to host: piano-usbhost-handoff=0)" : "");
      v = nv;
      publishPort(self, c, ucsiOn, shared, w, v, rs, line, sizeof line);
      if (strcmp(line, lastLine)) {
        note("port: %s", line);
        strlcpy(lastLine, line, sizeof lastLine);
      }
    }
    // A diagnostic request is allowed once only after CDC + ssh baseline;
    // it does not claim to have negotiated VBUS or a Type-C host partner.
    const bool diagnostic = __atomic_load_n(&gLoanRequest, __ATOMIC_ACQUIRE) == 1;
    const bool sinkHost = gArgs.handoff == 6 && gSw.sinkHost;
    const bool ucsiFresh = ready && w.ucsiReady;
    const uint32_t portGeneration = shared ? previous.generation : generation;
    const bool legacyWitness = hostGate(ucsiFresh, v, sinkHost);
    const bool powerReady = !realAppleLoan || (shared && observedHostPowerReady(previous, nowMs()));
    HostRoute route{portGeneration, v.vbus, 0, 0, planEpoch};
    const bool needsSource = realAppleLoan && v.vbus == 1;
    // G3 (P7): a source loan proceeds only while PianoPower publishes the charging-settled flag: the daily CP/MiPPS
    // stack stands down for the loan and the reverse gate may arm the boost. Until then the role decision stands but
    // the ticket waits — charging is never refused, it finishes its stand-down first.
    const bool powerSettled = !needsSource || !shared || sourcePowerSettled(previous, nowMs());
    bool noPanAdmit = false;
    const bool hostWitness = legacyWitness && (!needsSource || gSw.source) &&
        powerReady && (!gSw.strict || liveStrictGate(ucsiFresh, w, sinkHost, portGeneration, panAfter, &route, gLive.active,
                                                     &noPanAdmit));
    const bool detached = ucsiFresh && !w.ucsi.connected; // only a confirmed detach rearms a loan
    // A UFP partner the gate keeps in device mode (we sink without piano-usbhost-sinkhost=1, or an unknown direction): once per change.
    const int gateWhy = gArgs.handoff != 6 || !ready || !v.connected || v.role.role != Role::host ? 0 :
        hostWitness ? 1 : !powerReady ? 5 : needsSource && !gSw.source ? 6 : legacyWitness ? 4 : v.vbus == 0 ? 2 : 3;
    if (gateWhy != lastGateWhy) {
      if (gateWhy == 1 && noPanAdmit) {
        PianoUsbcPlan admitPlan{};
        piano_usbc_plan(&admitPlan);
        note("usb-host2: no-PAN host admit (plan epoch %llu, partner %s, orientation %s) [PianoUsbHost2V1]",
             (unsigned long long)route.epoch, partnerTypeName(admitPlan.partner), route.orientation == 2 ? "reverse" : "normal");
      } else if (gateWhy == 1) note("usb-host2: host gate open: partner UFP, %s [PianoUsbHost2V1]", powerName(v.vbus));
      else if (gateWhy == 2) note("usb-host2: host gate closed: partner UFP but we sink (the partner powers the bus): device mode kept "
                                  "(piano-usbhost-sinkhost=0) [PianoUsbHost2V1]");
      else if (gateWhy == 3) note("usb-host2: host gate closed: partner UFP, power direction unknown: device mode kept [PianoUsbHost2V1]");
      else if (gateWhy == 4) note("usb-host2: strict host gate closed: PAN, orientation or USB data witness rejected");
      else if (gateWhy == 5) note("usb-host2: host gate closed: shared OTG board ACK or own-bus guard missing");
      else if (gateWhy == 6) note("usb-host2: source host requires piano-power-reverse-vbus=1 and machdep.piano_usbc.source=1");
      lastGateWhy = gateWhy;
    }
    // G3 (P7): one line per settle wait and its release (the attended observation for the charging coexistence).
    if (needsSource && hostWitness && !powerSettled && !lastSettleWait) {
      note("usb-host2: source host waits for PianoPower: charging not settled (cp/mipps stand-down) [PianoUsbHost2V1]");
      lastSettleWait = true;
    } else if (needsSource && hostWitness && powerSettled && lastSettleWait) {
      note("usb-host2: charging settled: the source loan may proceed [PianoUsbHost2V1]");
      lastSettleWait = false;
    }
    SwitchAction a = rs.step(hostWitness ? Role::host : Role::device, !detached, now);
    LoanEnd ending = LoanEnd::none;
    if (source.ticket && gLoan.canBegin() && (sleeping || !hostWitness || !needsSource ||
                                               now >= source.until || previous.source_retired == source.ticket)) {
      if (!source.retire()) gLoan.parked(false);
      if (!sleeping) rs.done(SwitchAction::toHost, false);
      a = SwitchAction::none;
    }
    if (sleeping && !gLive.active) a = SwitchAction::none;
    if (detached && !diagnostic) gLoan.disconnected();
    if (testLoan) a = SwitchAction::none;
    if (diagnostic && gSw.host && ucsiFresh && (!gSw.strict || hostWitness) && gLoan.phase == LoanPhase::idle &&
        !sleeping && nowMs() >= __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE)) a = SwitchAction::toHost;
    bool present = false;
    if (gLive.active) {
      const uint32_t sts = gHal.glueClocked() ? gHal.rd(xhciAt(gLive.x).op + kOpUsbSts) : kUsbStsCnr;
      const bool fault = (sts & (kUsbStsHse | kUsbStsHce | kUsbStsHalted | kUsbStsCnr)) != 0;
      LoanFaults liveFaults;
      if (!fault || (gSw.strict && !(sts & kUsbStsCnr))) {
        for (unsigned i = 1; i <= gLive.x.maxPorts; ++i) {
          const uint32_t port = gHal.rd(portscAt(gLive.x, i));
          present |= (port & kPortCcs) != 0;
          if (gSw.strict) liveFaults.portsc |= portOvercurrentBits(port);
        }
      }
      if (gSw.strict) {
        if (gArgs.handoff == 6) liveFaults.portsc |= __atomic_load_n(&gNubIrq.overcurrent, __ATOMIC_ACQUIRE);
        if (gArgs.smmu == 2)
          liveFaults.domainUnavailable = gDwc3->callPlatformFunction(pianousb::kDomainFsrFunction, false, &liveFaults.fsr,
                                                                     nullptr, nullptr, nullptr) != kIOReturnSuccess;
      }
      const bool sourceOK = !source.ticket || (source.valid(previous, nowMs()) && source.renew(nowMs()));
      // machdep.piano_usbc.host=0 (or the dead-man timer) ends the loan as a voluntary release (open media defers it).
      const LoanEnd requested = sleeping ? LoanEnd::suspend :
          (__atomic_load_n(&gReleaseState, __ATOMIC_ACQUIRE) & 1u) || !gSw.host ? LoanEnd::release : LoanEnd::none;
      ending = gLoan.end(nowMs(), ucsiFresh, v.connected, hostWitness && loanRoute.matches(route) && sourceOK, present, fault,
                         gSw.strict, liveFaults, requested);
      const bool voluntary = ending == LoanEnd::timeout || ending == LoanEnd::release || ending == LoanEnd::suspend;
      if (voluntary && realAppleLoan && loanMustDefer(ending, loanMediaPresent())) {
        if (sleeping) note("usb-a2b sleep deferred: USB storage still published");
        ending = LoanEnd::none;
      }
      if (ending == LoanEnd::none && gSw.host == 2 && gLoan.phase == LoanPhase::host) {
        // Attach-scoped (machdep.piano_usbc.host=2): the budget is renewed every pass; the loan ends on unplug, role, epoch,
        // fault, release, host=0 or the dead-man timer, not on a deadline.
        gLoan.deadline = gHostDeadline = nowMs() + uint64_t(gSw.back ? gSw.back : 60) * 1000;
      }
      if (ending != LoanEnd::none) {
        note("usb-a2b loan END reason %s present %u USBSTS %08x", loanEndName(ending), present, sts);
        if (gSw.strict) note("usb-a2b strict loan end: PORTSC overcurrent bits %08x SMMU FSR %08x", liveFaults.portsc, liveFaults.fsr);
        a = SwitchAction::toDevice;
      } else a = SwitchAction::none;
    }
    if (a == SwitchAction::toHost && gLoan.canBegin()) {
      __atomic_store_n(&gSleepWork, true, __ATOMIC_SEQ_CST);
      if (hostSleeping()) {
        a = SwitchAction::none;
      } else if (gArgs.handoff == 6 && !sharedDomain(diagnostic)) {
        rs.defer(nowMs() + 2000);
      } else if (needsSource && !source.valid(previous, nowMs()) && !powerSettled) {
        // G3 (P7): PianoPower is quiescing the daily charging stack (the pump exits LOAN, MiPPS drains its cleanup):
        // hold or renew the ticket and wait; the loan begins once the settled flag is fresh, so the admission budget
        // is spent on the loan, not on the settle wait.
        if (!hostSleeping() && source.ticket) source.renew(nowMs());
        rs.defer(nowMs() + 100);
      } else if (needsSource && !source.valid(previous, nowMs())) {
        if (!hostSleeping() && (source.ticket ? source.renew(nowMs()) : source.begin(route.generation, nowMs())))
          rs.defer(nowMs() + 100);
        else if (!hostSleeping()) rs.done(a, false);
      } else if (gArgs.qmpInit && route.orientation && !lease.usb3 &&
                 !lease.claimUsb3(piano_usbc_combo_lease, route.orientation == 2)) {
        // The SuperSpeed loan's route (piano-usbhost-qmp-init=1): the USB3 claim refuses while DP4 holds the PHY or another USB3
        // route exists (the lease word's contract; a DP2 dock pins this same route, never overlaps it). Try again later. The
        // claim's orientation is recorded the moment it lands, and the pass never falls through to a second claim: the next
        // else-if sees the route held and goes straight to the loan's begin.
        note("usb-a2b loan deferred: lease word %#x refuses USB3 (%s orientation)", piano_usbc_combo_lease.word(),
             route.orientation == 2 ? "reverse" : "normal");
        rs.defer(nowMs() + 2000);
      } else if (!lease.claimUsb2Host(piano_usbc_combo_lease)) {
        // A USB3 route holds the PIPE (or a second loan): the lease word refuses the UTMI host. Try again later. (A claim that does
        // not lead to a loan is returned at the end of this pass: the bit is held only from idle/device to the reclaim.)
        note("usb-a2b loan deferred: lease word %#x refuses USB2HOST (a USB3 route holds the PIPE)", piano_usbc_combo_lease.word());
        rs.defer(nowMs() + 2000);
      } else if (!hostSleeping() && gLoan.begin(nowMs(), gSw.back * 1000, diagnostic)) {
        loanRoute = route;
        note("usb-a2b loan BEGIN budget-s %u diagnostic %u VBUS-witness %d power %s sinkhost %u host %u lease %#x epoch %llu mux %u "
             "[PianoUsbHost2V1]", gSw.back, diagnostic, v.vbus, powerName(v.vbus), gSw.sinkHost, gSw.host,
             piano_usbc_combo_lease.word(), (unsigned long long)route.epoch, route.mux);
        __atomic_store_n(&gLoanRequest, 2u, __ATOMIC_RELEASE);
        uint32_t st = dwc3Ask(pianousb::kAskRelease, 2000);
        const bool free = pianousb::handoffCoreFree(true, st);
        if (st == pianousb::kHoDevice) st = dwc3Ask(pianousb::kAskState, 0);
        const bool lateRelease = st == pianousb::kHoReleasing;
        if (lateRelease) {
          // A late halt can park the gadget, but only device reclaim may use it.
          const uint64_t end = nowMs() + 5000;
          do {
            IOSleep(10);
            st = dwc3Ask(pianousb::kAskState, 0);
          } while (st == pianousb::kHoReleasing && nowMs() < end);
        }
        note("hand-off: release: %s", pianousb::handoffStateName(st));
        gLoanFailure = "none";
        gReturnSafe = true;
        bool stillEligible = true;
        if (free && shared) {
          PianoUsbcObservation latest = {};
          piano_usbc_observation(&latest);
          PortWitnesses witness;
          const uint64_t checkedAt = nowMs();
          stillEligible = latest.generation == previous.generation && observePort(witness, latest, checkedAt) &&
                          (!realAppleLoan || observedHostPowerReady(latest, checkedAt)) &&
                          (!needsSource || source.valid(latest, checkedAt)) &&
                          (!needsSource || sourcePowerSettled(latest, checkedAt));
          if (stillEligible) {
            const PortView latestView = portView(witness);
            PianoUsbcPlan latestPlan{};
            piano_usbc_plan(&latestPlan);
            HostRoute latestRoute{latest.generation, latestView.vbus, 0, 0,
                                  latestPlan.version == PIANO_USBC_PLAN_VERSION ? latestPlan.epoch : 0};
            stillEligible = gSw.strict ? liveStrictGate(true, witness, sinkHost, latest.generation, panAfter, &latestRoute) &&
                                                loanRoute.matches(latestRoute) :
                            diagnostic || (hostGate(true, latestView, sinkHost) && loanRoute.matches(latestRoute));
          }
        } else if (free) {
          stillEligible = m == __atomic_load_n(&gRx.stateMoves, __ATOMIC_ACQUIRE);
          if (gSw.strict) {
            HostRoute latestRoute;
            stillEligible = stillEligible && liveStrictGate(ucsiFresh, w, sinkHost, portGeneration, panAfter, &latestRoute) &&
                            loanRoute.matches(latestRoute) &&
                            ucsiActivity == __atomic_load_n(&gRx.ucsiActivity, __ATOMIC_ACQUIRE);
          }
        }
        if (!free) loanFailure(lateRelease ? "gadget-release-timeout" : "gadget-release");
        else if (!stillEligible) loanFailure("role-witness-changed");
        const bool ok = free && stillEligible && !hostSleeping() && liveUp(gLive, source, lease.usb3 ? route.orientation : 0);
        if (ok && realAppleLoan) __atomic_store_n(&gReleaseState, uint64_t(gLive.sessions) << 1, __ATOMIC_RELEASE);
        if (!ok) {
          gLoan.returning();
          const bool safe = source.retire() && gReturnSafe;
          bool reclaimed = st == pianousb::kHoDevice;
          if (safe && hostSleeping() && st == pianousb::kHoReleased) gLoan.parked(true);
          else {
            if (safe && !hostSleeping() && (st == pianousb::kHoReleased || st == pianousb::kHoUnsafe))
              reclaimed = dwc3Ask(pianousb::kAskReclaim, 5000) == pianousb::kHoDevice;
            gLoan.returned(safe, safe, reclaimed);
          }
          note("usb-a2b loan FAILED return %s step=%s", gLoan.phase == LoanPhase::device ? "device" : "HELD for boot guard", gLoanFailure);
        }
        rs.done(a, ok);
      }
    } else if (a == SwitchAction::toDevice && gLoan.returning()) {
      const bool voluntary = ending == LoanEnd::timeout || ending == LoanEnd::release || ending == LoanEnd::suspend;
      if (!voluntary) source.revoke();
      bool deferred = false;
      const bool stopped = liveDown(gLive, source, !voluntary, deferred);
      if (deferred) gLoan.deferReturn();
      else {
        __atomic_store_n(&gReleaseState, 0u, __ATOMIC_RELEASE);
        const bool safe = source.retire() && stopped;
        const auto reclaim = gSw.strict && gArgs.smmu == 2 ? pianousb::kAskReclaimFault : pianousb::kAskReclaim;
        const bool park = hostSleeping();
        const bool reclaimed = !park && safe && dwc3Ask(reclaim, 5000) == pianousb::kHoDevice;
        if (park) gLoan.parked(safe);
        else gLoan.returned(safe, safe, reclaimed);
        rs.done(a, reclaimed || (park && safe));
        rs.failedThisConnection = !detached;
        note("usb-a2b loan RETURN %s", reclaimed ? "device" : park && safe ? "parked for sleep" : "FAILED held for boot guard");
      }
    }
    // The USB2HOST lease covers a loan from before PianoDwc3's release until the device reclaim (a held controller keeps it);
    // the USB3 route (the SuperSpeed loan) the same, released with its recorded orientation bit - and only really released: a
    // word that refuses (a DP claim still pins the route) keeps the worker's claim, the next pass retries.
    if (lease.usb2 && (gLoan.phase == LoanPhase::idle || gLoan.phase == LoanPhase::device)) lease.releaseUsb2Host(piano_usbc_combo_lease);
    if (lease.usb3 && (gLoan.phase == LoanPhase::idle || gLoan.phase == LoanPhase::device)) {
      if (lease.releaseUsb3(piano_usbc_combo_lease)) usb3ReleaseStuck = false;
      else if (!usb3ReleaseStuck) {
        usb3ReleaseStuck = true;
        note("usb-a2b lease word %#x keeps our USB3 route (%s): a DP claim pins it; the release is retried",
             piano_usbc_combo_lease.word(), lease.flipped == 2 ? "reverse" : "normal");
      }
    }
    {
      const uint32_t state = !gArgs.handoff ? PIANO_USBC_HOLDER_STRUCTURAL : gLoan.phase == LoanPhase::held ? PIANO_USBC_HOLDER_HELD :
                             gLive.active ? PIANO_USBC_HOLDER_RUNNING : !gSw.host ? PIANO_USBC_HOLDER_OFF :
                             v.connected && v.role.role == Role::host && !hostWitness ? PIANO_USBC_HOLDER_REFUSED : PIANO_USBC_HOLDER_WAITING;
      const uint32_t word = state << 8 | gSw.host;
      if (word != reportedHost || planEpoch != reportedEpoch) {
        reportedHost = word;
        reportedEpoch = planEpoch;
        piano_usbc_plan_report(PIANO_USBC_FN_USB2HOST, planEpoch, state, gSw.host);
      }
    }
    __atomic_store_n(&gSleepWork, gLive.active || source.ticket || gLoan.phase == LoanPhase::held, __ATOMIC_SEQ_CST);
    if (hostSleeping()) {
      if (!sleeping && (gLive.active || source.ticket)) continue; // process a request received during a start
      slept = true;
      acknowledgeHostSleep(gLive.active || gLoan.phase == LoanPhase::held);
      portWait(seen, 0);
      continue;
    }
    if (gLive.active && nowMs() >= gLive.nextPoll) {
      livePoll(gLive);
      gLive.nextPoll = nowMs() + gArgs.period;
    }
    // Sleep until woken or the next deadline (none: no timer at all).
    uint64_t deadline = shared ? nowMs() + 1000 : ucsiOn ? c.deadline() : 0;
    const auto earliest = [&deadline](uint64_t t) { if (t && (!deadline || t < deadline)) deadline = t; };
    if (gLoan.canBegin() && !testLoan) earliest(rs.deadline());
    if (gLive.active) {
      earliest(gLive.nextPoll);
      if (gLoan.deadline > nowMs()) earliest(gLoan.deadline);
      if (gSw.strict || realAppleLoan) earliest(nowMs() + 100);
    }
    if (diagnostic && gLoan.phase == LoanPhase::idle) {
      const uint64_t at = __atomic_load_n(&gLoanRequestAt, __ATOMIC_ACQUIRE);
      earliest(at > nowMs() ? at : nowMs() + 2000);
    }
    portWait(seen, deadline);
  }
}

}  // namespace

// ------------------------------------------------------------------------------------------------------------ the service
class PianoUsbHost : public IOService {
  OSDeclareDefaultStructors(PianoUsbHost)
  void run();
  void survey();
  static void thread(void *self, wait_result_t);

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *) override;
};

OSDefineMetaClassAndStructors(PianoUsbHost, IOService)

IOService *PianoUsbHost::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoUsbHost::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-usbhost=%u delay=%u xhci=%u qmp=%u spmi=%u watch=%u period=%u (DWC3 %#llx, QMP %#llx, orientation gpio%u)",
       gArgs.level, gArgs.delay, gArgs.xhci, gArgs.qmp, gArgs.spmi, gArgs.watch, gArgs.period, (unsigned long long)kXhci,
       (unsigned long long)kQmp, kGpioOrientation);
  if (gArgs.qmpInit)
    note("qmp: piano-usbhost-qmp-init=1: a host session brings the QMP USB3 PHY up natively (SuperSpeed; the ready poll is bounded "
         "and a failure unwinds to the plain UTMI loan)");
  const uint32_t asked = gArgs.level;
  gArgs.level = runLevel(asked);
  if (gArgs.level != asked)
    note("piano-usbhost=%u: levels 1 to 6 exist (docs/drivers/usb-host.md section 8); running 2", asked);
  // PianoDwc3 owns the controller with piano-usb >= 2: no host mode, except level 5's timed hand-off (its takeover starts at
  // piano-usb-delay, at least 30 s after our host session ends; piano-usbhost-back returns the core to device mode first).
  const uint32_t usb = bootArg("piano-usb", pianoboot::kDefaultUsbLevel), usbDelay = bootArg("piano-usb-delay", 0);
  if (gArgs.level >= 5 && usb >= 2) {
    const bool handOff = gArgs.level == 5 && gArgs.back && usbDelay >= gArgs.delay + gArgs.back + 30;
    if (!handOff) {
      note("piano-usbhost=%u refused: PianoDwc3 owns the controller (piano-usb=%u); boot with piano-usb=0%s; running the level 1 survey",
           gArgs.level, usb, gArgs.level == 5 ? ", or piano-usbhost-back=S with piano-usb-delay >= piano-usbhost-delay + S + 30" : "");
      gArgs.level = 1;
    } else {
      note("hand-off by time: host mode for %u s from %u s, back to device mode, PianoDwc3's takeover at %u s (piano-usb-delay)", gArgs.back,
           gArgs.delay, usbDelay);
    }
  }
  // Live hand-offs borrow the controller and DMA route from PianoDwc3.
  if ((gArgs.level == 3 || gArgs.level == 4) && gArgs.handoff &&
      (gArgs.level != 4 || usb < 2 || !bootArg("piano-usb-handoff", 1))) {
    note("piano-usbhost-handoff=%u refused: requires level 4 and PianoDwc3 with piano-usb-handoff=1 (piano-usb=%u)",
         gArgs.handoff, usb);
    gArgs.handoff = 0;
  }
  if (gArgs.level == 3 || gArgs.level == 4) {
    note("level %u: %s from PianoPower (its USB-C relay and port events; needs piano-power=2); the role, power direction and orientation published; "
         "role switch %s (debounce %u ms)%s",
         gArgs.level, gArgs.level == 4 ? "the UCSI client (PPM_RESET, notifications, GET_CAPABILITY, GET_CONNECTOR_STATUS) and the port notifications"
                                       : "the port notifications (no UCSI command)",
         gArgs.handoff == 6 ? "ON with Apple's xHCI on the nub (piano-usbhost-handoff=6)" : gArgs.handoff ? "ON with our probe (piano-usbhost-handoff=5)" : "off",
         gArgs.debounce, gArgs.uor ? (gArgs.uor == 1 ? "; SET_UOR DFP once connected (piano-usbhost-uor=1)" : "; SET_UOR UFP once connected (piano-usbhost-uor=2)") : "");
    if (!bootArg("piano-power", pianoboot::kDefaultPowerLevel)) note("level %u: piano-power is not set: the DSP does not run, nothing will be ready", gArgs.level);
    if (gArgs.handoff == 6) {
      note("usb-a2b shared domain: PianoDwc3 is the sole initializer; borrower waits for ready");
      if (!gArgs.back || gArgs.smmu != 2) { note("usb-a2b loan refused: requires nonzero back and shared S1"); gArgs.handoff = 0; }
      if (!gArgs.testLoan && gArgs.handoff) {
        const bool sharedOwner = bootArg("piano-power", pianoboot::kDefaultPowerLevel) >= 2 &&
                                 (bootArg("piano-power-policy", 1) || bootArg("piano-power-b4pd", 0));
        if (!sharedOwner || !gArgs.utmi) {
          note("usb-a2b real loan refused: requires PianoPower shared UCSI and UTMI-as-PIPE for USB 2");
          gArgs.handoff = 0;
        }
        // Active endpoints need command completions while the subtree terminates.
        gArgs.teardownV2 = true;
      }
      gArgs.irq = 0; // retain the gadget's SPI handler; host uses the poll path
    }
  } else if (gArgs.level <= 2) {
    note("level %u: loads only, nothing written (the SPMI observer's read command is the only store)", gArgs.level);
  } else {
    note("level %u: %s; back=%u csr=%u utmi=%u reset=%u smmu=%u slots=%u%s", gArgs.level,
         gArgs.level == 5 ? "host mode with our own xHCI probe (writes the core, its glue and the xHCI; polled)"
                          : gArgs.a2 ? "host mode with our PianoXhciHost on PianoUsbHostNub (path A2: three overrides of the "
                                       "collection's AppleUSBXHCI)"
                                     : "host mode with Apple's AppleUSBXHCI on PianoUsbHostNub (path A1: no subclass)",
         gArgs.back, gArgs.csr, gArgs.utmi, gArgs.reset, gArgs.smmu, gArgs.slots, gArgs.level == 6 ? "" : "");
    if (gArgs.level == 6)
      note("level 6: attach=%u irq=%u probe=%u a2=%u (%s)", gArgs.attach, gArgs.irq, gArgs.probe, gArgs.a2,
           gArgs.a2 ? "our own subclass: slot 292 power on, slot 419 read64 low-high, slot 421 write64 high-low"
                    : "Apple's class itself, whose 64-bit write reaches a 4-byte helper in this collection");
    if (gArgs.smmu) {
      stage(9, gArgs.smmu == 2 ? "SMMU: stream 0x40 through an identity-mapped write-back context bank" : "SMMU: stream 0x40 through a bypass bank");
      if (!smmuSetup(gArgs.smmu)) {
        stage(-9, "SMMU: no route for stream 0x40: host mode not tried (piano-usbhost-smmu=0 leaves the SMMU as the firmware left it)");
        gArgs.level = 1;
      }
    } else {
      note("smmu: stream %#x left as the firmware left it (piano-usbhost-smmu=0)", pianohw::kUsbStream);
    }
  }
  if (gArgs.level == 4 && gArgs.handoff == 6 && !gArgs.testLoan) {
    gArgs.sourcePermit = bootArg("piano-power-reverse-vbus", 0) == 1;
    const bool sleepCancel = !bootArg("piano-sleep", 0) || bootArg("piano-sleep-cancel", 0) == 1;
    if (sleepCancel)
      gSleepInterest = registerPrioritySleepWakeInterest(hostSleepInterest, this);
    const bool sleepWatching = gSleepInterest && pianopower::join(this) == kIOReturnSuccess;
    const bool sourceProfile = gArgs.strictGate && gArgs.a2 && gArgs.probe && gArgs.attach == 1;
    if (!sleepWatching || (gArgs.sourcePermit && !sourceProfile)) {
      note("real USB host loan refused: requires sleep coordination and strict probed A2 with reverse VBUS");
      gArgs.handoff = 0;
    }
  }
  setProperty("piano-usbhost", gArgs.level, 32);
  thread_t t = nullptr;
  if (kernel_thread_start(&PianoUsbHost::thread, this, &t) != KERN_SUCCESS) {
    stage(-1, "no thread");
    return true;
  }
  thread_deallocate(t);
  return true;
}

IOReturn PianoUsbHost::setPowerState(unsigned long state, IOService *)
{
  if (state == pianopower::kOff && (__atomic_load_n(&gSleepUnsafe, __ATOMIC_ACQUIRE) ||
                                    __atomic_load_n(&gSleepWork, __ATOMIC_ACQUIRE))) {
    const auto result = pianopower::cancelSystemSleep("PianoUsbHost", "USB storage or controller retirement pending");
    if (result != kIOReturnSuccess) note("USB host sleep cancellation refused (%#x)", result);
  }
  return kIOPMAckImplied;
}

void PianoUsbHost::thread(void *self, wait_result_t)
{
  thread_set_thread_name(current_thread(), "piano-usbhost");
  static_cast<PianoUsbHost *>(self)->run();
}

void PianoUsbHost::run()
{
  if (gArgs.delay) {
    note("waiting %u s", gArgs.delay);
    IOSleep(gArgs.delay * 1000);
  }
  survey();
  if (gArgs.level == 3 || gArgs.level == 4) {
    unmapRegion(gCore);   // the repeater opt-in maps its SPMI windows on loan entry
    unmapRegion(gCnfg);
    unmapRegion(gObsv);
    portManager(this);
  }
  stage(7, "done");
  note("done: %llu MMIO loads, %llu MMIO stores; %u pages mapped, %u map failures", (unsigned long long)gLoads, (unsigned long long)gStores,
       gPageCount, gMapFailures);
  unmapAll();
  unmapRegion(gCore);
  unmapRegion(gCnfg);
  unmapRegion(gObsv);
}

__attribute__((noinline)) void PianoUsbHost::survey()
{
  stage(1, "Type-C: the PMIC's Type-C block and the eUSB2 repeater over SPMI (read only)");
  if (gArgs.spmi) gSpmi.up = spmiUp();
  else note("spmi: skipped (piano-usbhost-spmi=0%s)", bootArg("piano-power", pianoboot::kDefaultPowerLevel) ? ", the default with piano-power set" : "");
  Typec t = readTypec();
  TypecView v = decodeTypec(t);
  reportTypec(t, v);
  reportRepeater();

  stage(2, "TLMM: the orientation line and the DIO4485's bus pins (read only)");
  Pins p = surveyPins(load);
  reportPins(p);

  stage(3, "GCC: the USB power domains and clocks (read only)");
  Clocks c = surveyClocks(load);
  reportClocks(c);

  stage(4, "DWC3: role, PHY and glue words; xHCI capability words (only if powered and clocked)");
  Core k = surveyCore(c, load);
  reportCore(k);
  const Xhci x = surveyXhci(c, k, gArgs.xhci, load);
  reportXhci(x);

  stage(5, "QMP combo PHY: the Type-C mux and PCS words (only if powered and clocked)");
  Qmp q = surveyQmp(c, gArgs.qmp != 0, load);
  reportQmp(q, c);

  const Orientation o = orientation(v, p, q);
  note("orientation: PMIC %s, gpio61 %s, PHY %s: %s", orientationName(o.pmic), orientationName(o.gpio), orientationName(o.qmp),
       !o.known ? "no cable (nothing to compare)" : o.agree ? "the witnesses agree" : "the witnesses DISAGREE");
  RoleInput in;
  in.typecValid = t.ok;
  in.typec = v;
  const RoleDecision r = decideRole(in);
  note("role: the policy would choose %s: %s (%s)", roleName(r.role), r.why,
       gArgs.level >= 5 ? "levels 5 and 6 take the host role whatever the cable says" : "level 1 changes nothing");
  char line[240];
  summary(v, t.ok, p, c, k, q, r, line, sizeof line);
  setProperty("piano-usbhost-survey", line);
  note("summary: %s", line);
  {   // the SPMI lock every kext shares (PianoSpmi.h): this kext's transactions and waits, and every kext's
    char lockLine[360];
    pianospmi::format(lockLine, sizeof lockLine);
    note("%s", lockLine);
  }

  if (gArgs.level == 5 || gArgs.level == 6) {
    char host[200];
    hostSession(host, sizeof host);
    setProperty("piano-usbhost-host", host);
    note("host summary: %s", host);
  }
  if (gArgs.level == 2 && gArgs.watch) {
    stage(6, "watch: the port, the orientation line, the core's role and the PHY's mux, re-read (read only)");
    const uint64_t start = nowMs(), end = start + uint64_t(gArgs.watch) * 1000;
    unsigned changes = 0, samples = 0;
    char last[240];
    strlcpy(last, line, sizeof last);
    while (nowMs() < end) {
      IOSleep(gArgs.period);
      t = readTypec();
      v = decodeTypec(t);
      p = surveyPins(load);
      c = surveyClocks(load);
      k = surveyCore(c, load);
      q = surveyQmp(c, gArgs.qmp != 0, load);
      in.typecValid = t.ok;
      in.typec = v;
      summary(v, t.ok, p, c, k, q, decideRole(in), line, sizeof line);
      ++samples;
      if (strcmp(line, last) != 0) {
        ++changes;
        const uint64_t at = nowMs() - start;
        note("change +%llu.%01llu s: %s", (unsigned long long)(at / 1000), (unsigned long long)(at % 1000 / 100), line);
        if (t.ok) note("change: Type-C snk %02x src %02x misc %02x sm_status %02x mode %02x", t.snk, t.src, t.misc, t.smStatus, t.mode);
        strlcpy(last, line, sizeof last);
      }
    }
    note("watch done: %u samples, %u changes in %u s", samples, changes, gArgs.watch);
  }
}
