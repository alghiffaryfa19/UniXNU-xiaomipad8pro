// SPDX-License-Identifier: GPL-2.0-or-later
// PianoPolicy: piano's laptop-class policy for native macOS 27 (backlog B2 cover/keyboard/power key, B5 Low Power Mode), so that
// the drivers stay mechanisms. It owns no hardware: it reads what the other drivers publish, decides (Policy.h, host-tested) and
// tells IOPMrootDomain, PianoThermal and PianoA830 through their public calls. docs/policy.md is the page. Inert without
// piano-policy (the service does not even probe).
//
// Inputs (no link to the drivers it watches but PianoThermal's breadcrumb; services found by class):
//   PianoKeyboard     piano-keyboard-hall (0 closed, 1 open), -attached, -status (gpio95), each change a
//                     kIOMessageServicePropertyChange to interested clients (this one)
//   IOPMPowerSource   ExternalConnected (PianoPower's AppleSmartBattery, piano-power-ps=1); kIOPMMessageBatteryStatusHasChanged
//   NativeGopDisplay  piano-display-power (every power change since 2026-11-11), a kIOMessageServicePropertyChange per change: the
//                     display is an event, no polling (docs/policy.md 5.6). Its piano-display-power-messages (or a message seen) says
//                     so; a NativeGopDisplay without either (an older KC) is read every 5 s while a keyboard wake could come (the
//                     hold-off's timing), and that fallback is logged once
//   machdep.piano_policy_energy   The agent mirrors both powerd Energy Mode flags in one write (bit 0 Low Power, bit 1 High Power).
//                     machdep.piano_policy_lpm and machdep.piano_policy_hpm still read and write the individual flags.
//   PianoThermal      piano-thermal-profiles: the highest profile mode it takes (3 = High Power; absent = 2)
//   machdep.piano_sleep (k27 0062)   "on" = system sleep exists (piano-sleep=1), and its wake mask; read once at start. A kernel
//                     whose OID lacks CTLFLAG_KERN (0062-0064 before 2026-11-12) answers the read with EPERM: then the kernel's own
//                     boot arguments piano-sleep / piano-sleep-wake (Policy.h resolveSleep)
//   PianoA830         piano-gpu-ceiling-clients: >= 2, a ceiling slot per caller (docs/policy.md 5.3): ours is client 1
//   piano_thermal_state (PianoThermal, a library of the descriptor)   its protection state, only while PianoA830 has no slots
//                     (the one GPU ceiling slot shared with PianoThermal's passive trip)
// Outputs (level 2):
//   IOPMrootDomain    receivePowerNotification: kIOPMClamshellClosed / Opened (with piano-policy-lid=1), kIOPMEnableClamshell /
//                     kIOPMDisableClamshell (closing sleeps or only locks), kIOPMSetACAdaptorConnected (the power source, so its
//                     clamshell rules see it), kIOPMSleepNow (the power key); requestUserActive (display wake: cover open, power
//                     key with the display off, gpio95, AMD motion with the display off and the cover detached)
//   PianoThermal      callPlatformFunction("piano-thermal-profile", mode): 1 Power Saver with Low Power Mode, 0 its own choice
//   PianoA830         callPlatformFunction("piano-gpu-ceiling", kHz, client): Power Saver's ceiling (342 MHz), 0 clears; only
//                     when PianoA830's own maximum is above it. With PianoA830's slots client 1 (the lowest slot wins: PianoThermal's
//                     passive ceiling stays in force by itself); without them the shared slot (param2 null), never written over
//                     PianoThermal's passive ceiling (the breadcrumb read; since 2026-12-01 its state/report messages wake this
//                     thread and the put-back is at once — the 5 s tick only while a PianoThermal sends none)
// Answers (platform functions on this service, any thread):
//   "piano-policy-power-key-start" param1 = bool *: was the display off when PianoInput debounced the press?
//   "piano-policy-power-key"     param1 = the press in ms, param2 = non-null if it started dark. Success means consumed;
//                                kIOReturnUnsupported sends macOS the HID Power usage.
//   "piano-policy-keyboard-wake" param1 = bool *: PianoKeyboard may arm its gpio95 latch for a system sleep (0062 bit 16);
//                                param2 = bool *: gpio95 may wake the display now
//   "piano-policy-motion-wake"   param1 = const char *reason ("motion"): PianoSensors' AMD reported a moving state while its stream
//                                is armed (piano-sensors-amd=1, its own rate limit); a user-active request is made only with the
//                                display off and the cover detached (Engine::motionWake), Success whatever the rule decided
// Properties: piano-policy, -close (sleep/lock/none), -profile, -gpu-khz, -keyboard-wake, -keyboard-latch, -lpm, -hpm, -changes, each
// change a kIOMessageServicePropertyChange. sysctl machdep.piano_policy: the state, decisions and counters.
// Display-off power key (2026-11-29, docs/policy.md section 13): piano-policy-display-sleep-requests (a counter, with a
// kIOMessageServicePropertyChange named after it): userland (piano-power-settings) runs pmset displaysleepnow and writes
// machdep.piano_policy_display_sleep_served; when the display is still on kDisplayFallbackMs later, the request becomes a kIOPMSleepNow.
// The three choices (machdep.piano_policy_lid_sleep_batt, _lid_sleep_ac, _powerkey_action; root, 0/1) start at the boot arguments below.
// Scheduled wakes (2026-11-29, docs/policy.md section 14; k27 0088 with piano-sleep-sched=1): the platform's PM settings controller
// for the wake calendar keys (WakeByCalendarDate, MaintenanceWakeCalendarDate, SleepServiceWakeCalendarKey, WakeRelativeToSleep),
// registered with IOPMrootDomain as a Mac's RTC driver registers its own; each setting (PmSchedule.h) goes to the kernel's table of
// scheduled wakes through IOPMrootDomain's "piano-sleep-sched", whose earliest entry is the next suspend's timer. Only at level 2
// and only when the kernel answers the query; property piano-policy-sched-settings counts the settings taken.
//
// Boot arguments:
//   piano-policy=1          decisions logged ("would ..."), nothing sent; the platform functions answer kIOReturnUnsupported
//   piano-policy=2          act
//   piano-policy-lid=1      act on the cover (clamshell, clamshell sleep, AC adaptor). Only once the hall polarity is verified
//                           (docs/drivers/keyboard.md 10.3) and with piano-keyboard-lid=0 (else PianoKeyboard tells the clamshell)
//   piano-policy-profile=0  no PianoThermal profile, no GPU ceiling            piano-policy-gpu-mhz=M  Power Saver's GPU ceiling (342)
//   piano-policy-profile=2  Low Power Mode is the only switch: without it Balanced (PianoThermal profile 2) on battery too
//   piano-policy-powerkey=0 the power key stays macOS's                       piano-policy-kbd=0  no display wake by gpio95
//   piano-policy-kbd-holdoff=MS  the display off at least MS before gpio95 counts (1000)
//   piano-policy-lpm=1      Low Power Mode on from boot (machdep.piano_policy_lpm starts at 1): an unattended test's switch
//   piano-policy-display-tick=1  the 5 s display tick of before 2026-11-12 while a keyboard wake could come, messages or not
//   piano-policy-lid-sleep-batt=0  a cover close on battery only locks (display off); default 1: it sleeps (today's rule)
//   piano-policy-powerkey-action=1 a short press with the display on asks for a display sleep (userland), not a system sleep; default 0
//   piano-sleep-sched=1     k27 0088's own: the scheduled wakes (the settings controller above); read here as the kernel reads it
#include "../include/PianoDriverDefaults.h"
#include <IOKit/IOService.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPrivate.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <stdarg.h>
#include "Policy.h"
#include "PmSchedule.h"
#include <PianoGpuAndroidPreset.h>

using namespace pianopolicy;

static_assert(kErrPerm == EPERM && kErrNoEnt == ENOENT, "Policy.h's errno values (resolveSleep)");
static_assert(sizeof(SchedCalendar) == sizeof(IOPMCalendarStruct) && offsetof(SchedCalendar, month) ==
              offsetof(IOPMCalendarStruct, month) && offsetof(SchedCalendar, selector) == offsetof(IOPMCalendarStruct, selector),
              "PmSchedule.h's calendar is IOPMCalendarStruct");
static_assert(kSleepNow == kIOPMSleepNow && kClamshellClosed == kIOPMClamshellClosed && kClamshellOpened == kIOPMClamshellOpened &&
              kDisableClamshell == kIOPMDisableClamshell && kEnableClamshell == kIOPMEnableClamshell && kSetValue == kIOPMSetValue &&
              kSetAcAdaptorConnected == kIOPMSetACAdaptorConnected, "Policy.h's IOPM message values");

