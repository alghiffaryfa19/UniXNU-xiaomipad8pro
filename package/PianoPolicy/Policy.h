// SPDX-License-Identifier: GPL-2.0-or-later
// PianoPolicy's portable part: the laptop-class policy of piano (cover, keyboard, power key, power profile) as a pure state machine,
// host-tested (tests/policy_host.cpp). PianoPolicy.cpp gathers the inputs from the other drivers' published state and carries out
// the actions; docs/policy.md is the page (signals, the table, what each driver adds).
//
// Inputs: the cover's hall sensor and attach bit (PianoKeyboard), the power source (PianoPower's AppleSmartBattery), the display
// power (NativeGopDisplay, a message per change: no polling), macOS Low Power Mode (machdep.piano_policy_lpm, which a userland agent mirrors), whether system sleep
// exists (k27 0062: machdep.piano_sleep "on") with its wake mask, PianoThermal's protection state.
// Outputs: IOPMrootDomain power notifications (the clamshell, clamshell sleep allowed or not, the AC adaptor), user-active
// requests (display wake), sleep now (the power key), PianoThermal's profile, PianoA830's GPU ceiling (client 1 of its slots).
//
// The rules (Ubuntu's, docs/ubuntu-history/device.md 2.2-2.3 and kernel.md 2.3/2.9, as behaviour):
//   cover closed on battery          -> system sleep, only with system sleep on, the cover-open wake armed (piano-sleep-wake bit 2)
//                                       and the cover seen open since boot; else, and on external power, lock only (no sleep)
//                                       (2026-11-29, piano-power-settings: machdep.piano_policy_lid_sleep_batt=0 makes the battery
//                                       close lock only too, "display off"; machdep.piano_policy_lid_sleep_ac=1 makes the AC one sleep)
//   cover opened                     -> clamshell open and a user-active request (the display wakes; from a suspend 0062 wakes)
//   keyboard status (gpio95) rising  -> display wake, only while the display is off, the cover open and attached, and the display
//                                       has been off for the hold-off (1 s); never gpio97 (not an input here at all)
//   AMD motion (PianoSensors'        -> display wake (a user-active request), only while the display is off and the cover detached;
//   "piano-policy-motion-wake")         PianoSensors arms and rate-limits the stream behind piano-sensors-amd=1
//   power key short press            -> display on (or not known): sleep now; display off: display wake; no system sleep, a long
//                                       press, level 1: macOS's own power key (PianoInput's HID usage, as today)
//                                       (2026-11-29: with machdep.piano_policy_powerkey_action=1 a press with the display on asks
//                                       userland for a display sleep instead (Kind::displaySleep), and sleeps the system if the display
//                                       is still on after kDisplayFallbackMs; a press with the cover closed does nothing)
//   Low Power Mode or not on AC      -> Power Saver (PianoThermal's battery caps, the GPU ceiling); on AC without it -> Balanced
//   piano-policy-profile=2 (2026-11-22, the owner: Low Power Mode is the ONE performance switch): Low Power Mode -> Power Saver,
//                                       without it Balanced on battery too (PianoThermal's profile 2; no GPU ceiling)
//   macOS High Power Mode (2026-11-22, Energy Mode step E2: machdep.piano_policy_hpm, the agent mirrors
//   com.apple.system.highpowermode)     -> High Power (PianoThermal's profile 3, whatever the power source; no GPU ceiling) when
//                                       PianoThermal says it takes mode 3 (its piano-thermal-profiles), else Balanced; Low Power
//                                       Mode wins when both read 1 (powerd keeps them exclusive, a transient can show both)
#ifndef PIANO_POLICY_POLICY_H
#define PIANO_POLICY_POLICY_H

#include <stdint.h>

