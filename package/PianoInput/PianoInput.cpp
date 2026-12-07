// SPDX-License-Identifier: GPL-2.0-or-later
// PianoInput: native input for macOS 27 on piano (SM8750) as HID devices. First source: the three physical keys (power, vol-,
// vol+), read from the PMICs over SPMI (Buttons.h, SpmiObserver.h) and published as a Consumer Control (HidReports.h) that
// IOHIDFamily's IOHIDEventDriver turns into Power / Volume Increment / Volume Decrement key events. The touch screen (NT36532E
// over GENI SPI) is to be the second source, a digitizer PianoHIDDevice of its own.
//
// The HID class (provenance: UPSTREAM) is the only IOHIDDevice subclass proven on this macOS
// 27.0.1 kernel collection (its 334-slot vtable checked at KC link time); the same overrides, without virtio. The keys are PMIC
// interrupts (PON KPDPWR/RESIN, PM8550 GPIO6) that reach the CPU through the SPMI arbiter's summary line (PDC pin 1 -> SPI 746,
// level high; docs/power-irq.md 2.4, Linux pm8941-pwrkey.c's semantics): by default (piano-input-irq=1) that line is attached --
// the peripherals' key interrupts enabled and the arbiter's per-APID accumulators turned on, each write read back -- and a key
// press clears the accumulator word and wakes the poll thread, which samples and clears the PMIC latch (the debounce, the power
// key's PianoPolicy handoff and the reports are the same code as polled). The 10/40 ms polling is retired while the interrupt is
// live: 10 ms samples only while a key is down, debouncing or within a second of that, and at rest a wait on the interrupt of at
// most kIrqGuardMs (Buttons.h) -- the guard is the poll that stands in when the line never delivers, and three latched key edges
// it never answered put the old polled loop back. piano-input-irq=0, a refused attach, a storm or those misses: the loop as it
// always ran, every 10 ms while a key is busy and every piano-input-idle ms otherwise, read only (no PMIC register written, no
// interrupt configured).
//
// Boot arguments (default: inert, the service does not even probe):
//   piano-input=1        publish the buttons device and poll
//   piano-input=2        the same, and log every key edge and report
//   piano-input-mask=N   the keys reported to macOS (bit 0 power, bit 1 vol+, bit 2 vol-; default 7); masked keys are still logged
//   piano-input-idle=MS  the poll period while no key is busy (default 40; 0: every 10 ms always, as before; at most 200)
//   piano-input-dark=MS  the idle period while the display is off (NativeGopDisplay's piano-display-power, followed through its
//                        messages; default 0: as lit; at most 200): opt-in until short presses in the dark are tested (Buttons.h)
//   piano-input-irq=0    the keys polled as before (default: the PMIC periph summary SPI 746 attached, keys wake the thread; see
//                        the header above)
//   piano-wake-log=S     the "idle: N wakeups" line every S seconds (default 60, 0 none; shared with the other converted drivers)
//   piano-input-sim=1    machdep.piano_input_sim (root writes): a simulated press for unattended tests (KeySim.h; default 0: the
//                        sysctl does not exist). It enters the same debounce, power key and HID path as a PMIC sample.
// The power key with PianoPolicy (docs/policy.md 5.1, PowerKey.h): while a PianoPolicy service is there (piano-policy=N), a press is
// not reported at once: still down after 1.5 s it is a long press (the HID Power usage down then, up at the release); released
// before, PianoPolicy is asked on the release (callPlatformFunction "piano-policy-power-key", the press in ms): taken, macOS gets
// nothing; not taken, the HID Power usage down and up at once. Without PianoPolicy the key is reported as it happens, as before.
// System sleep (docs/power.md 4, PianoPowerContract.h): in the power tree; setPowerState(off) parks the poll thread between two
// samples (no SPMI read while the kernel polls the power key through the same observer channel), on reads the keys afresh (a key
// down then is reported only after it has been up once, as at start; the press that woke the tablet the kernel held until released).
// Every step logs "PianoInput: ...": stage 1-6 of start, the raw PMIC registers once, the event driver attaching, and an
// "alive" line with counters 15 s and 60 s after start, then every 5 minutes.
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/hid/IOHIDDevice.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include "SpmiObserver.h"
#include "Buttons.h"
#include "HidReports.h"
#include "PowerKey.h"
#include "KeySim.h"
#include <PianoPowerContract.h>
#include <PianoPerfInput.h>   // the input boost's event to PianoThermal (2026-11-22)
namespace { pianoperf::InputNotifier gPerfInput; }   // PianoThermal's input boost (PianoPerfInput.h)
#include <PianoDisplayFollow.h>

using namespace pianoinput;

SYSCTL_DECL(_machdep);

extern "C" {
// Post-mortem breadcrumb (also in the console log): the last start stage reached, negative when it failed there.
volatile int32_t piano_input_stage = 0;
}