extern "C" {
// PianoThermal's protection state (its Policy.h State: 0 normal, 1 warm, 2 passive, 3 critical), set at every policy update.
extern volatile int32_t piano_thermal_state;
// The kernel's sysctl by name (bsd/kern/kern_newsysctl.c).
int kernel_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);
// Post-mortem breadcrumb: 1 started, 2 running.
volatile int32_t piano_policy_stage = 0;
}

namespace {

struct Args {
  uint32_t level, lid, profile, gpuMhz, powerKey, kbd, holdoffMs, lpm, displayTick, keyboardLid, gpuDcvsMax, gpuMaxLevel, thermal,
      thermalGpuMhz, sleep, sleepWake, lidSleepAC, lidSleepBatt, powerKeyAction, sched;
  bool gpuMaxGiven;
};
Args gArgs;

uint32_t bootArg(const char *name, uint32_t fallback, bool *given = nullptr)
{
  uint32_t v = fallback;
  const bool found = PE_parse_boot_argn(name, &v, sizeof v);
  if (given) *given = found;
  return found ? v : fallback;
}
bool rawBootArg(void *, const char *name, uint32_t *value) { return PE_parse_boot_argn(name, value, sizeof *value); }
uint32_t clampArg(uint32_t v, uint32_t lo, uint32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

void readArgs()
{
  gArgs.level = clampArg(bootArg("piano-policy", pianoboot::kDefaultPolicyLevel), 0, 2);
  gArgs.lidSleepAC = bootArg("piano-policy-lid-sleep-ac", 0);
  gArgs.lidSleepBatt = bootArg("piano-policy-lid-sleep-batt", 1) ? 1 : 0;
  gArgs.powerKeyAction = bootArg("piano-policy-powerkey-action", 0) == 1 ? 1 : 0;
  gArgs.lid = bootArg("piano-policy-lid", 1);
  gArgs.profile = bootArg("piano-policy-profile", 2);
  gArgs.gpuMhz = bootArg("piano-policy-gpu-mhz", 342);
  if (gArgs.gpuMhz) gArgs.gpuMhz = clampArg(gArgs.gpuMhz, 160, 1100);
  gArgs.powerKey = bootArg("piano-policy-powerkey", 1);
  gArgs.kbd = bootArg("piano-policy-kbd", 1);
  gArgs.holdoffMs = clampArg(bootArg("piano-policy-kbd-holdoff", 1000), 0, 10000);
  gArgs.lpm = bootArg("piano-policy-lpm", 0) == 1 ? 1 : 0;
  gArgs.displayTick = bootArg("piano-policy-display-tick", 0) == 1 ? 1 : 0;
  // The other drivers' own arguments, read here as they read them (no call needed): PianoKeyboard's clamshell mode, PianoA830's
  // DCVS maximum (342 MHz unless piano-gpu-dcvs-max or piano-gpu-maxlevel is given), PianoThermal's level and passive GPU ceiling.
  gArgs.keyboardLid = bootArg("piano-keyboard-lid", 0);
  bool dcvsGiven = false, levelGiven = false;
  // gpu/throttle1: PianoA830's Android-curve preset (PianoGpuAndroidPreset.h: 1100 MHz / level 14 when no GPU knob is given)
  const uint32_t gpuLevel = bootArg("piano-gpu", pianoboot::kDefaultGpuLevel);
  gArgs.gpuDcvsMax = pianogpu::presetArg(rawBootArg, nullptr, gpuLevel, "piano-gpu-dcvs-max", 342, &dcvsGiven);
  gArgs.gpuMaxLevel = pianogpu::presetArg(rawBootArg, nullptr, gpuLevel, "piano-gpu-maxlevel", 0, &levelGiven);
  gArgs.gpuMaxGiven = (dcvsGiven && gArgs.gpuDcvsMax > gArgs.gpuMhz) || (levelGiven && gArgs.gpuMaxLevel);
  gArgs.thermal = clampArg(bootArg("piano-thermal", pianoboot::kDefaultThermalLevel), 0, 2);
  gArgs.thermalGpuMhz = clampArg(bootArg("piano-thermal-gpu-mhz", 160), 100, 1100);
  // k27 0062's own (its piano_sleep_init): the system sleep state when machdep.piano_sleep refuses our read (resolveSleep).
  gArgs.sleep = bootArg("piano-sleep", 0);
  gArgs.sleepWake = bootArg("piano-sleep-wake", kWakePowerKey);
  gArgs.sched = bootArg("piano-sleep-sched", 0);   // k27 0088's own (the scheduled wakes)
}

void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void note(const char *fmt, ...)
{
  char line[400];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  IOLog("PianoPolicy: %s\n", line);
}

uint64_t nowMs()
{
  uint64_t ns = 0;
  absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
  return ns / 1000000;
}

// A line for the first 64 events of a kind, then every 16th.
bool logged(uint32_t n) { return n <= 64 || n % 16 == 0; }

IOService *copyByClass(const char *name)
{
  OSDictionary *match = IOService::serviceMatching(name);
  if (!match) return nullptr;
  IOService *s = IOService::copyMatchingService(match);
  match->release();
  return s;
}

int numberProperty(IOService *s, const char *key)
{
  if (!s) return -1;
  OSObject *o = s->copyProperty(key);
  int r = -1;
  if (OSNumber *n = OSDynamicCast(OSNumber, o)) r = int(n->unsigned32BitValue());
  else if (OSBoolean *b = OSDynamicCast(OSBoolean, o)) r = b->isTrue() ? 1 : 0;
  OSSafeReleaseNULL(o);
  return r;
}

// ---------------------------------------------------------------------------------------------------------------- sysctls
volatile uint32_t gLidArm;
volatile uint32_t gLidSleepAC;   // machdep.piano_policy_lid_sleep_ac: the AC opt-in, from piano-policy-lid-sleep-ac at start
volatile uint32_t gLidSleepBatt = 1;       // machdep.piano_policy_lid_sleep_batt: 1 a battery close sleeps (today), 0 display off only
volatile uint32_t gPowerKeyAction;         // machdep.piano_policy_powerkey_action: 0 sleep (today), 1 display off
volatile uint32_t gDisplaySleepServed;     // machdep.piano_policy_display_sleep_served: piano-power-settings' count of requests it served
uint32_t gEnergyFlags;           // both powerd flags, updated and consumed as a single snapshot
IOLock *gStatusLock;
char gStatus[1280] = "starting\n";
void kickFromSysctl();

int sysctlStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
  char buf[sizeof gStatus];
  IOLockLock(gStatusLock);
  strlcpy(buf, gStatus, sizeof buf);
  IOLockUnlock(gStatusLock);
  return SYSCTL_OUT(req, buf, strlen(buf) + 1);
}

int sysctlEnergy(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = int(__atomic_load_n(&gEnergyFlags, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (uint32_t(v) > kEnergyMask) return EINVAL;
  if (__atomic_exchange_n(&gEnergyFlags, uint32_t(v), __ATOMIC_ACQ_REL) != uint32_t(v)) kickFromSysctl();
  return 0;
}

int sysctlEnergyBit(struct sysctl_oid *oidp, struct sysctl_req *req, uint32_t bit)
{
  int v = (__atomic_load_n(&gEnergyFlags, __ATOMIC_ACQUIRE) & bit) != 0;
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v != 0 && v != 1) return EINVAL;
  const uint32_t before = v ? __atomic_fetch_or(&gEnergyFlags, bit, __ATOMIC_ACQ_REL)
                            : __atomic_fetch_and(&gEnergyFlags, ~bit, __ATOMIC_ACQ_REL);
  if (((before & bit) != 0) != (v != 0)) kickFromSysctl();
  return 0;
}

int sysctlLpm(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  return sysctlEnergyBit(oidp, req, kEnergyLow);
}

int sysctlHpm(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  return sysctlEnergyBit(oidp, req, kEnergyHigh);
}

int sysctlLidArm(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v=int(__atomic_load_n(&gLidArm,__ATOMIC_ACQUIRE));
  const int err=sysctl_handle_int(oidp,&v,0,req);
  if (err || !req->newptr) return err;
  if (v!=0 && v!=1) return EINVAL;
  __atomic_store_n(&gLidArm,uint32_t(v),__ATOMIC_RELEASE);
  note("sleep-contract1: lid sleep %s by explicit runtime gate",v?"armed":"disarmed");
  kickFromSysctl();
  return 0;
}

// The AC lid demand-sleep opt-in at run time (one boot can test both AC behaviours; the owner can choose without a new profile).
int sysctlLidSleepAC(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = int(__atomic_load_n(&gLidSleepAC, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v != 0 && v != 1) return EINVAL;
  __atomic_store_n(&gLidSleepAC, uint32_t(v), __ATOMIC_RELEASE);
  note("sleep-contract1: AC lid demand-sleep %s by the runtime switch (real AC preserved)", v ? "opted in" : "off");
  kickFromSysctl();
  return 0;
}

// The battery close choice (piano-power-settings writes it from its plist; 0/1 root).
int sysctlLidSleepBatt(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = int(__atomic_load_n(&gLidSleepBatt, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v != 0 && v != 1) return EINVAL;
  if (__atomic_exchange_n(&gLidSleepBatt, uint32_t(v), __ATOMIC_ACQ_REL) != uint32_t(v)) {
    note("lid choice on battery: %s (runtime switch)", v ? "sleep" : "display off");
    kickFromSysctl();
  }
  return 0;
}

// The power key's short press at run time: 0 sleep, 1 display off.
int sysctlPowerKeyAction(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = int(__atomic_load_n(&gPowerKeyAction, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  if (v != 0 && v != 1) return EINVAL;
  if (__atomic_exchange_n(&gPowerKeyAction, uint32_t(v), __ATOMIC_ACQ_REL) != uint32_t(v))
    note("power key short press: %s (runtime switch)", v ? "display off" : "sleep");
  return 0;
}

// piano-power-settings' count of the display-sleep requests it served (any value it writes; only shown in the status).
int sysctlDisplaySleepServed(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
  int v = int(__atomic_load_n(&gDisplaySleepServed, __ATOMIC_ACQUIRE));
  const int err = sysctl_handle_int(oidp, &v, 0, req);
  if (err || !req->newptr) return err;
  __atomic_store_n(&gDisplaySleepServed, uint32_t(v), __ATOMIC_RELEASE);
  kickFromSysctl();
  return 0;
}

// Policy sysctls are registered at start. Filled in at run time rather
// than by SYSCTL_OID's static initializer: its parent and handler are signed pointers on arm64e.
struct sysctl_oid gOidStatus, gOidEnergy, gOidLpm, gOidHpm, gOidLidArm, gOidLidSleepAC, gOidLidSleepBatt, gOidPowerKeyAction, gOidDisplayServed;

}  // namespace

SYSCTL_DECL(_machdep);

namespace {
void fillOid(struct sysctl_oid &o, const char *name, uint32_t kind,
             int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *), const char *fmt, const char *descr)
{
  o.oid_parent = &sysctl__machdep_children;
  o.oid_number = OID_AUTO;
  o.oid_kind = static_cast<int>(kind | CTLFLAG_OID2);
  o.oid_arg1 = nullptr;
  o.oid_arg2 = 0;
  o.oid_name = name;
  o.oid_handler = handler;
  o.oid_fmt = fmt;
  o.oid_descr = descr;
  o.oid_version = SYSCTL_OID_VERSION;
  o.oid_refcnt = 0;
}
}  // namespace

class PianoPolicy;
static PianoPolicy *gPolicy;

// ---------------------------------------------------------------------------------------------------------------- the service
class PianoPolicy : public IOService {
  OSDeclareDefaultStructors(PianoPolicy)

 public:
  IOService *probe(IOService *provider, SInt32 *score) override;
  bool start(IOService *provider) override;
  IOReturn callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2, void *param3,
                                void *param4) override;
  enum : uint32_t { kKeyboard = 1, kPower = 2, kLpm = 4, kRoot = 8, kService = 16, kDisplay = 32 };   // what woke the thread (log)
  void kick(uint32_t bits);

 private:
  enum : uintptr_t { kRefKeyboard = 1, kRefPower = 2, kRefOther = 3, kRefDisplay = 4, kRefThermal = 5 };

  static void threadMain(void *self, wait_result_t);
  static bool published(void *target, void *ref, IOService *service, IONotifier *notifier);
  static IOReturn interest(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t size);
  static IOReturn rootInterest(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t size);
  static IOReturn pmSetting(OSObject *target, const OSSymbol *type, OSObject *value, uintptr_t refcon);
  void setupSchedule();
  void run();
  void adoptDisplay(IOService *service);
  IOService *copyDisplay(bool *marked);
  Inputs gather(bool readProfiles);
  void perform(const Actions &a, const Inputs &in, bool fromThread);
  Result call(const char *service, const char *function, uint32_t value);
  Result gpuCall(uint32_t khz, uint32_t *client);
  void describe(const Inputs &in, const View &v);
  void publishView(const View &v, const Inputs &in);

  Config fConfig;
  Engine fEngine{Config()};
  IOLock *fLock = nullptr;
  uint32_t fPending = 0;
  IOService *fKeyboard = nullptr, *fPowerSource = nullptr, *fGpu = nullptr, *fThermal = nullptr;   // retained once found
  IONotifier *fThermalInterest = nullptr;
  // NativeGopDisplay (the panel's): retained once found, its messages listened to; one with piano-display-power-messages replaces
  // one without (D6's second instance shares the class and publishes no display power). Under fDisplayLock, which no handler takes.
  IOLock *fDisplayLock = nullptr;
  IOService *fDisplay = nullptr;
  IONotifier *fDisplayInterest = nullptr;
  bool fDisplayMarked = false;
  volatile uint32_t fDisplayMessages = 0;   // piano-display-power messages received
  volatile uint32_t fThermalMessages = 0;   // PianoThermal's state/report messages received (2026-12-01: no GPU tick while they come)
  bool fDisplayPollLogged = false;
  volatile uint32_t fLidOpens = 0, fRootClamshell = 0, fRootClamshellSeen = 0;
  uint64_t fStatusEvent = 0;   // display generation in the high word, gpio95 rise count in the low word
  uint32_t fStatusRisesSeen = 0;
  bool fSleepOn = false;
  uint32_t fWakeMask = 0;
  // Counters.
  uint32_t fInputChanges = 0, fRootSent = 0, fUserActive = 0, fProfileCalls = 0, fGpuCalls = 0, fKeys = 0, fKbdWakes = 0, fChanges = 0,
           fMotionWakes = 0;
  volatile uint32_t fDisplayRequests = 0, fDisplayFellBack = 0;   // the display-off power key's requests, and the ones that became a sleep
  Inputs fLast;
  bool fHaveLast = false;
  View fLastView;
  bool fHaveView = false;
  bool fProfileMissingLogged = false, fGpuMissingLogged = false;
  int fGpuSlotsLogged = -1;   // the piano-gpu-ceiling-clients last named on the console
  // Scheduled wakes (k27 0088): the settings controller's handle, and the settings it saw / the kernel took / it refused.
  OSObject *fSchedHandle = nullptr;
  volatile uint32_t fSchedSettings = 0, fSchedTaken = 0, fSchedRefused = 0;
};

OSDefineMetaClassAndStructors(PianoPolicy, IOService)

namespace {
void kickFromSysctl()
{
  if (gPolicy) gPolicy->kick(PianoPolicy::kLpm);
}
}

IOService *PianoPolicy::probe(IOService *provider, SInt32 *score)
{
  readArgs();
  if (!gArgs.level || !OSDynamicCast(IOPlatformExpertDevice, provider)) return nullptr;
  return IOService::probe(provider, score);
}

bool PianoPolicy::start(IOService *provider)
{
  if (!IOService::start(provider)) return false;
  fLock = IOLockAlloc();
  fDisplayLock = IOLockAlloc();
  gStatusLock = IOLockAlloc();
  if (!fLock || !fDisplayLock || !gStatusLock) {
    note("FAILED: no lock");
    return false;
  }
  __atomic_store_n(&gLidArm,bootArg("piano-policy-lid-arm",1)?1u:0u,__ATOMIC_RELEASE);
  fConfig.act = gArgs.level >= 2;
  fConfig.lid = gArgs.lid != 0;
  fConfig.lidSleepAC = gArgs.lidSleepAC == 1;
  fConfig.lidSleepBattery = gArgs.lidSleepBatt != 0;
  fConfig.powerKeyDisplayOff = gArgs.powerKeyAction == 1;
  __atomic_store_n(&gLidSleepBatt, fConfig.lidSleepBattery ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gPowerKeyAction, fConfig.powerKeyDisplayOff ? 1u : 0u, __ATOMIC_RELEASE);
  __atomic_store_n(&gLidSleepAC, fConfig.lidSleepAC ? 1u : 0u, __ATOMIC_RELEASE);
  note("sleep-contract1: AC lid demand-sleep %s (real AC preserved)", fConfig.lidSleepAC ? "opted in" : "off");
  fConfig.lidConflict = gArgs.keyboardLid != 0;
  fConfig.profile = gArgs.profile != 0;
  fConfig.lpmOnly = gArgs.profile == 2;
  fConfig.gpuKhz = gArgs.gpuMhz * 1000u;
  fConfig.gpuNeeded = gArgs.gpuMaxGiven;
  fConfig.thermalOwnsGpu = gArgs.thermal >= 2;
  fConfig.thermalGpuKhz = gArgs.thermalGpuMhz * 1000u;
  fConfig.powerKey = gArgs.powerKey != 0;
  fConfig.keyboard = gArgs.kbd != 0;
  fConfig.holdoffMs = gArgs.holdoffMs;
  fConfig.displayTick = gArgs.displayTick != 0;
  fEngine = Engine(fConfig);
  // System sleep and its wake mask, as the kernel has them (k27 0062; absent before it; from the boot arguments when a kernel
  // whose OID lacks CTLFLAG_KERN refuses the read: resolveSleep).
  char sleep[640] = {};   // 0062's string is at most 512 bytes
  size_t len = sizeof sleep - 1;
  const int err = kernel_sysctlbyname("machdep.piano_sleep", sleep, &len, nullptr, 0);
  const SleepSource sleepFrom = resolveSleep(err, sleep, gArgs.sleep, gArgs.sleepWake, &fSleepOn, &fWakeMask);
  note("start: piano-policy=%u (%s), cover %s, profile %s, GPU ceiling %u MHz (%s), power key %s, keyboard wake %s (hold-off %u ms)",
       gArgs.level, fConfig.act ? "acting" : "decisions only: nothing sent",
       !fConfig.lid ? "not acted on (piano-policy-lid=0)" : fConfig.lidConflict ? "NOT acted on: piano-keyboard-lid is set" : "acted on",
       fConfig.lpmOnly ? "on (Low Power Mode is the only switch)" : fConfig.profile ? "on" : "off", gArgs.gpuMhz,
       !gArgs.gpuMhz ? "none" : fConfig.gpuNeeded ? "PianoA830's own maximum is above it" : "a no-op: PianoA830's own maximum is 342 MHz",
       fConfig.powerKey ? "on" : "off", fConfig.keyboard ? "on" : "off", fConfig.holdoffMs);
  const char *const state = fSleepOn ? "on" : "off (piano-sleep=1 turns it on)";
  const char *const wakeKey = fWakeMask & kWakePowerKey ? "power key" : "-";
  const char *const wakeLid = fWakeMask & kWakeLid ? ", cover open" : ", NO cover-open wake";
  const char *const wakeKbd = fWakeMask & kWakeKeyboard ? ", keyboard" : "";
  switch (sleepFrom) {
    case SleepSource::kernel:
      note("system sleep: %s, wake mask %#x (%s%s%s); machdep.piano_sleep: %.120s", state, fWakeMask, wakeKey, wakeLid, wakeKbd, sleep);
      break;
    case SleepSource::bootArgs:
      // (one console line: at most 255 characters)
      note("system sleep: %s, wake mask %#x (%s%s%s) from the boot arguments (machdep.piano_sleep: error %d, EPERM: its OID lacks "
           "CTLFLAG_KERN, k27 0062-0064 before 2026-11-12)", state, fWakeMask, wakeKey, wakeLid, wakeKbd, err);
      break;
    case SleepSource::absent:
      note("system sleep: machdep.piano_sleep absent (error %d, ENOENT: a kernel before k27 0062): no sleep, the cover only locks", err);
      break;
    case SleepSource::unreadable:
      note("system sleep: machdep.piano_sleep unreadable (error %d): taken as no sleep, the cover only locks", err);
      break;
  }
  if (fConfig.thermalOwnsGpu)
    note("PianoThermal at level 2 writes a GPU ceiling at its passive trip: with PianoA830's slots ours is client 1 (the lowest wins), "
         "without them ours is never written over its passive one");
  if (fConfig.displayTick)
    note("piano-policy-display-tick=1: the display read every 5 s while a keyboard wake could come, even with its messages (the "
         "behaviour before 2026-11-12)");
  if (gArgs.lpm) {
    __atomic_store_n(&gEnergyFlags, kEnergyLow, __ATOMIC_RELEASE);
    note("piano-policy-lpm=1: Low Power Mode on from boot (machdep.piano_policy_lpm=0 turns it off)");
  }
  gPolicy = this;
  fillOid(gOidStatus, "piano_policy", CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED, sysctlStatus, "A",
          "PianoPolicy: inputs, decisions and counters");
  fillOid(gOidLpm, "piano_policy_lpm", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlLpm, "I",
          "PianoPolicy: macOS Low Power Mode (0/1)");
  fillOid(gOidLidArm,"piano_policy_lid_arm",CTLTYPE_INT|CTLFLAG_RW|CTLFLAG_LOCKED,sysctlLidArm,"I","Explicit lid sleep gate; physical polarity observation first");
  sysctl_register_oid(&gOidLidArm);
  fillOid(gOidLidSleepAC, "piano_policy_lid_sleep_ac", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlLidSleepAC, "I",
          "PianoPolicy: AC lid demand-sleep opt-in (0/1; piano-policy-lid-sleep-ac at boot)");
  sysctl_register_oid(&gOidLidSleepAC);
  note("machdep.piano_policy_lid_sleep_ac registered (%u)", __atomic_load_n(&gLidSleepAC, __ATOMIC_ACQUIRE));
  fillOid(gOidLidSleepBatt, "piano_policy_lid_sleep_batt", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlLidSleepBatt, "I",
          "PianoPolicy: battery cover close sleeps (1) or only turns the display off (0); piano-policy-lid-sleep-batt at boot");
  sysctl_register_oid(&gOidLidSleepBatt);
  note("machdep.piano_policy_lid_sleep_batt registered (%u)", __atomic_load_n(&gLidSleepBatt, __ATOMIC_ACQUIRE));
  fillOid(gOidPowerKeyAction, "piano_policy_powerkey_action", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlPowerKeyAction, "I",
          "PianoPolicy: power key short press: 0 sleep, 1 display off; piano-policy-powerkey-action at boot");
  sysctl_register_oid(&gOidPowerKeyAction);
  note("machdep.piano_policy_powerkey_action registered (%u)", __atomic_load_n(&gPowerKeyAction, __ATOMIC_ACQUIRE));
  fillOid(gOidDisplayServed, "piano_policy_display_sleep_served", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlDisplaySleepServed, "I",
          "PianoPolicy: display-sleep requests piano-power-settings served (written by it)");
  sysctl_register_oid(&gOidDisplayServed);
  sysctl_register_oid(&gOidStatus);
  sysctl_register_oid(&gOidLpm);
  fillOid(gOidHpm, "piano_policy_hpm", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlHpm, "I",
          "PianoPolicy: macOS High Power Mode (0/1)");
  sysctl_register_oid(&gOidHpm);
  fillOid(gOidEnergy, "piano_policy_energy", CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED, sysctlEnergy, "I",
          "PianoPolicy: the agent's Energy Mode snapshot (bit 0 Low Power, bit 1 High Power)");
  sysctl_register_oid(&gOidEnergy);
  setProperty("piano-policy", gArgs.level, 32);
  setupSchedule();
  // The services watched: their appearance (now or later) is an event; PianoKeyboard, the power source and NativeGopDisplay are also
  // listened to (each change of theirs a message: no polling).
  static const char *const kWatched[] = {"PianoKeyboard", "IOPMPowerSource", "NativeGopDisplay", "PianoThermal", "PianoA830"};
  for (unsigned i = 0; i < sizeof kWatched / sizeof kWatched[0]; ++i) {
    OSDictionary *match = IOService::serviceMatching(kWatched[i]);
    if (!match) continue;
    const uintptr_t ref = i == 0 ? kRefKeyboard : i == 1 ? kRefPower : i == 2 ? kRefDisplay : i == 3 ? kRefThermal : kRefOther;
    IOService::addMatchingNotification(gIOPublishNotification, match, &PianoPolicy::published, this, reinterpret_cast<void *>(ref));
    match->release();
  }
  if (IOPMrootDomain *root = getPMRootDomain()) root->registerInterest(gIOGeneralInterest, &PianoPolicy::rootInterest, this, nullptr);
  registerService();
  kick(kService);   // the first turn, whatever is published yet
  thread_t t = nullptr;
  if (kernel_thread_start(&PianoPolicy::threadMain, this, &t) != KERN_SUCCESS) {
    note("FAILED: no thread");
    return true;
  }
  thread_deallocate(t);
  piano_policy_stage = 1;
  return true;
}

void PianoPolicy::kick(uint32_t bits)
{
  IOLockLock(fLock);
  fPending |= bits;
  IOLockWakeup(fLock, &fPending, false);
  IOLockUnlock(fLock);
}

bool PianoPolicy::published(void *target, void *ref, IOService *service, IONotifier *)
{
  PianoPolicy *self = static_cast<PianoPolicy *>(target);
  const uintptr_t which = reinterpret_cast<uintptr_t>(ref);
  if (which == kRefDisplay) {
    self->adoptDisplay(service);
    self->kick(kDisplay);
    return true;
  }
  IOService **slot = which == kRefKeyboard ? &self->fKeyboard
                   : which == kRefPower ? &self->fPowerSource
                   : which == kRefThermal ? &self->fThermal
                                          : nullptr;
  if (slot && !__atomic_load_n(slot, __ATOMIC_ACQUIRE)) {
    service->retain();
    IOService *empty = nullptr;
    if (__atomic_compare_exchange_n(slot, &empty, service, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      service->registerInterest(gIOGeneralInterest, &PianoPolicy::interest, self, ref);
      note("watching %s (%s)", service->getMetaClass()->getClassName(),
           which == kRefKeyboard ? "the cover" : which == kRefPower ? "the power source" : "its state and report messages wake this thread");
    } else {
      service->release();
    }
  }
  self->kick(which == kRefKeyboard ? kKeyboard : which == kRefPower ? kPower : kService);
  return true;
}

IOReturn PianoPolicy::interest(void *target, void *ref, UInt32 type, IOService *provider, void *arg, vm_size_t)
{
  PianoPolicy *self = static_cast<PianoPolicy *>(target);
  if (reinterpret_cast<uintptr_t>(ref) == kRefKeyboard && type == kIOMessageServicePropertyChange) {
    // Count accepted lid opens and gpio95 rises before worker kicks can coalesce.
    const char *name = static_cast<const char *>(arg);
    if (name && !strcmp(name, "piano-keyboard-hall") && numberProperty(provider, "piano-keyboard-hall") == 1)
      __atomic_add_fetch(&self->fLidOpens, 1u, __ATOMIC_ACQ_REL);
    if (name && !strcmp(name, "piano-keyboard-status") && numberProperty(provider, "piano-keyboard-status") == 1) {
      // PianoKeyboard publishes on one thread. Capture the rise and display epoch together.
      const uint32_t rises = uint32_t(__atomic_load_n(&self->fStatusEvent, __ATOMIC_RELAXED)) + 1;
      const uint64_t generation = __atomic_load_n(&self->fDisplayMessages, __ATOMIC_ACQUIRE);
      __atomic_store_n(&self->fStatusEvent, (generation << 32) | rises, __ATOMIC_RELEASE);
    }
    self->kick(kKeyboard);
    return kIOReturnSuccess;
  }
  if (reinterpret_cast<uintptr_t>(ref) == kRefDisplay && type == kIOMessageServicePropertyChange) {
    // NativeGopDisplay, inside its gated power change: the property is already set; only counted and the thread woken.
    const char *name = static_cast<const char *>(arg);
    if (name && !strcmp(name, "piano-display-power")) {
      __atomic_add_fetch(&self->fDisplayMessages, 1u, __ATOMIC_ACQ_REL);
      self->kick(kDisplay);
    }
    return kIOReturnSuccess;
  }
  if (reinterpret_cast<uintptr_t>(ref) == kRefPower && type == kIOPMMessageBatteryStatusHasChanged) {
    self->kick(kPower);
    return kIOReturnSuccess;
  }
  if (reinterpret_cast<uintptr_t>(ref) == kRefThermal && type == kIOMessageServicePropertyChange) {
    // PianoThermal (since 2026-12-01): its state changes (ThermalState) and its report (TemperaturesDeciC) — the breadcrumb is
    // read on this kick, the GPU ceiling re-written at once after PianoThermal leaves passive; the 5 s tick is the fallback.
    __atomic_add_fetch(&self->fThermalMessages, 1u, __ATOMIC_ACQ_REL);
    self->kick(kService);
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

IOReturn PianoPolicy::rootInterest(void *target, void *, UInt32 type, IOService *, void *arg, vm_size_t)
{
  PianoPolicy *self = static_cast<PianoPolicy *>(target);
  if (type == kIOPMMessageClamshellStateChange) {
    __atomic_store_n(&self->fRootClamshell, uint32_t(uintptr_t(arg)) & (kClamshellStateBit | kClamshellSleepBit), __ATOMIC_RELEASE);
    __atomic_add_fetch(&self->fRootClamshellSeen, 1u, __ATOMIC_ACQ_REL);
    self->kick(kRoot);
    return kIOReturnSuccess;
  }
  if (type == kIOMessageSystemHasPoweredOn) {
    self->kick(kRoot);   // after a wake: everything read again
    return kIOReturnSuccess;
  }
  return kIOReturnUnsupported;
}

// Scheduled wakes (k27 0088, piano-sleep-sched=1): the PM settings controller for the wake calendar keys, as a Mac's RTC driver has
// it. Registered only when acting (level 2) and when the kernel answers the query (a kernel without 0088, or with the switch off,
// answers Unsupported: nothing is registered and IOPMrootDomain keeps behaving as before, with no controller for these keys).
void PianoPolicy::setupSchedule()
{
  if (gArgs.sched != 1) return;
  IOPMrootDomain *root = getPMRootDomain();
  if (!root || !fSleepOn) {
    note("scheduled wakes: not registered (%s)", root ? "no system sleep on this boot" : "no root domain");
    return;
  }
  const IOReturn q = static_cast<IOService *>(root)->callPlatformFunction("piano-sleep-sched", false, nullptr, nullptr, nullptr, nullptr);
  if (q != kIOReturnSuccess) {
    note("scheduled wakes: the kernel does not take them (%#x: no k27 0088, or piano-sleep-sched off there): not registered", q);
    return;
  }
  if (schedKind(kIOPMSettingAutoWakeCalendarKey) != kSchedAutoWake || schedKind(kIOPMSettingMaintenanceWakeCalendarKey) !=
      kSchedMaintenance || schedKind(kIOPMSettingSleepServiceWakeCalendarKey) != kSchedSleepService ||
      schedKind(kIOPMSettingDebugWakeRelativeKey) != kSchedRelative) {
    note("scheduled wakes: PmSchedule.h's key names are not this SDK's: not registered");
    return;
  }
  if (!fConfig.act) {
    note("scheduled wakes: would register the PM settings controller for the wake calendar (piano-policy=1: decisions only)");
    return;
  }
  const OSSymbol *keys[] = {OSSymbol::withCString(kIOPMSettingAutoWakeCalendarKey),
                            OSSymbol::withCString(kIOPMSettingMaintenanceWakeCalendarKey),
                            OSSymbol::withCString(kIOPMSettingSleepServiceWakeCalendarKey),
                            OSSymbol::withCString(kIOPMSettingDebugWakeRelativeKey), nullptr};
  bool ok = true;
  for (unsigned i = 0; i < 4; ++i) ok = ok && keys[i];
  const IOReturn r = ok ? root->registerPMSettingController(keys, &PianoPolicy::pmSetting, this, 0, &fSchedHandle) : kIOReturnNoMemory;
  for (unsigned i = 0; i < 4; ++i) OSSafeReleaseNULL(keys[i]);
  setProperty("piano-policy-sched-settings", uint64_t(0), 32);
  if (r == kIOReturnSuccess)
    note("scheduled wakes: the PM settings controller for %s, %s, %s and %s is registered: each one goes to the kernel's table "
         "(machdep.piano_sleep_sched), the earliest is the next suspend's timer", kIOPMSettingAutoWakeCalendarKey,
         kIOPMSettingMaintenanceWakeCalendarKey, kIOPMSettingSleepServiceWakeCalendarKey, kIOPMSettingDebugWakeRelativeKey);
  else
    note("scheduled wakes: registerPMSettingController failed (%#x): no scheduled wake is serviced", r);
}

// IOPMrootDomain's call for one setting (setPMSetting: no lock of its held; the caller's thread, powerd's or pmset's). Success when
// the kernel took it (armed, cleared, or a time already past): then IOPMrootDomain's recordRTCAlarm records it as on a Mac.
IOReturn PianoPolicy::pmSetting(OSObject *target, const OSSymbol *type, OSObject *value, uintptr_t)
{
  PianoPolicy *self = OSDynamicCast(PianoPolicy, target);
  if (!self || !type) return kIOReturnBadArgument;
  const uint32_t n = __atomic_add_fetch(&self->fSchedSettings, 1u, __ATOMIC_ACQ_REL);
  const char *key = type->getCStringNoCopy();
  OSData *data = OSDynamicCast(OSData, value);
  OSNumber *number = OSDynamicCast(OSNumber, value);
  const SchedRequest req = schedDecode(key, data ? data->getBytesNoCopy() : nullptr, data ? data->getLength() : 0, number != nullptr,
                                       number ? number->unsigned64BitValue() : 0);
  if (!req.ok) {
    __atomic_add_fetch(&self->fSchedRefused, 1u, __ATOMIC_RELAXED);
    if (logged(n)) note("scheduled wake %u: %s refused: %s", n, key, req.why);
    return kIOReturnBadArgument;
  }
  IOPMrootDomain *root = getPMRootDomain();
  const IOReturn r = root ? static_cast<IOService *>(root)->callPlatformFunction("piano-sleep-sched", false, reinterpret_cast<void *>(uintptr_t(req.kind)),
                                                       reinterpret_cast<void *>(uintptr_t(req.value)), nullptr, nullptr)
                          : kIOReturnNotReady;
  const bool taken = r == kIOReturnSuccess || r == kIOReturnNotReady;   // NotReady: a time already past, nothing armed (as an RTC)
  if (taken) {
    const uint32_t t = __atomic_add_fetch(&self->fSchedTaken, 1u, __ATOMIC_ACQ_REL);
    self->setProperty("piano-policy-sched-settings", uint64_t(t), 32);
  } else {
    __atomic_add_fetch(&self->fSchedRefused, 1u, __ATOMIC_RELAXED);
  }
  if (logged(n))
    note("scheduled wake %u: %s (%s) -> %s %llu: %s", n, key, req.why, schedKindName(req.kind), (unsigned long long)req.value,
         r == kIOReturnSuccess ? (req.value ? "armed" : "cleared") : r == kIOReturnNotReady ? "a time already past: nothing armed" :
         r == kIOReturnUnsupported ? "the kernel's table is off" : "refused by the kernel");
  return taken ? kIOReturnSuccess : kIOReturnError;
}

// A NativeGopDisplay published (or found by class): kept when the slot is empty, or when it says it messages its display power and
// the one kept does not (D6's second instance shares the class). Its interest is registered before the first read of the property,
// so no change between the two is lost.
void PianoPolicy::adoptDisplay(IOService *service)
{
  if (!service) return;
  const bool marked = numberProperty(service, kDisplayMessagesKey) == 1;
  IOLockLock(fDisplayLock);
  if (service == fDisplay || (fDisplay && (fDisplayMarked || !marked))) {
    IOLockUnlock(fDisplayLock);
    return;
  }
  IOService *old = fDisplay;
  IONotifier *oldInterest = fDisplayInterest;
  service->retain();
  fDisplay = service;
  fDisplayMarked = marked;
  fDisplayInterest = service->registerInterest(gIOGeneralInterest, &PianoPolicy::interest, this, reinterpret_cast<void *>(kRefDisplay));
  IOLockUnlock(fDisplayLock);
  if (oldInterest) oldInterest->remove();
  OSSafeReleaseNULL(old);
  if (marked)
    note("watching NativeGopDisplay (the display power: a message per change%s)",
         fConfig.displayTick ? "; piano-policy-display-tick=1 reads it every 5 s as well" : ", no tick");
  else
    note("watching NativeGopDisplay (the display power; it publishes no %s: until one of its messages is seen it is read every 5 s "
         "while a keyboard wake could come)", kDisplayMessagesKey);
}

IOService *PianoPolicy::copyDisplay(bool *marked)
{
  IOLockLock(fDisplayLock);
  IOService *d = fDisplay;
  if (d) d->retain();
  *marked = fDisplayMarked;
  IOLockUnlock(fDisplayLock);
  return d;
}

// Every input, fresh. Cheap: a few registry property reads.
Inputs PianoPolicy::gather(bool readProfiles)
{
  Inputs in;
  IOService *kb = __atomic_load_n(&fKeyboard, __ATOMIC_ACQUIRE);
  in.lidOpens = __atomic_load_n(&fLidOpens, __ATOMIC_ACQUIRE);   // before the Hall read, so a newer open remains pending
  const int hall = numberProperty(kb, "piano-keyboard-hall");
  in.lidSleepArmed=__atomic_load_n(&gLidArm,__ATOMIC_ACQUIRE)!=0;
  in.lidSleepAC = int(__atomic_load_n(&gLidSleepAC, __ATOMIC_ACQUIRE));
  in.lidSleepBattery = int(__atomic_load_n(&gLidSleepBatt, __ATOMIC_ACQUIRE));
  in.powerKeyAction = int(__atomic_load_n(&gPowerKeyAction, __ATOMIC_ACQUIRE));
  in.lid = hall < 0 ? Lid::unknown : hall ? Lid::open : Lid::closed;
  in.attached = numberProperty(kb, "piano-keyboard-attached") == 1;
  IOService *ps = __atomic_load_n(&fPowerSource, __ATOMIC_ACQUIRE);
  const int ext = numberProperty(ps, "ExternalConnected");
  in.power = ext < 0 ? Power::unknown : ext ? Power::external : Power::battery;
  bool marked = false;
  IOService *display = copyDisplay(&marked);
  if (!display) {   // (the publish notification normally finds it first)
    if (IOService *d = copyByClass("NativeGopDisplay")) {
      adoptDisplay(d);
      d->release();
      display = copyDisplay(&marked);
    }
  }
  in.displayChanges = __atomic_load_n(&fDisplayMessages, __ATOMIC_ACQUIRE);
  const int on = numberProperty(display, "piano-display-power");
  OSSafeReleaseNULL(display);
  in.screen = on < 0 ? Screen::unknown : on ? Screen::on : Screen::off;
  in.displayEvents = displayEvents(marked, in.displayChanges);
  in.thermalEvents = __atomic_load_n(&fThermalMessages, __ATOMIC_ACQUIRE) != 0;
  in.sleepOn = fSleepOn;
  in.wakeMask = fWakeMask;
  if (!readProfiles) return in;
  in.setEnergyFlags(__atomic_load_n(&gEnergyFlags, __ATOMIC_ACQUIRE));
  // PianoThermal's highest profile mode (published before its service is registered: a service found has it, or never will).
  IOService *th = __atomic_load_n(&fThermal, __ATOMIC_ACQUIRE);
  if (!th) {
    if (IOService *t = copyByClass("PianoThermal")) {
      if (__atomic_exchange_n(&fThermal, t, __ATOMIC_ACQ_REL)) t->release();
      else {
        fThermalInterest = t->registerInterest(gIOGeneralInterest, &interest, this, reinterpret_cast<void *>(kRefThermal));
        note("watching PianoThermal (its state and report messages wake this thread)");
      }
      th = __atomic_load_n(&fThermal, __ATOMIC_ACQUIRE);
    }
  }
  in.thermalProfiles = thermalProfiles(numberProperty(th, kThermalProfilesKey));
  // PianoA830's slots (published before its service is: a service found has the property, or never will).
  IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
  if (!gpu) {
    if (IOService *g = copyByClass("PianoA830")) {
      if (__atomic_exchange_n(&fGpu, g, __ATOMIC_ACQ_REL)) g->release();
      gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    }
  }
  const int clients = numberProperty(gpu, "piano-gpu-ceiling-clients");
  in.gpuClients = clients > 0 ? uint32_t(clients) : 0;
  // PianoThermal's breadcrumb only while its passive ceiling and ours share one slot.
  const bool shared = !fEngine.gpuOwnSlot() && !gpuOwnSlot(in.gpuClients);
  const int32_t t = fConfig.thermalOwnsGpu && shared ? __atomic_load_n(&piano_thermal_state, __ATOMIC_ACQUIRE) : -1;
  in.thermal = t >= 0 && t <= 3 ? Thermal(t) : Thermal::unknown;
  return in;
}

// PianoThermal's / PianoA830's platform function: taken, the service absent (not published yet, or inert), or no such function.
Result PianoPolicy::call(const char *service, const char *function, uint32_t value)
{
  IOService *s = copyByClass(service);
  if (!s) return Result::absent;
  const IOReturn r = s->callPlatformFunction(function, false, reinterpret_cast<void *>(uintptr_t(value)), nullptr, nullptr, nullptr);
  s->release();
  return r == kIOReturnSuccess ? Result::taken : Result::unsupported;
}

// PianoA830's "piano-gpu-ceiling": the slot from the service called (its piano-gpu-ceiling-clients), so a PianoA830 published after
// the turn's inputs were read still gets client 1; *client is the slot written (kGpuClientShared: param2 null).
Result PianoPolicy::gpuCall(uint32_t khz, uint32_t *client)
{
  IOService *s = copyByClass("PianoA830");
  if (!s) return Result::absent;
  const int clients = numberProperty(s, "piano-gpu-ceiling-clients");
  *client = clients >= 2 ? kGpuClientPolicy : kGpuClientShared;
  const IOReturn r = s->callPlatformFunction("piano-gpu-ceiling", false, reinterpret_cast<void *>(uintptr_t(khz)),
                                             reinterpret_cast<void *>(uintptr_t(*client)), nullptr, nullptr);
  s->release();
  return r == kIOReturnSuccess ? Result::taken : Result::unsupported;
}

void PianoPolicy::perform(const Actions &a, const Inputs &in, bool fromThread)
{
  IOPMrootDomain *root = getPMRootDomain();
  const char *would = fConfig.act ? "" : "would send ";
  for (unsigned i = 0; i < a.n; ++i) {
    const pianopolicy::Action &x = a.a[i];
    switch (x.kind) {
      case Kind::root:
        __atomic_add_fetch(&fRootSent, 1u, __ATOMIC_RELAXED);
        if (fConfig.act && root) root->receivePowerNotification(x.value);
        note("root domain: %s%s (%s)", would, rootName(x.value), x.why);
        break;
      case Kind::userActive:
        __atomic_add_fetch(&fUserActive, 1u, __ATOMIC_RELAXED);
        if (fConfig.act && root) root->requestUserActive(this, x.why);
        note("root domain: %s (%s): the display wakes", fConfig.act ? "user active requested" : "would request user active", x.why);
        break;
      case Kind::displaySleep: {
        // No kernel call puts the display to sleep (no wrangler): the counter property and its message are what piano-power-settings
        // watches (it runs pmset displaysleepnow). The 2 s fallback to a system sleep is Engine::displayCheck's.
        const uint32_t n = __atomic_add_fetch(&fDisplayRequests, 1u, __ATOMIC_ACQ_REL);
        IOLockLock(fLock);
        fEngine.displayRequested(nowMs(), in.displayChanges);
        IOLockUnlock(fLock);
        setProperty("piano-policy-display-sleep-requests", uint64_t(n), 32);
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-policy-display-sleep-requests"));
        note("display sleep requested (%u): %s; piano-power-settings runs pmset displaysleepnow, a system sleep follows after %u ms if the "
             "display stays on", n, x.why, kDisplayFallbackMs);
        kick(kService);   // the worker times the fallback
        break;
      }
      case Kind::thermalProfile: {
        ++fProfileCalls;
        const Result r = fConfig.act ? call("PianoThermal", "piano-thermal-profile", x.value) : Result::taken;
        if (fromThread) fEngine.profileDone(x.value, r);
        if (r == Result::unsupported && !fProfileMissingLogged) {
          fProfileMissingLogged = true;
          note("PianoThermal does not take \"piano-thermal-profile\" (no CPU frequency control: piano-cpufreq < 2, or a PianoThermal "
               "older than docs/policy.md 5.2): its CPU caps stay by the power source; Low Power Mode on external power changes the GPU "
               "ceiling only");
        } else if (r == Result::absent) {
          note("PianoThermal profile %u (%s): no PianoThermal service (inert without piano-thermal / piano-cpufreq)", x.value, x.why);
        } else if (r == Result::taken) {
          note("PianoThermal: %sprofile %u (%s)", would, x.value, x.why);
        }
        break;
      }
      case Kind::gpuCeiling: {
        ++fGpuCalls;
        uint32_t client = x.client;
        const Result r = fConfig.act ? gpuCall(x.value, &client) : Result::taken;
        // The breadcrumb right after the write: only in the shared slot (the put-back's race); our own slot needs none.
        const int32_t after = fConfig.thermalOwnsGpu && client != kGpuClientPolicy
                                ? __atomic_load_n(&piano_thermal_state, __ATOMIC_ACQUIRE) : -1;
        if (r == Result::taken)
          note("PianoA830: %sGPU ceiling %u MHz (%s; %s)", would, x.value / 1000, x.why,
               client == kGpuClientPolicy ? "client 1, the power profile's slot" : "the shared slot");
        else if (!fGpuMissingLogged) {
          fGpuMissingLogged = true;
          note("PianoA830: GPU ceiling %u MHz not taken (%s): asked again when PianoA830 is published",
               x.value / 1000, r == Result::absent ? "no PianoA830 service: inert without piano-gpu=2" : "no \"piano-gpu-ceiling\"");
        }
        if (!fromThread) break;
        const Actions back = fEngine.gpuDone(x.value, r, after >= 0 && after <= 3 ? Thermal(after) : Thermal::unknown, client);
        for (unsigned j = 0; j < back.n; ++j) {   // (the shared slot only: gpuDone puts nothing back in our own)
          const Result rr = fConfig.act ? call("PianoA830", "piano-gpu-ceiling", back.a[j].value) : Result::taken;
          fEngine.gpuRestored(back.a[j].value, rr);
          note("PianoA830: %sGPU ceiling %u MHz (%s)", would, back.a[j].value / 1000, back.a[j].why);
        }
        break;
      }
    }
  }
  (void)in;
}

void PianoPolicy::describe(const Inputs &in, const View &v)
{
  // The cover's decision for each power source (the same view() with the source set), so the choices can be read without moving the
  // charger: a battery stimulus does not exist by rule (PianoPolicy never falsifies AC).
  Inputs onBattery = in, onPower = in;
  onBattery.power = Power::battery;
  onPower.power = Power::external;
  const View vb = view(fConfig, onBattery, fEngine.seenOpen()), vp = view(fConfig, onPower, fEngine.seenOpen());
  IOLockLock(gStatusLock);
  snprintf(gStatus, sizeof gStatus,
           "level %u (%s); cover %s, %sattached; %s; display %s; Low Power Mode %u; High Power Mode %u (PianoThermal profiles <= %u); "
           "sleep %s, wake mask %#x; thermal %s; close: %s "
           "(%s); profile %s (%s); GPU ceiling %u MHz (written %u%s); keyboard wake %u, latch %u; sent: root %u, user-active %u, "
           "profile %u, gpu %u; power keys %u, keyboard wakes %u, input changes %u; display messages %u (%s), tick %u ms; "
           "choices: lid battery %s, lid AC %s, power key %s (set by piano-power-settings|boot args); closing the cover would: on "
           "battery %s (%s), on power %s (%s); display-off requests %u (served %u, fell back %u)\n",
           gArgs.level, fConfig.act ? "acting" : "decisions only", lidName(in.lid), in.attached ? "" : "not ", powerName(in.power),
           screenName(in.screen), in.lpm ? 1u : 0u, in.hpm ? 1u : 0u, in.thermalProfiles, in.sleepOn ? "on" : "off", in.wakeMask,
           thermalName(in.thermal), closeName(v.close), v.closeWhy, profileName(v.profile), v.profileWhy, v.gpuKhz / 1000,
           fEngine.gpuWritten() / 1000,
           fEngine.gpuOwnSlot() ? ", client 1" : fEngine.gpuHeld() ? ", PianoThermal holds the slot" : ", shared slot",
           v.keyboardWake ? 1u : 0u, v.keyboardLatch ? 1u : 0u, __atomic_load_n(&fRootSent, __ATOMIC_RELAXED),
           __atomic_load_n(&fUserActive, __ATOMIC_RELAXED), fProfileCalls, fGpuCalls, __atomic_load_n(&fKeys, __ATOMIC_RELAXED),
           fKbdWakes, fInputChanges, __atomic_load_n(&fDisplayMessages, __ATOMIC_ACQUIRE),
           in.displayEvents ? "events" : "polled", fEngine.tickMs(in),
           sleepChoiceName(lidSleepBattery(fConfig, in)), sleepChoiceName(lidSleepAC(fConfig, in)),
           powerKeyDisplayOff(fConfig, in) ? "display off" : "sleep", closeName(vb.close), vb.closeWhy, closeName(vp.close),
           vp.closeWhy, __atomic_load_n(&fDisplayRequests, __ATOMIC_RELAXED), __atomic_load_n(&gDisplaySleepServed, __ATOMIC_ACQUIRE),
           __atomic_load_n(&fDisplayFellBack, __ATOMIC_RELAXED));
  IOLockUnlock(gStatusLock);
}

void PianoPolicy::publishView(const View &v, const Inputs &in)
{
  const bool first = !fHaveView;
  struct { const char *key; uint64_t now, before; } numbers[] = {
    {"piano-policy-gpu-khz", v.gpuKhz, fLastView.gpuKhz},
    {"piano-policy-keyboard-wake", v.keyboardWake, fLastView.keyboardWake},
    {"piano-policy-keyboard-latch", v.keyboardLatch, fLastView.keyboardLatch},
    {"piano-policy-lpm", in.lpm, fLast.lpm},
    {"piano-policy-hpm", in.hpm, fLast.hpm},
  };
  bool changed = false;
  for (auto &n : numbers)
    if (first || n.now != n.before) {
      setProperty(n.key, n.now, 32);
      changed = true;
    }
  if (first || v.close != fLastView.close) {
    setProperty("piano-policy-close", closeName(v.close));
    changed = true;
  }
  if (first || v.profile != fLastView.profile) {
    setProperty("piano-policy-profile", v.profile == Profile::saver ? "saver" : v.profile == Profile::performance ? "high power" : "balanced");
    changed = true;
  }
  fLastView = v;
  fHaveView = true;
  if (changed) {
    setProperty("piano-policy-changes", uint64_t(++fChanges), 32);
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-policy"));
  }
}

void PianoPolicy::threadMain(void *self, wait_result_t) { static_cast<PianoPolicy *>(self)->run(); }

void PianoPolicy::run()
{
  piano_policy_stage = 2;
  uint32_t tick = 0, clamshellSeen = 0;
  for (;;) {
    IOLockLock(fLock);
    while (!fPending) {
      if (!tick) {
        IOLockSleep(fLock, &fPending, THREAD_UNINT);
        continue;
      }
      uint64_t deadline = 0;
      clock_interval_to_deadline(tick, kMillisecondScale, &deadline);
      if (IOLockSleepDeadline(fLock, &fPending, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) break;
    }
    const uint32_t bits = fPending;
    fPending = 0;
    IOLockUnlock(fLock);

    const uint64_t now = nowMs();
    const uint64_t status = __atomic_load_n(&fStatusEvent, __ATOMIC_ACQUIRE);
    const uint32_t rises = uint32_t(status);
    const Inputs in = gather(true);
    const bool inputsChanged = !fHaveLast || in.lid != fLast.lid || in.attached != fLast.attached || in.power != fLast.power ||
                               in.screen != fLast.screen || in.lpm != fLast.lpm || in.hpm != fLast.hpm ||
                               in.thermalProfiles != fLast.thermalProfiles || in.thermal != fLast.thermal ||
                               in.gpuClients != fLast.gpuClients;
    if (inputsChanged && logged(++fInputChanges))
      note("inputs: cover %s%s, %s, display %s, Low Power Mode %s, High Power Mode %s (PianoThermal profiles <= %u), thermal %s "
           "(change %u)", lidName(in.lid), in.lid == Lid::unknown ? "" : in.attached ? " (attached)" : " (no cover attached)",
           powerName(in.power), screenName(in.screen), in.lpm ? "on" : "off", in.hpm ? "on" : "off", in.thermalProfiles,
           gpuOwnSlot(in.gpuClients) ? "not read (own GPU slot)" : thermalName(in.thermal), fInputChanges);
    if (int(in.gpuClients) != fGpuSlotsLogged && (in.gpuClients || __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE))) {
      fGpuSlotsLogged = int(in.gpuClients);
      if (gpuOwnSlot(in.gpuClients))
        note("PianoA830: %u GPU ceiling slots (piano-gpu-ceiling-clients): Power Saver's ceiling is client 1, the lowest slot wins, so "
             "PianoThermal's passive ceiling stays in force by itself: no breadcrumb read, no GPU tick, no put-back", in.gpuClients);
      else
        note("PianoA830 publishes no piano-gpu-ceiling-clients (one shared slot): Power Saver's ceiling is never written over "
             "PianoThermal's passive one (breadcrumb read, a 5 s tick while ours is in, put back after a race)");
    }
    IOLockLock(fLock);
    const Actions a = fEngine.step(in, now);
    Actions fallback;
    const bool fellBack = fEngine.displayCheck(in, now, fallback);
    IOLockUnlock(fLock);
    perform(a, in, true);
    if (fellBack) {
      __atomic_add_fetch(&fDisplayFellBack, 1u, __ATOMIC_RELAXED);
      note("display-off request not served: sleep instead (the display is still on %u ms after the request; is piano-power-settings running?)",
           kDisplayFallbackMs);
      perform(fallback, in, true);
    }
    // gpio95 rising since the last turn: a display wake if the rules allow it.
    if (rises != fStatusRisesSeen) {
      fStatusRisesSeen = rises;
      Actions out;
      const char *why = "";
      const bool wake = fEngine.keyboardRise(in, now, out, &why, uint32_t(status >> 32));
      if (wake) ++fKbdWakes;
      if (wake || logged(rises)) note("keyboard: gpio95 rising (%u): %s", rises, why);
      perform(out, in, true);
    }
    const uint32_t seen = __atomic_load_n(&fRootClamshellSeen, __ATOMIC_ACQUIRE);
    if (seen != clamshellSeen) {
      clamshellSeen = seen;
      const uint32_t s = __atomic_load_n(&fRootClamshell, __ATOMIC_ACQUIRE);
      if (logged(seen))
        note("root domain says: clamshell %s, closing %s", s & kClamshellStateBit ? "closed" : "open",
             s & kClamshellSleepBit ? "sleeps" : "does not sleep");
    }
    const View v = view(fConfig, in, fEngine.seenOpen());
    if (inputsChanged || !fHaveView || v.close != fLastView.close || v.profile != fLastView.profile)
      if (logged(fInputChanges))
        note("decision: closing the cover: %s (%s); profile %s (%s); GPU ceiling %u MHz; keyboard wake %s, latch %s", closeName(v.close),
             v.closeWhy, profileName(v.profile), v.profileWhy, v.gpuKhz / 1000, v.keyboardWake ? "on" : "off",
             v.keyboardLatch ? "on" : "off");
    publishView(v, in);
    describe(in, v);
    fLast = in;
    fHaveLast = true;
    tick = fEngine.tickMs(in);
    IOLockLock(fLock);
    const uint32_t displayWait = fEngine.displayDeadlineMs(nowMs());   // a display-off request waits for the display
    IOLockUnlock(fLock);
    if (displayWait && (!tick || displayWait < tick)) tick = displayWait;
    if (fEngine.tickWhy(in) == Engine::Tick::displayPoll && !fConfig.displayTick && !fDisplayPollLogged) {
      fDisplayPollLogged = true;   // once a boot
      note("keyboard wake: NativeGopDisplay sends no display-power messages (%s): its piano-display-power is read every %u ms while "
           "the cover is open and attached (the fallback of an older KC)",
           __atomic_load_n(&fDisplay, __ATOMIC_ACQUIRE) ? "no piano-display-power-messages, none seen" : "not found yet",
           Engine::kTickMs);
    }
    (void)bits;
  }
}

IOReturn PianoPolicy::callPlatformFunction(const OSSymbol *functionName, bool waitForFunction, void *param1, void *param2,
                                           void *param3, void *param4)
{
  if (functionName && functionName->isEqualTo("piano-policy-power-key-start")) {
    if (!param1) return kIOReturnBadArgument;
    *static_cast<bool *>(param1) = gather(false).screen == Screen::off;
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-policy-power-key")) {
    const Inputs in = gather(false);
    Actions out;
    const char *why = "";
    const uint32_t held = uint32_t(uintptr_t(param1));
    const Key k = fEngine.powerKey(in, held, out, &why, param2 != nullptr);
    const uint32_t n = __atomic_add_fetch(&fKeys, 1u, __ATOMIC_ACQ_REL);
    if (logged(n))
      note("power key: short press (%u ms), display %s: %s%s", held, screenName(in.screen), why,
           k == Key::passThrough ? " (macOS's HID Power usage)" : "");
    perform(out, in, false);
    return k == Key::passThrough ? kIOReturnUnsupported : kIOReturnSuccess;   // ignored (cover closed) is consumed too
  }
  if (functionName && functionName->isEqualTo("piano-policy-keyboard-wake")) {
    const Inputs in = gather(false);
    const View v = view(fConfig, in, false);
    if (param1) *static_cast<bool *>(param1) = fConfig.act && v.keyboardLatch;
    if (param2) {
      IOLockLock(fLock);
      *static_cast<bool *>(param2) = fConfig.act && v.keyboardWake && fEngine.keyboardHoldoffPassed(in, nowMs());
      IOLockUnlock(fLock);
    }
    return kIOReturnSuccess;
  }
  if (functionName && functionName->isEqualTo("piano-policy-motion-wake")) {
    const Inputs in = gather(false);
    Actions out;
    const char *why = "";
    fEngine.motionWake(in, out, &why);
    const uint32_t n = __atomic_add_fetch(&fMotionWakes, 1u, __ATOMIC_ACQ_REL);
    if (logged(n))
      note("motion: %s from PianoSensors (%u): %s", static_cast<const char *>(param1) ? static_cast<const char *>(param1) : "moving", n,
           why);
    perform(out, in, false);
    return kIOReturnSuccess;
  }
  return IOService::callPlatformFunction(functionName, waitForFunction, param1, param2, param3, param4);
}