namespace pianopolicy {

enum class Lid : uint8_t { unknown, open, closed };
enum class Power : uint8_t { unknown, battery, external };
enum class Screen : uint8_t { unknown, on, off };
enum class Profile : uint8_t { saver, balanced, performance };
enum class Close : uint8_t { none, sleep, lock };        // what closing the cover does (none: the cover part is off)
enum class Thermal : int8_t { unknown = -1, normal = 0, warm = 1, passive = 2, critical = 3 };   // PianoThermal's Policy.h State
enum class Key : uint8_t { passThrough, sleep, wakeDisplay, displayOff, ignored };   // the power key's short press

// k27 0062's wake sources (piano-sleep-wake).
constexpr uint32_t kWakePowerKey = 1, kWakeLid = 2, kWakeUsb = 4, kWakeVolumeDown = 8, kWakeKeyboard = 16;

// IOPMrootDomain::receivePowerNotification messages (IOKit/pwr_mgt/IOPM.h, IOPMPrivate.h; PianoPolicy.cpp checks the values).
constexpr uint32_t kSleepNow = 1u << 0, kClamshellClosed = 1u << 4, kDisableClamshell = 1u << 6, kEnableClamshell = 1u << 7,
                   kClamshellOpened = 1u << 10, kSetValue = 1u << 16, kSetAcAdaptorConnected = 1u << 18;
// k27 0064: this demand sleep expires with the lid close, just like a battery clamshell sleep.
constexpr uint32_t kLidSleepNow = kSleepNow | (1u << 19);

// PianoThermal's profile call ("piano-thermal-profile", docs/policy.md 5.2): 0 by the power source (as today), 1 Power Saver,
// 2 Balanced, 3 High Power (Energy Mode, docs/policy.md 12); PianoThermal publishes the highest mode it takes as
// piano-thermal-profiles (absent before mode 3 existed: 2).
constexpr uint32_t kThermalAuto = 0, kThermalSaver = 1, kThermalBalanced = 2, kThermalPerformance = 3;
constexpr const char *kThermalProfilesKey = "piano-thermal-profiles";
inline uint32_t thermalProfiles(int property) { return property >= 0 ? uint32_t(property) : kThermalBalanced; }
// machdep.piano_policy_energy accepts both powerd flags in one update. The individual sysctls address the same bits.
constexpr uint32_t kEnergyLow = 1u << 0, kEnergyHigh = 1u << 1, kEnergyMask = kEnergyLow | kEnergyHigh;
// PianoA830's ceiling slots (docs/policy.md 5.3, package/PianoA830/board/PianoGpuCeiling.h): a PianoA830 that publishes
// piano-gpu-ceiling-clients >= 2 keeps one slot per caller and runs the GPU at the lowest; the power profile's is client 1, so
// PianoThermal's passive ceiling (client 0) stays in force whatever is written here: no breadcrumb read, no tick, no put-back.
// Without the property (a PianoA830 from before the slots): the one shared slot and the interim arbitration (Engine::gpu).
constexpr uint32_t kGpuClientShared = 0, kGpuClientPolicy = 1;
inline bool gpuOwnSlot(uint32_t clients) { return clients >= 2; }
// NativeGopDisplay's capability (docs/policy.md 5.6): published true on the panel's service before it registers, it says that each
// change of piano-display-power is messaged (kIOMessageServicePropertyChange, the property's name). Without it (an older KC) a
// message seen proves the same; else the display is polled by the tick (Engine::tickWhy).
constexpr const char *kDisplayMessagesKey = "piano-display-power-messages";
inline bool displayEvents(bool marked, uint32_t messagesSeen) { return marked || messagesSeen > 0; }
// Thresholds of the power key (PianoInput measures the press).
constexpr uint32_t kLongPressMs = 1500;
// A power-key display-sleep request that the display has not followed within this long becomes a system sleep (a dead
// piano-power-settings never leaves the key doing nothing).
constexpr uint32_t kDisplayFallbackMs = 2000;

struct Config {
  bool act = false;              // piano-policy=2 (1: decisions logged, nothing sent)
  bool lid = false;              // piano-policy-lid=1: act on the cover (only once the hall polarity is verified)
  bool lidSleepAC = false;       // opted-in demand sleep on a real AC close; never falsify AC or clear powerd masks
  bool lidSleepBattery = true;   // piano-policy-lid-sleep-batt (default 1): a battery close sleeps; 0: lock only (display off)
  bool powerKeyDisplayOff = false;   // piano-policy-powerkey-action=1: a short press turns the display off instead of sleeping
  bool lidConflict = false;      // piano-keyboard-lid != 0: PianoKeyboard already tells IOPMrootDomain the clamshell
  bool profile = true;           // piano-policy-profile (0: no PianoThermal profile, no GPU ceiling)
  bool lpmOnly = false;          // piano-policy-profile=2: Low Power Mode is the only switch (Balanced on battery without it)
  uint32_t gpuKhz = 342000;      // piano-policy-gpu-mhz: Power Saver's GPU ceiling (Ubuntu's Power Saver: 342 MHz); 0 none
  bool gpuNeeded = false;        // PianoA830's own maximum is above gpuKhz (piano-gpu-dcvs-max / -maxlevel given); else a no-op
  bool thermalOwnsGpu = false;   // PianoThermal at level 2: it writes the same single GPU ceiling slot at its passive trip
  uint32_t thermalGpuKhz = 160000;   // piano-thermal-gpu-mhz: the ceiling PianoThermal sets at passive (put back after a race)
  bool powerKey = true;          // piano-policy-powerkey
  bool keyboard = true;          // piano-policy-kbd: gpio95 rising wakes the display
  uint32_t holdoffMs = 1000;     // piano-policy-kbd-holdoff: the display off at least this long before gpio95 counts
  bool displayTick = false;      // piano-policy-display-tick=1: the 5 s tick of before 2026-11-12 even with display messages
};

struct Inputs {
  Lid lid = Lid::unknown;        // PianoKeyboard piano-keyboard-hall (1 open, 0 closed); unknown without the service or the hall
  uint32_t lidOpens = 0;          // accepted Hall opens, including those followed by a close before this worker pass
  bool attached = false;         // piano-keyboard-attached
  Power power = Power::unknown;  // IOPMPowerSource ExternalConnected
  Screen screen = Screen::unknown;   // NativeGopDisplay piano-display-power (always since 2026-11-11; before: piano-backlight=2)
  bool displayEvents = false;    // the display found messages each change of it (its piano-display-power-messages, or one seen)
  uint32_t displayChanges = 0;    // includes transitions that coalesce before a worker turn
  bool thermalEvents = false;    // PianoThermal messaged a state change or a report (2026-12-01: no 5 s GPU tick while it does)
  bool lpm = false;              // machdep.piano_policy_lpm
  bool hpm = false;              // machdep.piano_policy_hpm (macOS High Power Mode; Energy Mode step E2)
  uint32_t thermalProfiles = kThermalBalanced;   // PianoThermal's piano-thermal-profiles: the highest profile mode it takes
  bool lidSleepArmed = true;    // explicit runtime safety gate while physical polarity awaits observation
  int lidSleepAC = -1;           // machdep.piano_policy_lid_sleep_ac (root writes 0/1): the AC opt-in now; -1: Config's (boot arg)
  int lidSleepBattery = -1;      // machdep.piano_policy_lid_sleep_batt (0/1): a battery close sleeps (1) or only locks (0); -1: Config's
  int powerKeyAction = -1;       // machdep.piano_policy_powerkey_action (0 sleep, 1 display off); -1: Config's
  bool sleepOn = false;          // machdep.piano_sleep begins with "on" (k27 0062 and piano-sleep=1)
  uint32_t wakeMask = 0;         // its "wake mask"
  Thermal thermal = Thermal::unknown;   // PianoThermal's piano_thermal_state (with thermalOwnsGpu, only while the slot is shared)
  uint32_t gpuClients = 0;       // PianoA830's piano-gpu-ceiling-clients (0: no PianoA830 seen yet, or one without the slots)