namespace {

struct Args {
  uint32_t level;   // piano-input
  uint32_t mask;    // piano-input-mask
  uint32_t idle;    // piano-input-idle
  uint32_t dark;    // piano-input-dark
  uint32_t sim;     // piano-input-sim
  uint32_t irq;     // piano-input-irq
};
Args gArgs;
pianodisplay::Follow gDisplay;   // with piano-input-dark only
// piano-dark-idle bit 3 (2026-11-29): the power-key poll's idle period while the display is dark (Buttons.h darkIdlePeriod: 100 ms). The
// transitions run in the callback (a word and a wake-up of the poll thread's wait), so the lit report needs no thread turn.
static_assert(kDarkIdlePollMs == pianodark::kPowerKeyMs, "Buttons.h and PianoDarkIdle.h agree");
pianopower::DarkIdle gDarkIdle;
uint32_t gInputDark;      // the dark branch in force
uint32_t gInputKick;      // a wake-up asked since the poll thread last looked
void inputDarkChanged(void *)
{
  switch (gDarkIdle.next()) {
  case pianodark::Action::enter:
    if (!gDarkIdle.enterBegin()) break;
    __atomic_store_n(&gInputDark, 1u, __ATOMIC_RELEASE);
    if (!gDarkIdle.enterEnd()) {
      __atomic_store_n(&gInputDark, 0u, __ATOMIC_RELEASE);
      gDarkIdle.leaveDone();
      break;
    }
    gDarkIdle.did("dark: the power-key poll every %u ms while idle (lit %u ms)", kDarkIdlePollMs, gArgs.idle);
    break;
  case pianodark::Action::leave:
    __atomic_store_n(&gInputDark, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gInputKick, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&gInputKick);   // the sleep in progress ends: the next one is the lit period
    gDarkIdle.leaveDone();
    gDarkIdle.did("lit: the power-key poll every %u ms while idle", gArgs.idle);
    break;
  case pianodark::Action::none: break;
  }
  gDarkIdle.value(__atomic_load_n(&gInputDark, __ATOMIC_ACQUIRE) ? kDarkIdlePollMs : gArgs.idle);
}

uint32_t bootArg(const char *name, uint32_t fallback)
{
  uint32_t v = fallback;
  if (!PE_parse_boot_argn(name, &v, sizeof v)) v = fallback;
  return v;
}

void readArgs()
{
  gArgs.level = bootArg("piano-input", pianoboot::kDefaultInputLevel);
  gArgs.mask = bootArg("piano-input-mask", kKeysAll) & kKeysAll;
  gArgs.idle = PollPlan::clampIdle(bootArg("piano-input-idle", kIdlePollMs));
  gArgs.dark = clampDark(bootArg("piano-input-dark", 0));
  gArgs.sim = bootArg("piano-input-sim", 0) == 1 ? 1 : 0;
  gArgs.irq = bootArg("piano-input-irq", 0) == 1 ? 1 : 0;   // default 0: SPI 746 mirrors SPMI txn-done and self-rearms at ~14.7k/s (Buttons.h kIrqGuardMs for opt-in =1)
}

// machdep.piano_input_sim (piano-input-sim=1 only): KeySim.h under a lock (the sysctl writer and the poll thread).
KeySim gSim;
IOLock *gSimLock = nullptr;
volatile uint32_t gSimPending = 0;   // a press armed since the poll thread last looked (it polls fast from the next sample)
struct sysctl_oid gOidSim;

// Explicit ldr/str, as PianoDwc3 does: every store from a general register.
inline uint32_t rd32(uintptr_t a)
{
  uint32_t v;
  __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory");
  return v;
}
inline void wr32(uintptr_t a, uint32_t v) { __asm__ volatile("str %w0, [%1]" ::"r"(v), "r"(a) : "memory"); }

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

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[320];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoInput: %s\n", line);
}

void stage(int32_t value, const char *what)
{
  piano_input_stage = value;
  note("%s %d: %s", value < 0 ? "FAILED at stage" : "stage", value < 0 ? -value : value, what);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

void keyNames(uint8_t keys, char *out, size_t bytes)
{
  size_t used = 0;
  out[0] = 0;
  for (uint8_t bit = 1; bit & kKeysAll; bit = uint8_t(bit << 1))
    if ((keys & bit) && used < bytes) used += size_t(snprintf(out + used, bytes - used, "%s%s", used ? "+" : "", keyName(bit)));
}

// machdep.piano_input_sim: reads the number of simulated presses accepted; a root write arms one (KeySim.h's value).
int sysctlSim(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  IOLockLock(gSimLock);
  int v = int(gSim.presses);
  IOLockUnlock(gSimLock);
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  IOLockLock(gSimLock);
  const SimResult r = gSim.arm(gArgs.sim != 0, v, nowMs());
  const uint32_t presses = gSim.presses, refused = gSim.refused;
  IOLockUnlock(gSimLock);
  uint8_t keys = 0;
  uint32_t ms = 0;
  char names[32];
  if (r == SimResult::ok && decodeSim(v, &keys, &ms)) {
    __atomic_store_n(&gSimPending, 1u, __ATOMIC_RELEASE);
    keyNames(keys, names, sizeof names);
    note("sim %u: %s down for %u ms (machdep.piano_input_sim): from the next sample the same path as a PMIC press (debounce, power "
         "key, HID); the PMIC itself is not read for it", presses, names, ms);
    return 0;
  }
  note("sim: value %#x %s (%u refused)", unsigned(v), simResultName(r), refused);
  return r == SimResult::off ? EPERM : r == SimResult::busy ? EBUSY : EINVAL;
}

void registerSim()
{
  gSimLock = IOLockAlloc();
  if (!gSimLock) {
    note("piano-input-sim=1: no lock: machdep.piano_input_sim not registered");
    return;
  }
  // Filled in at run time rather than by SYSCTL_OID's static initializer: its parent and handler are signed pointers on arm64e.
  gOidSim.oid_parent = &sysctl__machdep_children;
  gOidSim.oid_number = OID_AUTO;
  gOidSim.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
  gOidSim.oid_arg1 = nullptr;
  gOidSim.oid_arg2 = 0;
  gOidSim.oid_name = "piano_input_sim";
  gOidSim.oid_handler = sysctlSim;
  gOidSim.oid_fmt = "I";
  gOidSim.oid_descr = "PianoInput: a simulated key press (ms | keys << 16; root, piano-input-sim=1)";
  gOidSim.oid_version = SYSCTL_OID_VERSION;
  gOidSim.oid_refcnt = 0;
  sysctl_register_oid(&gOidSim);
  note("piano-input-sim=1: machdep.piano_input_sim registered (root writes ms | keys << 16, %u..%u ms; 0 keys = the power key): a "
       "test's press, the same path as a PMIC sample after the register read", kSimMinMs, kSimMaxMs);
}

// The simulated keys for the sample taken now (0 without piano-input-sim).
uint8_t simHeld(uint64_t ms)
{
  if (!gSimLock) return 0;
  IOLockLock(gSimLock);
  const uint8_t keys = gSim.held(ms);
  IOLockUnlock(gSimLock);
  return keys;
}

void simReset()
{
  if (!gSimLock) return;
  IOLockLock(gSimLock);
  const bool was = gSim.active(nowMs());
  gSim.reset();
  IOLockUnlock(gSimLock);
  if (was) note("sim: the simulated press ended by the system sleep");
}

// The SPMI arbiter's three windows, and SpmiObserver.h's Io over them.
Region gCore, gCnfg, gObsv;

uintptr_t windowBase(Window w) { return w == Window::core ? gCore.va : w == Window::cnfg ? gCnfg.va : gObsv.va; }
uint32_t ioRd(void *, Window w, uint32_t offset) { return rd32(windowBase(w) + offset); }
void ioWr(void *, Window w, uint32_t offset, uint32_t value) { wr32(windowBase(w) + offset, value); }
void ioDelay(void *, unsigned us) { IODelay(us); }
const Io gIo = {nullptr, ioRd, ioWr, ioDelay};

const char *resultName(ReadResult r) { return r == ReadResult::ok ? "ok" : r == ReadResult::error ? "error" : "timeout"; }

constexpr uint64_t kSpmiChnls = 0x0c500000;   // the arbiter v7 owner channels (PianoPower's writes, docs/power-irq.md 2.4)
constexpr uint32_t kChnlStride = 0x1000;
// One owner-channel write of one PMIC register byte over the APID's mapped chnls page: the data, the command and the poll in one
// hold of the SPMI lock every kext shares (PianoPower's chnlWrite is the established shape).
bool chnlsWrite8(uintptr_t va, uint8_t reg, uint8_t value, uint32_t *status)
{
  const pianospmi::Result r = pianospmi::write([va](uint32_t off) { return rd32(va + off); },
                                               [va](uint32_t off, uint32_t v) { wr32(va + off, v); },
                                               [](unsigned us) { IODelay(us); }, reg, &value, 1, status);
  return r == pianospmi::Result::ok;
}

}  // namespace

// ------------------------------------------------------------------------------------------------------ the HID device
// An IOHIDDevice subclass (UPSTREAM) with what a device says about itself taken from HidReports.h's DeviceInfo.
class PianoHIDDevice : public IOHIDDevice {
  OSDeclareDefaultStructors(PianoHIDDevice)

public:
  Kind fKind = Kind::buttons;

  IOReturn newReportDescriptor(IOMemoryDescriptor **descriptor) const override;
  OSString *newTransportString() const override { return OSString::withCString("SPMI"); }
  OSString *newManufacturerString() const override { return OSString::withCString("UniXNU"); }
  OSString *newProductString() const override { return OSString::withCString(deviceInfo(fKind).product); }
  OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(kVendorId, 32); }
  OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).productId, 32); }
  OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x50490000u | unsigned(fKind), 32); }
  OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).usagePage, 32); }
  OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(deviceInfo(fKind).usage, 32); }
};

OSDefineMetaClassAndStructors(PianoHIDDevice, IOHIDDevice)

IOReturn PianoHIDDevice::newReportDescriptor(IOMemoryDescriptor **descriptor) const
{
  const DeviceInfo &info = deviceInfo(fKind);
  *descriptor = IOBufferMemoryDescriptor::withBytes(info.descriptor, info.descriptorBytes, kIODirectionNone);
  return *descriptor ? kIOReturnSuccess : kIOReturnNoMemory;
}

// ------------------------------------------------------------------------------------------------------------ the service
class PianoInput : public IOService {
  OSDeclareDefaultStructors(PianoInput)

  PianoHIDDevice *fButtons = nullptr;
  IONotifier *fPublished = nullptr;
  int fPonApid = -1, fGpioApid = -1;
  Debounce fFilter;
  uint8_t fDown = 0, fSent = 0, fPon = 0, fGpio = 0;
  uint64_t fSamples = 0, fStartMs = 0;
  uint32_t fReadErrors = 0, fEdges = 0, fReports = 0, fSendErrors = 0;
  // the PMIC periph interrupt (piano-input-irq=1, default; Buttons.h): SPI 746 and the two APIDs' accumulator pages
  Region fChnls[2] = {};                        // [0] PON's, [1] GPIO6's owner-channel page (kAcc* registers)
  pianoirq::SpiLine fLine = {};                 // the summary line, level high, storm-guarded
  pianoirq::MissGuard fMiss = pianoirq::missGuard(3);
  volatile uint32_t fIrqLive = 0;               // the thread polls while this is 0 (attach refused, storm, misses, =0)
  volatile uint64_t fIrqEntries = 0;            // handler entries that found a key (kicks the thread; the wake counts as irq)
  uint64_t fIrqEntriesAtCheck = 0;              // fIrqEntries at the last latched key edge (irqSilentEdge's comparison)
  // the power key with PianoPolicy (PowerKey.h)
  PowerKey fPower;
  IOService *fPolicy = nullptr;   // PianoPolicy, looked up at each power key press until found, then kept
  uint32_t fPolicyTaken = 0, fPolicyPassed = 0;
  bool fStartedDark = false;
  // system sleep: the poll thread parks between kOff and kOn
  IOLock *fLock = nullptr;
  bool fRunning = false, fSleepWanted = false, fParked = false, fWentOff = false;
  uint32_t fSleeps = 0;

  bool probeKeys();
  bool publishButtons();
  bool attachIrq();
  void irqAudit();
  void poll();
  void send(uint8_t keys);
  IOService *policy();
  void askPolicy(uint32_t heldMs, uint8_t report);
  bool park();
  void describe(uint64_t seconds);
  static void pollThread(void *self, wait_result_t);
  static void spmiIrqHandler(void *self);
  static bool eventServicePublished(void *target, void *refCon, IOService *service, IONotifier *notifier);

public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn setPowerState(unsigned long state, IOService *device) override;
};

OSDefineMetaClassAndStructors(PianoInput, IOService)