  void setEnergyFlags(uint32_t flags)
  {
    lpm = (flags & kEnergyLow) != 0;
    hpm = (flags & kEnergyHigh) != 0;
  }
};

// What one set of inputs means (no history but whether the cover was ever seen open).
struct View {
  Close close = Close::none;
  const char *closeWhy = "";
  Profile profile = Profile::saver;
  const char *profileWhy = "";
  uint32_t gpuKhz = 0;           // the ceiling wanted (0: none)
  bool keyboardWake = false;     // gpio95 may wake the display now
  bool keyboardLatch = false;    // PianoKeyboard may arm the gpio95 latch for a system sleep (0062 bit 16)
};

// The AC lid demand-sleep opt-in in force: the runtime switch when it was read, else the boot argument's.
inline bool lidSleepAC(const Config &c, const Inputs &in) { return in.lidSleepAC < 0 ? c.lidSleepAC : in.lidSleepAC != 0; }
// The same for the battery close (default: sleep, as before the setting existed) and the power key's short press.
inline bool lidSleepBattery(const Config &c, const Inputs &in)
{
  return in.lidSleepBattery < 0 ? c.lidSleepBattery : in.lidSleepBattery != 0;
}
inline bool powerKeyDisplayOff(const Config &c, const Inputs &in)
{
  return in.powerKeyAction < 0 ? c.powerKeyDisplayOff : in.powerKeyAction != 0;
}

inline View view(const Config &c, const Inputs &in, bool seenOpen)
{
  View v;
  if (!c.lid) {
    v.closeWhy = "piano-policy-lid=0: the cover is not acted on";
  } else if (c.lidConflict) {
    v.closeWhy = "piano-keyboard-lid is set: PianoKeyboard tells IOPMrootDomain the clamshell";
  } else if (in.lid == Lid::unknown) {
    v.closeWhy = "no hall reading (PianoKeyboard absent or piano-keyboard-hall=0)";
  } else {
    v.close = Close::lock;
    if (in.power == Power::external && !lidSleepAC(c, in)) v.closeWhy = "on external power: lock only";
    else if (in.power == Power::unknown) v.closeWhy = "power source unknown (piano-power-ps=1 publishes it): lock only";
    else if (in.power == Power::battery && !lidSleepBattery(c, in)) v.closeWhy = "on battery: display off only (piano-power-settings)";
    else if (!in.lidSleepArmed) v.closeWhy = "lid sleep not armed: physical observation pending";
    else if (!in.sleepOn) v.closeWhy = "no system sleep (k27 0062 with piano-sleep=1): lock only";
    else if (!(in.wakeMask & kWakeLid)) v.closeWhy = "the cover-open wake is not armed (piano-sleep-wake lacks 2): lock only";
    else if (!seenOpen) v.closeWhy = "the cover has not been seen open since boot: lock only";
    else {
      v.close = Close::sleep;
      v.closeWhy = in.power == Power::external ? "AC lid demand-sleep opted in" : "on battery: sleep";
    }
  }
  if (in.lpm) {
    v.profile = Profile::saver;
    v.profileWhy = in.hpm ? "Low Power Mode (High Power Mode also read: Low Power wins)" : "Low Power Mode";
  } else if (in.hpm && in.thermalProfiles >= kThermalPerformance) {
    v.profile = Profile::performance;
    v.profileWhy = "High Power Mode (whatever the power source)";
  } else if (in.hpm) {
    v.profile = Profile::balanced;
    v.profileWhy = "High Power Mode, but PianoThermal takes no High Power profile: Balanced";
  } else if (c.lpmOnly) {
    v.profile = Profile::balanced;
    v.profileWhy = "Low Power Mode off (the only switch: whatever the power source)";
  } else if (in.power == Power::external) {
    v.profile = Profile::balanced;
    v.profileWhy = "on external power";
  } else {
    v.profile = Profile::saver;
    v.profileWhy = in.power == Power::battery ? "on battery" : "power source unknown";
  }
  v.gpuKhz = c.profile && v.profile == Profile::saver && c.gpuNeeded ? c.gpuKhz : 0;
  v.keyboardWake = c.keyboard && in.screen == Screen::off && in.lid == Lid::open && in.attached;
  v.keyboardLatch = in.lid == Lid::open && in.attached && in.sleepOn && (in.wakeMask & kWakeKeyboard);
  return v;
}

enum class Kind : uint8_t { root, userActive, thermalProfile, gpuCeiling, displaySleep };
struct Action {
  Kind kind;
  uint32_t value;      // root: the message; thermalProfile: the mode; gpuCeiling: kHz (0 clears); userActive, displaySleep: unused
  const char *why;
  uint32_t client;     // gpuCeiling: PianoA830's slot (kGpuClientShared: param2 null, kGpuClientPolicy: its own)
};
struct Actions {
  static constexpr unsigned kMax = 8;
  Action a[kMax];
  unsigned n = 0;
  void add(Kind k, uint32_t v, const char *why, uint32_t client = kGpuClientShared)
  {
    if (n < kMax) a[n++] = Action{k, v, why, client};
  }
};

// What the shell reports back for a call to another driver.
enum class Result : uint8_t { taken, absent, unsupported };

class Engine {
 public:
  explicit Engine(const Config &c) : c_(c) {}
  const Config &config() const { return c_; }
  bool seenOpen() const { return seenOpen_; }
  uint32_t gpuWritten() const { return gpuWritten_; }
  bool gpuHeld() const { return gpuHeld_; }
  // PianoA830 keeps a slot for us (seen in an input or in the slot a write went to); once seen, for the rest of the boot.
  bool gpuOwnSlot() const { return ownSlot_; }
  bool profileUnsupported() const { return profileUnsupported_; }