IOService *PianoInput::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoInput::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  note("start: piano-input=%u mask %#x: power, vol-, vol+ over SPMI, %s: 10 ms while a key is busy and for a second after, %s every "
       "%u ms otherwise%s, debounce %u ms", gArgs.level, gArgs.mask, gArgs.irq ? "the PMIC periph summary interrupt (SPI 746) wakes "
       "the poll thread" : "polled", gArgs.irq ? "at rest a wait of at most 100 ms (kIrqGuardMs) without it" : "polled",
       gArgs.idle, gArgs.irq || gArgs.idle > kPollMs ? "" : ": not adaptive", kDebounceMs);
  setProperty("piano-input", gArgs.level, 32);
  if (!probeKeys() || !publishButtons()) {
    setProperty("piano-input-stage", uint64_t(uint32_t(piano_input_stage)), 32);
    return true;   // stays attached and does nothing more
  }
  attachIrq();   // any refusal (and piano-input-irq=0) leaves fIrqLive 0: the polled loop as always
  gDarkIdle.start(pianodark::kSlotPowerKey, inputDarkChanged, nullptr);   // piano-dark-idle bit 3 (machdep.piano_dark_idle)
  if (gArgs.dark > gArgs.idle && gDisplay.start(nullptr, nullptr))
    note("piano-input-dark=%u: every %u ms while idle with the display off (NativeGopDisplay's messages)", gArgs.dark, gArgs.dark);
  stage(5, "poll thread");
  fStartMs = nowMs();
  fLock = IOLockAlloc();
  thread_t thread = nullptr;
  if (!fLock || kernel_thread_start(pollThread, this, &thread) != KERN_SUCCESS) {
    stage(-5, "poll thread: kernel_thread_start");
    return true;
  }
  thread_deallocate(thread);
  fRunning = true;
  if (gArgs.sim) registerSim();
  registerService();
  stage(6, "running: the keys go to macOS as consumer usages Power 0x30, Volume Increment 0xE9, Volume Decrement 0xEA");
  setProperty("piano-input-stage", uint64_t(uint32_t(piano_input_stage)), 32);
  note("power key: %s; system sleep: the poll thread parks while suspended (power tree joined: %#x)",
       gArgs.mask & kKeyPower ? "held back for PianoPolicy while its service is there (a press under 1.5 s goes to it on the release, "
                                "a longer one to macOS), else reported as it happens"
                              : "masked (piano-input-mask): neither macOS nor PianoPolicy gets it",
       pianopower::join(this));
  return true;
}

// Stages 1-3: the arbiter, the two key peripherals' APIDs, and their registers once (proof that the reads work).
bool PianoInput::probeKeys()
{
  stage(1, "map the SPMI arbiter (core 0x0c400000, cnfg 0x0c42d000, obsv 0x0c440000)");
  if (!mapRegion(gCore, kSpmiCore, kSpmiCoreBytes) || !mapRegion(gCnfg, kSpmiCnfg, kSpmiCnfgBytes) ||
      !mapRegion(gObsv, kSpmiObsv, kSpmiObsvBytes)) {
    stage(-1, "cannot map the SPMI arbiter");
    return false;
  }
  stage(2, "SPMI arbiter v7 and the APIDs of PON (PPID 0x013) and PM8550 GPIO6 (PPID 0x18d)");
  const Arbiter arbiter = spmiArbiter(gIo);
  note("SPMI arbiter version %08x, %u peripherals%s", arbiter.version, arbiter.count, arbiter.v7 ? "" : ": not the v7 layout");
  if (!arbiter.v7) {
    stage(-2, "not an SPMI arbiter v7: nothing read");
    return false;
  }
  const Apid pon = spmiFindApid(gIo, arbiter, kPonPpid), gpio = spmiFindApid(gIo, arbiter, kVolUpGpioPpid);
  note("PON (SID 0 0x1300) APID %d owner EE %u; GPIO6 (SID 1 0x8d00) APID %d owner EE %u", pon.apid, pon.owner, gpio.apid, gpio.owner);
  if (pon.apid < 0 || gpio.apid < 0) {
    stage(-2, "a key peripheral is not in the APID map");
    return false;
  }
  fPonApid = pon.apid;
  fGpioApid = gpio.apid;

  stage(3, "raw key registers, read once");
  struct Raw {
    const char *what;
    int apid;
    uint8_t reg, value;
    ReadResult result;
    uint32_t status;
  } raw[] = {
    {"PON type", fPonApid, kRegType, 0, ReadResult::timeout, 0},
    {"PON subtype", fPonApid, kRegSubtype, 0, ReadResult::timeout, 0},
    {"PON rt", fPonApid, kRegRtStatus, 0, ReadResult::timeout, 0},
    {"GPIO6 type", fGpioApid, kRegType, 0, ReadResult::timeout, 0},
    {"GPIO6 subtype", fGpioApid, kRegSubtype, 0, ReadResult::timeout, 0},
    {"GPIO6 rt", fGpioApid, kRegRtStatus, 0, ReadResult::timeout, 0},
    {"GPIO6 mode", fGpioApid, kRegGpioMode, 0, ReadResult::timeout, 0},
    {"GPIO6 enable", fGpioApid, kRegGpioEnable, 0, ReadResult::timeout, 0},
  };
  char line[300];
  size_t used = 0;
  line[0] = 0;
  for (Raw &r : raw) {
    r.result = spmiRead8(gIo, r.apid, r.reg, &r.value, &r.status);
    if (used < sizeof line) {
      if (r.result == ReadResult::ok)
        used += size_t(snprintf(line + used, sizeof line - used, "%s%s [%02x] %02x", used ? ", " : "", r.what, r.reg, r.value));
      else
        used += size_t(snprintf(line + used, sizeof line - used, "%s%s [%02x] %s (status %08x)", used ? ", " : "", r.what, r.reg,
                                resultName(r.result), r.status));
    }
  }
  note("raw: %s", line);
  // The two peripherals' interrupt configuration as the firmware left it (read only): the facts a PMIC-arbiter interrupt path
  // would start from (docs/power-irq.md). LATCHED/PENDING set without an enable would show the latch works on its own.
  const struct {
    const char *name;
    int apid;
  } peripherals[] = {{"PON", fPonApid}, {"GPIO6", fGpioApid}};
  for (const auto &peripheral : peripherals) {
    static const uint8_t kIrqRegs[] = {kRegIntSetType, kRegIntPolarityHigh, kRegIntPolarityLow, kRegIntEnable, kRegIntLatched,
                                       kRegIntPending};
    static const char *const kIrqNames[] = {"type", "pol-high", "pol-low", "enabled", "latched", "pending"};
    used = 0;
    line[0] = 0;
    for (unsigned i = 0; i < sizeof kIrqRegs; ++i) {
      uint8_t value = 0;
      uint32_t status = 0;
      const ReadResult result = spmiRead8(gIo, peripheral.apid, kIrqRegs[i], &value, &status);
      if (used < sizeof line)
        used += size_t(result == ReadResult::ok
                         ? snprintf(line + used, sizeof line - used, "%s%s [%02x] %02x", used ? ", " : "", kIrqNames[i], kIrqRegs[i], value)
                         : snprintf(line + used, sizeof line - used, "%s%s [%02x] %s", used ? ", " : "", kIrqNames[i], kIrqRegs[i],
                                    resultName(result)));
    }
    note("irq registers %s: %s", peripheral.name, line);
  }
  if (raw[2].result != ReadResult::ok || raw[5].result != ReadResult::ok) {
    stage(-3, "the key status registers (PON 0x1310, GPIO6 0x8d10) cannot be read");
    return false;
  }
  fPon = raw[2].value;
  fGpio = raw[5].value;
  const uint8_t keys = decodeKeys(fPon, fGpio);
  note("keys now: power %s, vol- %s, vol+ %s (PON [10] %02x bits 7/6, GPIO6 [10] %02x bit 0 active low)%s",
       keys & kKeyPower ? "DOWN" : "up", keys & kKeyVolumeDown ? "DOWN" : "up", keys & kKeyVolumeUp ? "DOWN" : "up", fPon, fGpio,
       keys ? "; a key down now is reported only after it has been up once" : "");
  note("power key source: PMK8550 pon_pwrkey IRQ_TYPE_EDGE_BOTH, PON INT_RT_STS bit 7 (KPDPWR, active high); polling the same level");
  return true;
}

// The PMIC periph interrupt (piano-input-irq=1, default; the header above, docs/power-irq.md 2.4): the summary line attached
// first (a press with the accumulators enabled but no handler would have ArmCpu disable the line at the GIC for good), then the
// peripherals' stale key latches cleared and their key interrupts enabled over the owner channels (every write verified by its
// readback), then the arbiter's per-APID accumulators turned on and their words cleared. Any refusal leaves fIrqLive 0: the
// thread runs the 10/%u ms polls it always ran, and no PMIC register has been written before the point of refusal.
bool PianoInput::attachIrq()
{
  if (!gArgs.irq) {
    note("irq: piano-input-irq=0: the keys polled (10 ms busy, %u ms idle) as always", gArgs.idle);
    return false;
  }
  const int apids[2] = {fPonApid, fGpioApid};
  for (unsigned i = 0; i < 2; ++i)
    if (!mapRegion(fChnls[i], kSpmiChnls + uint64_t(kChnlStride) * uint32_t(apids[i]), 0x200)) {
      note("irq: the %s accumulator page does not map: polled", i ? "GPIO6" : "PON");
      return false;
    }
  const uint32_t spi = pianoirq::pdcSpi(pianoirq::kPdcSpmiArbiter), id = pianoirq::intid(spi);
  const IOReturn r = fLine.attach(id, false, spmiIrqHandler, this);
  const uint32_t rb = fLine.readback;
  note("irq: SPMI periph summary SPI %u (INTID %u, level) %s (%#x): readback %#x (group 1 %u, enabled %u, edge %u, priority %#x), "
       "router %#llx; %s", spi, id, r == kIOReturnSuccess ? "attached" : "NOT attached", r, rb, rb & 1, (rb >> 1) & 1, (rb >> 2) & 1,
       (rb >> 8) & 0xff, (unsigned long long)fLine.router, r == kIOReturnSuccess ? "keys will wake the poll thread" : "polled instead");
  if (r != kIOReturnSuccess) return false;
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t en = 0, latched = 0;
    uint32_t status = 0;
    if (spmiRead8(gIo, apids[i], kRegIntEnable, &en, &status) != ReadResult::ok ||
        spmiRead8(gIo, apids[i], kRegIntLatched, &latched, &status) != ReadResult::ok) {
      note("irq: the %s interrupt registers cannot be read (status %08x): polled", i ? "GPIO6" : "PON", status);
      return false;
    }
    if (const uint8_t stale = latched & kAccKeys[i]) {   // a latch left over (the boot, a wake press): clear before enabling
      if (!chnlsWrite8(fChnls[i].va, kRegIntClear, stale, &status) ||
          (spmiRead8(gIo, apids[i], kRegIntLatched, &latched, &status) != ReadResult::ok || (latched & kAccKeys[i]))) {
        note("irq: the %s key latch cannot be cleared (status %08x): polled", i ? "GPIO6" : "PON", status);
        return false;
      }
    }
    if ((en & kAccKeys[i]) != kAccKeys[i]) {
      if (!chnlsWrite8(fChnls[i].va, kRegIntEnable, uint8_t(kAccKeys[i]), &status)) {
        note("irq: the %s key interrupts cannot be enabled (status %08x): polled", i ? "GPIO6" : "PON", status);
        return false;
      }
      if (spmiRead8(gIo, apids[i], kRegIntEnable, &en, &status) != ReadResult::ok || (en & kAccKeys[i]) != kAccKeys[i]) {
        note("irq: the %s key interrupts read back %02x, wanted %02x (status %08x): polled", i ? "GPIO6" : "PON", en,
             kAccKeys[i], status);
        return false;
      }
    }
    const uintptr_t va = fChnls[i].va;
    if (!(rd32(va + kAccEnable) & kAccEnableBit)) {
      wr32(va + kAccEnable, kAccEnableBit);
      if (!(rd32(va + kAccEnable) & kAccEnableBit)) {
        note("irq: the %s accumulator does not enable: polled", i ? "GPIO6" : "PON");
        return false;
      }
    }
    if (const uint32_t word = rd32(va + kAccStatus)) wr32(va + kAccClear, word);
    note("irq: %s (APID %d): key interrupts %#02x enabled, latches clear, accumulator on (en %08x, status %08x)", i ? "GPIO6" : "PON",
         apids[i], kAccKeys[i], rd32(va + kAccEnable), rd32(va + kAccStatus));
  }
  __atomic_store_n(&fIrqLive, 1u, __ATOMIC_RELEASE);
  return true;
}

// The summary line's entry (primary interrupt context; PianoDwc3's coreInterrupt is the shape): each accumulator word found set
// is cleared -- the line deasserts (Buttons.h accEntry; only our key enables are ours, but any bit left set would hold it) --
// and a key word kicks the poll thread. An entry with nothing to clear is a stray for the line's storm guard, whose trip the
// thread answers at its next wake (fLine.live() false: polled from then on).
void PianoInput::spmiIrqHandler(void *self)
{
  PianoInput *input = static_cast<PianoInput *>(self);
  bool key = false, cleared = false;
  for (unsigned i = 0; i < 2; ++i) {
    const uintptr_t va = input->fChnls[i].va;
    uint32_t clear = 0;
    if (accEntry(rd32(va + kAccStatus), kAccKeys[i], &clear)) key = true;
    if (clear) {
      wr32(va + kAccClear, clear);
      cleared = true;
    }
  }
  __asm__ volatile("dsb sy" ::: "memory");
  if (key) {
    __atomic_add_fetch(&input->fIrqEntries, 1, __ATOMIC_RELEASE);
    pianoirq::kick(&gInputKick);
  } else if (!cleared && input->fLine.stray()) {
    __atomic_store_n(&input->fIrqLive, 0u, __ATOMIC_RELEASE);
  }
}