  // After any input change (and on the tick): brings what IOPMrootDomain, PianoThermal and PianoA830 were told in line with the
  // inputs. Each action is sent (or, at level 1, logged) in order; then gpuDone / profileDone for the calls to other drivers.
  Actions step(const Inputs &in, uint64_t nowMs)
  {
    Actions out;
    if (in.lid == Lid::open || in.lidOpens != lidOpens_) seenOpen_ = true;
    if (in.screen != screen_ || in.displayChanges != displayChanges_) {
      if (in.screen == Screen::off) screenOffMs_ = nowMs;
      keyboardWoke_ = false;
      screen_ = in.screen;
      displayChanges_ = in.displayChanges;
    }
    const View v = view(c_, in, seenOpen_);
    if (pianopolicy::gpuOwnSlot(in.gpuClients)) ownSlotSeen();
    const bool allow = v.close == Close::sleep;
    if (!allow && (clamshell_ == 1 || (clamshell_ < 0 && v.close != Close::none))) {
      out.add(Kind::root, kDisableClamshell, v.closeWhy);
      clamshell_ = 0;
    }
    if (v.close != Close::none) {
      // Report a reopening before anything can re-evaluate the previously closed clamshell.
      if (lid_ == 1 && (in.lid == Lid::open || in.lidOpens != lidOpens_)) {
        out.add(Kind::root, kClamshellOpened, "cover open");
        if (in.lid == Lid::open) out.add(Kind::userActive, 0, "cover open");
        lid_ = 0;
        acDemand_ = false;
      }
      lidOpens_ = in.lidOpens;
      // Disable before reporting AC connected, and report AC disconnected before enabling sleep.
      if (in.power != Power::unknown) {
        const int ac = in.power == Power::external ? 1 : 0;
        if (ac_ != ac) {
          out.add(Kind::root, kSetAcAdaptorConnected | (ac ? kSetValue : 0), ac ? "external power" : "on battery");
          ac_ = ac;
        }
      }
      if (allow && clamshell_ != 1) {
        out.add(Kind::root, kEnableClamshell, v.closeWhy);
        clamshell_ = 1;
      }
      const int closed = in.lid == Lid::closed ? 1 : 0;
      if (lid_ != closed) {
        out.add(Kind::root, closed ? kClamshellClosed : kClamshellOpened, closed ? v.closeWhy : "cover open");
        lid_ = closed;
      }
    }
    // AC desktop/clamshell masks are owned by powerd. Use the explicit demand
    // request once per eligible closed epoch, after mirroring the real lid/AC.
    const bool demand = lidSleepAC(c_, in) && v.close == Close::sleep && in.power == Power::external && in.lid == Lid::closed;
    if (demand && !acDemand_) out.add(Kind::root, kLidSleepNow, "AC lid demand-sleep opted in");
    acDemand_ = demand;
    if (c_.profile) {
      const bool high = !in.lpm && in.hpm && in.thermalProfiles >= kThermalPerformance;
      const uint32_t mode = in.lpm ? kThermalSaver : high ? kThermalPerformance : c_.lpmOnly || in.hpm ? kThermalBalanced : kThermalAuto;
      if (!profileUnsupported_ && mode != profileSent_)
        out.add(Kind::thermalProfile, mode, in.lpm ? "Low Power Mode: Power Saver whatever the power source"
                                            : high ? "High Power Mode: High Power whatever the power source"
                                            : in.hpm ? "High Power Mode without PianoThermal's High Power profile: Balanced"
                                            : c_.lpmOnly ? "Low Power Mode off: Balanced whatever the power source"
                                                         : "PianoThermal's own choice by the power source");
      gpu(out, in, v.gpuKhz);
    }
    return out;
  }