// The interrupt's audit, thread side, at every wake while it is live (after the sample): the peripherals' key latches are read
// and cleared over the owner channels (Linux's ack after the handler; the EN stays on), and a latched key edge the handler
// never answered is a miss -- fMiss counts three in a row and puts the old polled loop back. A delivered edge resets the run;
// no key latched counts nothing (the guard wait then stands in for a line that never delivers, kIrqGuardMs).
void PianoInput::irqAudit()
{
  const int apids[2] = {fPonApid, fGpioApid};
  const uint64_t entries = __atomic_load_n(&fIrqEntries, __ATOMIC_ACQUIRE);
  bool latchedKey = false, silent = false;
  for (unsigned i = 0; i < 2; ++i) {
    uint8_t latched = 0;
    uint32_t status = 0;
    if (spmiRead8(gIo, apids[i], kRegIntLatched, &latched, &status) != ReadResult::ok) continue;
    if (const uint8_t bit = latched & kAccKeys[i]) {
      latchedKey = true;
      if (!chnlsWrite8(fChnls[i].va, kRegIntClear, bit, &status))
        note("irq: the %s latch cannot be cleared (status %08x)", i ? "GPIO6" : "PON", status);
      silent = irqSilentEdge(true, entries, &fIrqEntriesAtCheck);
    }
  }
  if (!latchedKey) return;
  if (silent) {
    if (fMiss.miss()) {
      __atomic_store_n(&fIrqLive, 0u, __ATOMIC_RELEASE);
      fLine.disable();
      note("irq: off (%u latched key edges in a row the summary never answered; %llu entries, %llu strays): the keys polled "
           "(10 ms busy, %u ms idle) from now on", fMiss.limit, fIrqEntries, fLine.strays, gArgs.idle);
    }
  } else {
    fMiss.delivered();
    fIrqEntriesAtCheck = entries;
  }
}

// Stage 4: the buttons' IOHIDDevice under this service: OSTypeAlloc, init, attach, start (UPSTREAM).
bool PianoInput::publishButtons()
{
  stage(4, "HID device: Consumer Control (Power, Volume Increment, Volume Decrement)");
  PianoHIDDevice *hid = OSTypeAlloc(PianoHIDDevice);
  if (hid) hid->fKind = Kind::buttons;
  if (!hid || !hid->init(nullptr)) {
    OSSafeReleaseNULL(hid);
    stage(-4, "HID device: init");
    return false;
  }
  hid->setProperty(kIOHIDBuiltInKey, true);
  if (!hid->attach(this)) {
    OSSafeReleaseNULL(hid);
    stage(-4, "HID device: attach");
    return false;
  }
  if (!hid->start(this)) {
    hid->detach(this);
    OSSafeReleaseNULL(hid);
    stage(-4, "HID device: IOHIDDevice::start");
    return false;
  }
  fButtons = hid;
  note("HID device %s: vendor %#x product %#x, usage %#x/%#x, %u-byte descriptor, registry ID %#llx", deviceInfo(Kind::buttons).product,
       kVendorId, kProductButtons, deviceInfo(Kind::buttons).usagePage, deviceInfo(Kind::buttons).usage,
       deviceInfo(Kind::buttons).descriptorBytes, hid->getRegistryEntryID());
  // IOHIDEventDriver on the device's IOHIDInterface is what turns the reports into key events: say when it is there.
  if (OSDictionary *matching = IOService::serviceMatching("IOHIDEventService")) {
    fPublished = IOService::addMatchingNotification(gIOFirstPublishNotification, matching, eventServicePublished, this, nullptr);
    matching->release();
  }
  return true;
}

bool PianoInput::eventServicePublished(void *, void *, IOService *service, IONotifier *)
{
  for (IOService *provider = service->getProvider(); provider; provider = provider->getProvider())
    if (OSDynamicCast(PianoHIDDevice, provider)) {
      IOService *interface = service->getProvider();
      note("event service %s published on %s of %s: macOS has the keys", service->getMetaClass()->getClassName(),
           interface ? interface->getMetaClass()->getClassName() : "-", deviceInfo(static_cast<PianoHIDDevice *>(provider)->fKind).product);
      break;
    }
  return true;
}