  // The shell's answer to a thermalProfile action.
  void profileDone(uint32_t mode, Result r)
  {
    if (r == Result::taken) profileSent_ = mode;
    else if (r == Result::unsupported) profileUnsupported_ = true;
  }

  // The shell's answer to a gpuCeiling action: CLIENT the slot the write went to (the shell asks the very PianoA830 it calls for
  // piano-gpu-ceiling-clients, so a PianoA830 published between the inputs and the call still gets client 1). In the shared slot,
  // with PianoThermal's state read right after the write: a passive trip that came between the read before the write and the
  // write itself lost its ceiling to ours, so it is put back (a further action). In our own slot nothing is ever put back.
  Actions gpuDone(uint32_t khz, Result r, Thermal after, uint32_t client = kGpuClientShared)
  {
    Actions out;
    if (r != Result::taken) return out;
    if (client == kGpuClientPolicy) ownSlotSeen();
    gpuWritten_ = khz;
    if (ownSlot_) return out;
    if (c_.thermalOwnsGpu && after >= Thermal::passive && khz != c_.thermalGpuKhz) {
      out.add(Kind::gpuCeiling, c_.thermalGpuKhz, "PianoThermal went passive during the write: its ceiling put back");
      gpuHeld_ = true;
    }
    return out;
  }
  void gpuRestored(uint32_t khz, Result r)
  {
    if (r == Result::taken) gpuWritten_ = khz;
  }