void PianoInput::pollThread(void *self, wait_result_t)
{
  PianoInput *input = static_cast<PianoInput *>(self);
  note("poll thread running (APIDs %d and %d%s)", input->fPonApid, input->fGpioApid,
       __atomic_load_n(&input->fIrqLive, __ATOMIC_ACQUIRE) ? ", the keys wake it from the PMIC periph summary" : "");
  uint64_t nextDescribe = 15000;
  PollPlan plan(gArgs.idle);
  pianoirq::WakeStats wakes = pianoirq::wakeStats(pianoirq::wakeLogMs());
  uint32_t fastWakes = 0, guardWakes = 0;
  for (;;) {
    if (input->park()) {   // woken from a system sleep: the keys read afresh, as at start
      input->fFilter.resetAfterSleep();
      input->fPower.reset();
      simReset();
      plan = PollPlan(gArgs.idle);
      input->fMiss.delivered();   // the suspend period's edges were the kernel's; the run starts again
      input->fIrqEntriesAtCheck = __atomic_load_n(&input->fIrqEntries, __ATOMIC_ACQUIRE);
      note("wake %u: polling again; the keys are read afresh (a key down now is reported only after it has been up once)",
           input->fSleeps);
    }
    input->poll();
    const uint64_t now = nowMs(), elapsed = now - input->fStartMs;
    if (elapsed >= nextDescribe) {
      input->describe(elapsed / 1000);
      nextDescribe = nextDescribe < 60000 ? 60000 : nextDescribe + 300000;
    }
    const bool irqLive = __atomic_load_n(&input->fIrqLive, __ATOMIC_ACQUIRE) != 0 && input->fLine.live();
    const bool userDark = gArgs.dark > gArgs.idle && gDisplay.dark();
    uint32_t period = darkIdlePeriod(plan.next(input->fFilter, now), userDark, gArgs.dark, __atomic_load_n(&gInputDark, __ATOMIC_ACQUIRE) != 0);
    period = irqWaitPeriod(period, irqLive);   // at rest the wait is on the interrupt, at most kIrqGuardMs (Buttons.h)
    if (__atomic_exchange_n(&gSimPending, 0u, __ATOMIC_ACQ_REL)) period = kPollMs;   // a simulated press armed: sample it soon
    pianoirq::WakeStats::Window w;
    if (wakes.due(now, &w)) {
      if (irqLive)
        note("idle: %u wakeups in %u s, irq %u (the PMIC periph summary: %llu key entries, %llu strays, %u latched edges never "
             "answered; %u at %u ms while a key was busy, %u at the %u ms guard)", w.wakeups, w.seconds, w.irqs, input->fIrqEntries,
             input->fLine.strays, input->fMiss.total, fastWakes, kPollMs, guardWakes, kIrqGuardMs);
      else
        note("idle: %u wakeups in %u s, irq 0 (polled: %u at %u ms while a key was busy, %u at %u ms idle)", w.wakeups, w.seconds,
             fastWakes, kPollMs, w.wakeups - fastWakes, gArgs.idle);
      fastWakes = guardWakes = 0;
    }
    if (period == kPollMs) ++fastWakes;
    else if (irqLive) ++guardWakes;
    // the sleep: the interrupt's kick (gInputKick's generation moves), a dark-idle kick, or the period (the guard when the
    // line is live and nothing arrived)
    const uint64_t entriesBefore = __atomic_load_n(&input->fIrqEntries, __ATOMIC_ACQUIRE);
    assert_wait_timeout((event_t)&gInputKick, THREAD_UNINT, period, kMillisecondScale);
    const bool kicked = __atomic_exchange_n(&gInputKick, 0u, __ATOMIC_ACQ_REL);
    if (kicked) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
    const bool byIrq = __atomic_load_n(&input->fIrqEntries, __ATOMIC_ACQUIRE) != entriesBefore;
    wakes.count(byIrq ? pianoirq::Woke::irq : kicked ? pianoirq::Woke::kick : pianoirq::Woke::timeout);
    if (irqLive) {
      input->irqAudit();
      if (!input->fLine.live()) {
        __atomic_store_n(&input->fIrqLive, 0u, __ATOMIC_RELEASE);
        note("irq: off (storm: %llu strays, the line disabled at the distributor): the keys polled (10 ms busy, %u ms idle) "
             "from now on", input->fLine.strays, gArgs.idle);
      }
    }
  }
}

void PianoInput::poll()
{
  uint8_t pon = 0, gpio = 0;
  uint32_t status = 0;
  ReadResult result = spmiRead8(gIo, fPonApid, kRegRtStatus, &pon, &status);
  const bool ponValid = result == ReadResult::ok;
  const char *which = "PON 0x1310";
  if (result == ReadResult::ok) {
    result = spmiRead8(gIo, fGpioApid, kRegRtStatus, &gpio, &status);
    which = "GPIO6 0x8d10";
  }
  const bool valid = result == ReadResult::ok;
  const uint8_t sim = simHeld(nowMs());   // piano-input-sim's press (KeySim.h): added to a good sample only
  ++fSamples;
  if (ponValid) fPon = pon;
  if (valid) fGpio = gpio;
  if (!valid && (++fReadErrors <= 5 || fReadErrors % 1000 == 0)) {
    note("read error %u: %s %s (status %08x); unread keys counted as up", fReadErrors, which, resultName(result), status);
  }
  const uint8_t down = fFilter.updateKeys(valid ? kKeysAll : ponValid ? kKeyPower | kKeyVolumeDown : 0,
                                         uint8_t(decodeKeys(pon, gpio) | sim), nowMs());
  if (const uint8_t changed = down ^ fDown) {
    fDown = down;
    for (uint8_t bit = 1; bit & kKeysAll; bit = uint8_t(bit << 1)) {
      if (!(changed & bit)) continue;
      ++fEdges;
      if (gArgs.level >= 2)
        note("key %s %s (PON [10] %02x, GPIO6 [10] %02x)%s%s", keyName(bit), down & bit ? "down" : "up", fPon, fGpio,
             gArgs.mask & bit ? "" : ", masked: not reported", (down & bit) && (sim & bit) ? ", simulated (machdep.piano_input_sim)" : "");
    }
  }
  // The power key (PowerKey.h): with PianoPolicy there at the press it is held back; a short press is PianoPolicy's to take.
  const bool power = down & kKeyPower;
  const bool hold = fPower.starts(power) && (gArgs.mask & kKeyPower) && policy();
  if (hold) {
    fStartedDark = false;
    fPolicy->callPlatformFunction("piano-policy-power-key-start", false, &fStartedDark, nullptr, nullptr, nullptr);
  }
  uint32_t heldMs = 0;
  const uint64_t at = nowMs();
  const uint32_t longs = fPower.longPresses();
  const PowerStep step = fPower.update(power, hold, at, &heldMs, ponValid);
  const uint8_t report = fPower.report(down, uint8_t(gArgs.mask));
  if (step == PowerStep::ask) askPolicy(heldMs, report);
  else if (fPower.longPresses() != longs)
    note("power key: held %u ms: a long press, macOS's (HID Power usage down now, up at the release)", kLongPressMs);
  if (report != fSent) send(report);   // also retries a report that failed
}

// PianoPolicy's service by class (no link dependency): looked up at a power key press until found, then kept (a kext of the
// collection never unloads). Absent (piano-policy=0: it does not probe), the power key is reported as it happens.
IOService *PianoInput::policy()
{
  if (fPolicy) return fPolicy;
  OSDictionary *match = IOService::serviceMatching("PianoPolicy");
  fPolicy = match ? IOService::copyMatchingService(match) : nullptr;
  OSSafeReleaseNULL(match);
  if (fPolicy) note("power key: PianoPolicy found: a press under %u ms is asked of it on the release (docs/policy.md 5.1)", kLongPressMs);
  return fPolicy;
}

// A held-back short press ended: PianoPolicy takes it (sleep now, or a display wake), else macOS gets the Power usage down and up now.
void PianoInput::askPolicy(uint32_t heldMs, uint8_t report)
{
  const IOReturn r = fPolicy ? fPolicy->callPlatformFunction("piano-policy-power-key", false, reinterpret_cast<void *>(uintptr_t(heldMs)),
                                                             reinterpret_cast<void *>(uintptr_t(fStartedDark)), nullptr, nullptr)
                             : kIOReturnUnsupported;
  if (r == kIOReturnSuccess) {
    ++fPolicyTaken;
    note("power key: short press %u ms: PianoPolicy took it", heldMs);
    return;
  }
  ++fPolicyPassed;
  note("power key: short press %u ms: macOS's (HID Power usage)", heldMs);
  send(uint8_t(report | kKeyPower));
  send(report);
}

// setPowerState(kOff) asks the poll thread to stop; it parks here, between two samples, until kOn. True after a park (a wake).
bool PianoInput::park()
{
  if (!__atomic_load_n(&fSleepWanted, __ATOMIC_ACQUIRE)) return false;
  IOLockLock(fLock);
  const bool parking = fSleepWanted;
  if (parking) {
    fParked = true;
    IOLockWakeup(fLock, &fParked, false);
    while (fSleepWanted) IOLockSleep(fLock, &fSleepWanted, THREAD_UNINT);
    fParked = false;
  }
  IOLockUnlock(fLock);
  return parking;
}

// docs/power.md 4: off = the poll thread parked (nothing of this driver is powered: the PMIC keys are the kernel's while suspended);
// on = the thread polls again. Synchronous both ways: the park is at most one poll period away (piano-input-idle, <= 200 ms).
IOReturn PianoInput::setPowerState(unsigned long state, IOService *)
{
  if (!fRunning) return pianopower::kAckNow;
  if (state == pianopower::kOff) {
    IOLockLock(fLock);
    __atomic_store_n(&fSleepWanted, true, __ATOMIC_RELEASE);
    uint64_t deadline = 0;
    clock_interval_to_deadline(500, kMillisecondScale, &deadline);
    while (!fParked && IOLockSleepDeadline(fLock, &fParked, deadline, THREAD_UNINT) != THREAD_TIMED_OUT) {
    }
    const bool parked = fParked;
    IOLockUnlock(fLock);
    fWentOff = true;
    note("sleep %u: %s; power key presses %u short (PianoPolicy took %u, macOS %u), %u long", ++fSleeps,
         parked ? "the poll thread is parked (the kernel reads the power key while suspended)"
                : "the poll thread did not park within 500 ms (it parks at its next sample)",
         fPower.shortPresses(), fPolicyTaken, fPolicyPassed, fPower.longPresses());
    return pianopower::kAckNow;
  }
  if (!fWentOff) return pianopower::kAckNow;   // the power tree's first kOn (pianopower::join)
  fWentOff = false;
  IOLockLock(fLock);
  __atomic_store_n(&fSleepWanted, false, __ATOMIC_RELEASE);
  IOLockWakeup(fLock, &fSleepWanted, false);
  IOLockUnlock(fLock);
  return pianopower::kAckNow;
}

void PianoInput::send(uint8_t keys)
{
  gPerfInput.notify(pianoperf::kButtons);
  IOBufferMemoryDescriptor *report = IOBufferMemoryDescriptor::withBytes(&keys, kButtonsReportBytes, kIODirectionNone);
  const IOReturn rc = report ? fButtons->handleReport(report) : kIOReturnNoMemory;
  OSSafeReleaseNULL(report);
  ++fReports;
  if (rc == kIOReturnSuccess) fSent = keys;   // else the next sample tries again
  if (rc != kIOReturnSuccess && ++fSendErrors > 5 && fSendErrors % 1000) return;   // a failing report: the first 5, then every 1000th
  if (gArgs.level >= 2 || rc != kIOReturnSuccess)
    note("report %u: %02x (power %u, vol+ %u, vol- %u) handleReport %#x", fReports, keys, keys & kKeyPower ? 1 : 0,
         keys & kKeyVolumeUp ? 1 : 0, keys & kKeyVolumeDown ? 1 : 0, rc);
}

// Bring-up: is the thread alive, and who is attached to the buttons' IOHIDInterface (IOHIDEventDriver, and its user clients).
void PianoInput::describe(uint64_t seconds)
{
  note("alive at %llu s: %llu samples, %u read errors, %u key edges, %u reports, keys %02x, PON [10] %02x, GPIO6 [10] %02x, %s "
       "(%llu key entries, %llu strays, %u latched edges never answered)", seconds, fSamples, fReadErrors, fEdges, fReports, fDown,
       fPon, fGpio, __atomic_load_n(&fIrqLive, __ATOMIC_ACQUIRE) ? "irq live" : "polled", fIrqEntries, fLine.strays, fMiss.total);
  char lockLine[300];   // the SPMI lock every kext shares (PianoSpmi.h): ours, then every kext's (two lines: ours are 320 bytes)
  pianospmi::format(lockLine, sizeof lockLine, PianoSpmiLineOurs);
  note("%s", lockLine);
  pianospmi::format(lockLine, sizeof lockLine, PianoSpmiLineAll);
  note("%s", lockLine);
  OSIterator *interfaces = fButtons->getChildIterator(gIOServicePlane);
  while (OSObject *object = interfaces ? interfaces->getNextObject() : nullptr) {
    IOService *interface = OSDynamicCast(IOService, object);
    if (!interface) continue;
    OSIterator *drivers = interface->getChildIterator(gIOServicePlane);
    unsigned n = 0;
    while (OSObject *child = drivers ? drivers->getNextObject() : nullptr) {
      IOService *driver = OSDynamicCast(IOService, child);
      unsigned users = 0;
      OSIterator *clients = driver ? driver->getClientIterator() : nullptr;
      while (OSObject *client = clients ? clients->getNextObject() : nullptr) users += OSDynamicCast(IOUserClient, client) != nullptr;
      OSSafeReleaseNULL(clients);
      note("buttons: %s -> %s, %u user client(s)", interface->getMetaClass()->getClassName(), child->getMetaClass()->getClassName(), users);
      ++n;
    }
    if (!n) note("buttons: %s has no client (no event driver: the keys go nowhere)", interface->getMetaClass()->getClassName());
    OSSafeReleaseNULL(drivers);
  }
  OSSafeReleaseNULL(interfaces);
}