  // A short press that starts or ends with the display off requests a display wake. An already visible display takes a sleep
  // request, or (powerKeyDisplayOff) a display-sleep request to userland that displayCheck turns into a sleep request when the
  // display stays on. With the cover closed a short press does nothing: a Mac's key under a closed lid is ignored, and a display
  // wake there would light the panel under the cover. Without system sleep, at level 1, or for a long press, macOS gets the HID usage.
  Key powerKey(const Inputs &in, uint32_t heldMs, Actions &out, const char **why, bool startedDark = false) const
  {
    if (!c_.act) return *why = "piano-policy=1: decisions only", Key::passThrough;
    if (!c_.powerKey) return *why = "piano-policy-powerkey=0", Key::passThrough;
    if (heldMs >= kLongPressMs) return *why = "a long press is macOS's", Key::passThrough;
    if (!in.sleepOn) return *why = "no system sleep: macOS's own power key", Key::passThrough;
    if (in.lid == Lid::closed) return *why = "the cover is closed: the press is ignored", Key::ignored;
    if (startedDark || in.screen == Screen::off) {
      out.add(Kind::userActive, 0, "power key");
      return *why = startedDark ? "the press started with the display off: request display wake" : "the display is off: wake it",
             Key::wakeDisplay;
    }
    if (powerKeyDisplayOff(c_, in)) {
      out.add(Kind::displaySleep, 0, "power key");
      return *why = in.screen == Screen::on ? "the display is on: display off requested" : "display state unknown: display off requested",
             Key::displayOff;
    }
    out.add(Kind::root, kSleepNow, "power key");
    return *why = in.screen == Screen::on ? "the display is on: sleep now" : "display state unknown: sleep now", Key::sleep;
  }

  // The shell carried out a displaySleep action (the counter property is bumped and userland told): the request is
  // pending until the display follows. A second request while one is pending keeps the first's time.
  void displayRequested(uint64_t nowMs, uint32_t displayChanges)
  {
    ++displayRequests_;
    if (displayPending_) return;
    displayPending_ = true;
    displayAtMs_ = nowMs;
    displayReqChanges_ = displayChanges;
  }
  // Every worker turn: a pending request ends when the display went off (or changed: its change count moved), the cover closed
  // (the cover's rule has the display now), or fails after kDisplayFallbackMs with the display still on: a system sleep instead.
  // Returns true when it asked for that sleep.
  bool displayCheck(const Inputs &in, uint64_t nowMs, Actions &out)
  {
    if (!displayPending_) return false;
    if (in.screen == Screen::off || in.displayChanges != displayReqChanges_ || in.lid == Lid::closed) {
      displayPending_ = false;
      ++displayServed_;
      return false;
    }
    if (nowMs < displayAtMs_ || nowMs - displayAtMs_ < kDisplayFallbackMs) return false;
    displayPending_ = false;
    ++displayFellBack_;
    out.add(Kind::root, kSleepNow, "display-off request not served: sleep instead");
    return true;
  }
  // Ms until displayCheck must run again (0: nothing pending).
  uint32_t displayDeadlineMs(uint64_t nowMs) const
  {
    if (!displayPending_) return 0;
    if (nowMs < displayAtMs_) return kDisplayFallbackMs;
    const uint64_t left = nowMs - displayAtMs_ >= kDisplayFallbackMs ? 1 : kDisplayFallbackMs - (nowMs - displayAtMs_);
    return uint32_t(left);
  }
  bool displayPending() const { return displayPending_; }
  uint32_t displayRequests() const { return displayRequests_; }
  uint32_t displayFollowed() const { return displayServed_; }   // requests the display followed in time (the daemon's own count is the sysctl's)
  uint32_t displayFellBack() const { return displayFellBack_; }

  // Also used before PianoKeyboard unblanks the MCU and drains HID reports.
  bool keyboardHoldoffPassed(const Inputs &in, uint64_t nowMs) const
  {
    return screen_ == Screen::off && in.displayChanges == displayChanges_ &&
           nowMs >= screenOffMs_ && nowMs - screenOffMs_ >= c_.holdoffMs;
  }

  // gpio95 went high (PianoKeyboard's piano-keyboard-status 0 -> 1). One display wake per display-off period.
  bool keyboardRise(const Inputs &in, uint64_t nowMs, Actions &out, const char **why, uint32_t statusDisplayChanges = 0)
  {
    const View v = view(c_, in, seenOpen_);
    if (!c_.keyboard) return *why = "piano-policy-kbd=0", false;
    if (in.screen != Screen::off) return *why = in.screen == Screen::on ? "the display is on" : "display state unknown", false;
    if (statusDisplayChanges != in.displayChanges) return *why = "rise was in an earlier display state", false;
    if (in.lid != Lid::open) return *why = in.lid == Lid::closed ? "the cover is closed" : "no hall reading", false;
    if (!v.keyboardWake) return *why = "no cover attached", false;
    if (!keyboardHoldoffPassed(in, nowMs)) return *why = "within the hold-off after the display went off", false;
    if (keyboardWoke_) return *why = "a wake was already asked for", false;
    keyboardWoke_ = true;
    out.add(Kind::userActive, 0, "keyboard");
    return *why = "display off, cover open: wake the display", true;
  }

  // The ADSP's motion detector reported a moving state (PianoSensors' "piano-policy-motion-wake"; PianoSensors arms it only while
  // awake with its own display off and cover detached, and rate-limits its calls). The rules re-checked here, on this driver's own
  // reading of the inputs: the display off and no cover attached, else no wake.
  bool motionWake(const Inputs &in, Actions &out, const char **why)
  {
    if (!c_.act) return *why = "piano-policy=1: decisions only", false;
    if (in.screen != Screen::off) return *why = in.screen == Screen::on ? "the display is on" : "display state unknown", false;
    if (in.attached) return *why = "the cover is attached", false;
    out.add(Kind::userActive, 0, "motion");
    return *why = "display off, cover detached: wake the display", true;
  }

  // How often the shell must look again without an event, in ms (0: no tick), and why. The display state while a keyboard wake
  // could come, only where the display sends no message per change (a NativeGopDisplay from before docs/policy.md 5.6: no
  // piano-display-power-messages and no message seen) or piano-policy-display-tick=1 asks for the old tick: the hold-off is then timed from the turn that first saw the display off, so it is between holdoffMs and holdoffMs + kTickMs.
  // With the messages the display's change is an event itself: the hold-off is timed from the change, no tick. PianoThermal's
  // state while a GPU ceiling of ours sits in the slot it shares (PianoThermal clears the slot when it leaves passive: ours is
  // written again within kTickMs); with our own slot the GPU needs no tick — and, since 2026-12-01, PianoThermal's state-change
  // and report messages (K11 rank 9) end this tick too: its event re-writes ours at once, kTickMs stays the fallback of a
  // PianoThermal that sends none (an older KC).
  static constexpr uint32_t kTickMs = 5000;
  enum class Tick : uint8_t { none, displayPoll, gpuShared };
  Tick tickWhy(const Inputs &in) const
  {
    if (c_.keyboard && in.attached && in.lid == Lid::open && in.screen != Screen::unknown && (c_.displayTick || !in.displayEvents))
      return Tick::displayPoll;
    if (c_.profile && c_.thermalOwnsGpu && !ownSlot_ && (gpuWritten_ || gpuHeld_) && !in.thermalEvents) return Tick::gpuShared;
    return Tick::none;
  }
  uint32_t tickMs(const Inputs &in) const { return tickWhy(in) == Tick::none ? 0 : kTickMs; }

 private:
  void ownSlotSeen()
  {
    if (ownSlot_) return;
    ownSlot_ = true;
    // Whatever the shared path had noted is not our slot's: PianoThermal's ceiling is in its own slot from now on, and ours is
    // written afresh (nothing can have been written to a PianoA830 with slots through the shared path: it publishes the property
    // before it registers its service).
    gpuHeld_ = false;
    gpuWritten_ = 0;
  }
  void gpu(Actions &out, const Inputs &in, uint32_t want)
  {
    if (ownSlot_) {
      if (want != gpuWritten_)
        out.add(Kind::gpuCeiling, want, want ? "Power Saver's GPU ceiling" : "Balanced: no GPU ceiling", kGpuClientPolicy);
      return;
    }
    if (c_.thermalOwnsGpu && in.thermal >= Thermal::passive) {
      gpuHeld_ = true;   // PianoThermal's ceiling is in the slot: never written over (nor cleared) while it holds it
      return;
    }
    if (gpuHeld_) {
      gpuHeld_ = false;
      gpuWritten_ = 0;   // PianoThermal cleared the slot when it left passive
    }
    if (want != gpuWritten_) out.add(Kind::gpuCeiling, want, want ? "Power Saver's GPU ceiling" : "Balanced: no GPU ceiling");
  }

  Config c_;
  bool acDemand_ = false;
  bool seenOpen_ = false;
  uint32_t lidOpens_ = 0;
  int ac_ = -1, clamshell_ = -1, lid_ = -1;    // what IOPMrootDomain was told (-1 nothing yet)
  uint32_t profileSent_ = kThermalAuto;         // PianoThermal starts by the power source
  bool profileUnsupported_ = false;
  uint32_t gpuWritten_ = 0;                     // no ceiling at boot
  bool gpuHeld_ = false;
  bool ownSlot_ = false;                        // PianoA830's slot 1 is ours (kGpuClientPolicy)
  Screen screen_ = Screen::unknown;
  uint32_t displayChanges_ = 0;
  uint64_t screenOffMs_ = 0;
  bool keyboardWoke_ = false;
  bool displayPending_ = false;                 // a displaySleep request waits for the display (displayCheck)
  uint64_t displayAtMs_ = 0;
  uint32_t displayReqChanges_ = 0;
  uint32_t displayRequests_ = 0, displayServed_ = 0, displayFellBack_ = 0;
};

// machdep.piano_sleep (k27 0062: "on; state 1, poll 100 ms, wake mask 0x13, ..."; "off; ..." without piano-sleep=1; absent before
// 0062): whether system sleep exists, and the kernel's wake mask.
inline void parseSleep(const char *s, bool *on, uint32_t *mask)
{
  *on = false;
  *mask = 0;
  if (!s) return;
  *on = s[0] == 'o' && s[1] == 'n' && s[2] == ';';
  static const char kKey[] = "wake mask ";
  for (const char *p = s; *p; ++p) {
    unsigned i = 0;
    while (kKey[i] && p[i] == kKey[i]) ++i;
    if (kKey[i]) continue;
    p += i;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint32_t v = 0;
    for (;; ++p) {
      const char ch = *p;
      const int d = ch >= '0' && ch <= '9' ? ch - '0' : ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : ch >= 'A' && ch <= 'F' ? ch - 'A' + 10 : -1;
      if (d < 0) break;
      if (v > UINT32_MAX / 16) return;
      v = v * 16 + uint32_t(d);
    }
    if (*p && *p != ',' && *p != ';' && *p != ' ' && *p != '\n') return;
    *mask = v;
    return;
  }
}

// Where the system sleep state came from (resolveSleep).
enum class SleepSource : uint8_t { kernel, bootArgs, absent, unreadable };
constexpr int kErrPerm = 1, kErrNoEnt = 2;   // EPERM, ENOENT (sys/errno.h; the kext checks them)

// machdep.piano_sleep's read resolved: kernel_sysctlbyname's error, the string it gave, and the two boot arguments k27 0062
// reads itself (piano-sleep, piano-sleep-wake, the latter's default the power key).
//   0       the kernel's string (parseSleep).
//   ENOENT  no such OID (the name lookup failed): a kernel before 0062, no system sleep.
//   EPERM   the OID exists (the name lookup, which is CTLFLAG_KERN, found it), but sysctl_root refuses an in-kernel read of an
//           OID without CTLFLAG_KERN: every 0062-0064 kernel built before 2026-11-12. The state is then the kernel's own rule from
//           the boot arguments: on with piano-sleep=1 (0062 also needs the SMC conduit, which every native boot has), the wake
//           mask piano-sleep-wake when on, the power key when off (0062 reads the mask only when on).
//   other   unreadable: taken as no system sleep.
inline SleepSource resolveSleep(int err, const char *s, uint32_t argSleep, uint32_t argWake, bool *on, uint32_t *mask)
{
  if (err == 0) {
    parseSleep(s, on, mask);
    return SleepSource::kernel;
  }
  parseSleep(nullptr, on, mask);
  if (err == kErrNoEnt) return SleepSource::absent;
  if (err != kErrPerm) return SleepSource::unreadable;
  *on = argSleep == 1;
  *mask = *on ? argWake : kWakePowerKey;
  return SleepSource::bootArgs;
}

inline const char *lidName(Lid l) { return l == Lid::open ? "open" : l == Lid::closed ? "closed" : "unknown"; }
inline const char *powerName(Power p) { return p == Power::external ? "external power" : p == Power::battery ? "battery" : "unknown"; }
inline const char *screenName(Screen s) { return s == Screen::on ? "on" : s == Screen::off ? "off" : "unknown"; }
inline const char *sleepChoiceName(bool sleep) { return sleep ? "sleep" : "display off"; }
inline const char *closeName(Close c) { return c == Close::sleep ? "sleep" : c == Close::lock ? "lock" : "none"; }
inline const char *profileName(Profile p)
{
  return p == Profile::saver ? "Power Saver" : p == Profile::performance ? "High Power" : "Balanced";
}
inline const char *thermalName(Thermal t)
{
  return t == Thermal::normal ? "normal" : t == Thermal::warm ? "warm" : t == Thermal::passive ? "PASSIVE" : t == Thermal::critical ? "CRITICAL" : "unknown";
}
inline const char *rootName(uint32_t m)
{
  switch (m) {
    case kSleepNow:
    case kLidSleepNow: return "kIOPMSleepNow";
    case kClamshellClosed: return "kIOPMClamshellClosed";
    case kClamshellOpened: return "kIOPMClamshellOpened";
    case kDisableClamshell: return "kIOPMDisableClamshell";
    case kEnableClamshell: return "kIOPMEnableClamshell";
    case kSetAcAdaptorConnected: return "kIOPMSetACAdaptorConnected (none)";
    case kSetAcAdaptorConnected | kSetValue: return "kIOPMSetACAdaptorConnected (connected)";
    default: return "?";
  }
}

}  // namespace pianopolicy

#endif
