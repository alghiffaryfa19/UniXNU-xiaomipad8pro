// SPDX-License-Identifier: GPL-2.0-or-later
// PianoThermal: the stock-level CPU policy of piano-cpufreq=3 (2026-11-22, the owner's "performance first" priority), selected at
// run time by machdep.piano_cpufreq_perf (boot default piano-cpufreq-perf). Portable; host-tested by tests/thermal_host.cpp.
//
// What the stock Android of this tablet does (numbers as behaviour; docs/drivers/thermal.md section 14):
//   - a virtual skin temperature: 0.500 battery + 0.131 quiet_therm - 0.009 charger1_therm + 0.089 wifi_therm + 0.232 cpu_therm
//     (the msm thermistor) + 1.6 C, polled every 2 s;
//   - per cluster a step table on that temperature (the "normal" scene): from 15 C cpu0-5 at most 2745.6 MHz and cpu6-7 at most
//     3072 MHz, lower steps as the skin warms (37 C: 2400 / 1958.4 ...; 48 C: 748.8, 44 C: 1017.6), each step with its own clear
//     point (hysteresis);
//   - the UI boosts (app launch / animation hints): cpu0-5 at 2745.6 and cpu6-7 at 4089.6 MHz for 0.4-1.5 s, allowed until the skin
//     reaches 48 C.
// Here: virtualSkin() over the PMIC ADC's thermistors (PianoThermalAdc), SkinCap the step table with its hysteresis, Burst the boost:
// macOS gives the kernel no launch/animation hint, so a burst opens at the ONSET of a load (the governor wanted more than its
// ceiling on this tick but not on the tick before), lasts at most windowMs, and the next one needs another onset and gapMs since the
// last end: a sustained load stays at the step table's cap, as on Android without hints.
#ifndef PIANO_THERMAL_PERF_H
#define PIANO_THERMAL_PERF_H
#include <stdint.h>

namespace pianothermal::perf {

// The virtual sensor's inputs, in the stock order.
enum SkinInput : unsigned { kSkinBattery = 0, kSkinQuiet, kSkinCharger, kSkinWifi, kSkinMsm, kSkinInputs };
constexpr int32_t kSkinWeight[kSkinInputs] = {500, 131, -9, 89, 232};   // per mille of the stock weight_sum 1000 (they add to 943)
constexpr int32_t kSkinWeightSum = 1000, kSkinWeightAll = 943;
constexpr int32_t kSkinOffsetMilli = 1600;
constexpr const char *kSkinChannel[kSkinInputs] = {"batt", "quiet", "charger", "wifi", "msm"};   // AdcChannels.h names
constexpr uint32_t kSkinMask = (1u << kSkinInputs) - 1;

struct Skin {
  bool valid = false;
  int32_t milliC = 0;
  uint32_t used = 0;   // bit i: input i was in the sum
};

// The stock sum: sum(weight x reading) / 1000 + 1.6 C. Omit the charger input only when the DSP is known to be driving its
// pin. Scale the remaining inputs to the stock weight in that case.
inline Skin virtualSkin(const int32_t milliC[kSkinInputs], uint32_t validMask, bool chargerPinHeld = false)
{
  Skin s;
  const uint32_t required = chargerPinHeld ? kSkinMask & ~(1u << kSkinCharger) : kSkinMask;
  if ((validMask & required) != required) return s;
  int64_t sum = 0, w = 0;
  for (unsigned i = 0; i < kSkinInputs; ++i) {
    if (!(required & (1u << i))) continue;
    sum += int64_t(kSkinWeight[i]) * milliC[i];
    w += kSkinWeight[i];
    s.used |= 1u << i;
  }
  if (w <= 0) return Skin();
  s.milliC = int32_t(sum * kSkinWeightAll / (w * kSkinWeightSum)) + kSkinOffsetMilli;
  s.valid = true;
  return s;
}

struct Step {
  int32_t trigMilli, clrMilli;
  uint32_t khz;
};
// The normal scene's tables (trigger, clear, the cap at and above the trigger).
constexpr Step kCluster0[] = {{15000, 13000, 2745600}, {35000, 32000, 2745600}, {37000, 35000, 2400000}, {39000, 37000, 1996800},
                              {41000, 39000, 1555200}, {43000, 41000, 1555200}, {44000, 43000, 1555200}, {45000, 44000, 1363200},
                              {46000, 45000, 960000},  {48000, 46000, 748800}};
constexpr Step kCluster1[] = {{15000, 13000, 3072000}, {34000, 32000, 2649600}, {37000, 35000, 1958400}, {39000, 38000, 1958400},
                              {39500, 39000, 1689600}, {40000, 39500, 1401600}, {44000, 42000, 1017600}};
constexpr unsigned kCluster0Steps = sizeof kCluster0 / sizeof kCluster0[0], kCluster1Steps = sizeof kCluster1 / sizeof kCluster1[0];
inline uint32_t skinFaultCap(unsigned cluster) { return cluster ? kCluster1[kCluster1Steps - 1].khz : kCluster0[kCluster0Steps - 1].khz; }

// One cluster's step: -1 below the first trigger (no cap), else the index of the step in force. Up as far as the triggers allow,
// down only under the clear point of the step in force. A sensor fault applies the lowest cap without discarding hysteresis.
class SkinCap {
 public:
  uint32_t update(const Step *t, unsigned n, bool valid, int32_t milliC)
  {
    if (!n) return 0;
    if (step_ >= int(n)) reset();
    if (!valid) return t[n - 1].khz;
    while (step_ + 1 < int(n) && milliC >= t[step_ + 1].trigMilli) ++step_;
    while (step_ >= 0 && milliC < t[step_].clrMilli) --step_;
    return step_ < 0 ? 0 : t[step_].khz;
  }
  int step() const { return step_; }
  void reset() { step_ = -1; }

 private:
  int step_ = -1;
};

struct BurstConfig {
  uint32_t khz = 0;              // the burst's cap (0: no burst)
  uint32_t windowMs = 1500;      // the longest burst (the stock first-launch boost)
  uint32_t gapMs = 500;          // from the end of one burst to the next onset that may open one
  int32_t limitMilli = 48000;    // no burst from this skin temperature up (the stock boost limit)
};

class Burst {
 public:
  // A load decision can open a burst. Every poll can end it for expiry or a tighter ceiling.
  bool tick(const BurstConfig &c, uint64_t nowMs, bool wantsMore, bool allowed, bool skinValid, int32_t skinMilli,
            bool loadDecision = true)
  {
    const bool onset = loadDecision && wantsMore && !wanted_;
    if (loadDecision) wanted_ = wantsMore;
    const bool eligible = allowed && skinValid && skinMilli < c.limitMilli && c.khz && c.windowMs;
    if (open_ && (!eligible || nowMs < startMs_ || nowMs - startMs_ >= c.windowMs || !wanted_)) close(nowMs);
    if (ended_ && nowMs < endMs_) endMs_ = nowMs;
    if (!open_ && onset && eligible && (!ended_ || nowMs - endMs_ >= c.gapMs)) {
      open_ = true;
      startMs_ = nowMs;
      ++windows_;
    }
    return open_;
  }
  void cancel(uint64_t nowMs)
  {
    if (open_) close(nowMs);
    wanted_ = false;
  }
  bool open() const { return open_; }
  uint32_t windows() const { return windows_; }
  uint64_t openMs(uint64_t nowMs) const { return totalMs_ + (open_ && nowMs >= startMs_ ? nowMs - startMs_ : 0); }

 private:
  void close(uint64_t nowMs)
  {
    open_ = false;
    ended_ = true;
    endMs_ = nowMs;
    if (nowMs >= startMs_) totalMs_ += nowMs - startMs_;
  }
  bool open_ = false, wanted_ = false, ended_ = false;
  uint64_t startMs_ = 0, endMs_ = 0, totalMs_ = 0;
  uint32_t windows_ = 0;
};

// The perf cap handed to the Governor (Governor::setRuntimeCaps): the step table's, raised to the burst's while one is open; 0 (no
// cap) only when the skin is below the first trigger and no burst is open.
inline uint32_t perfCapKhz(uint32_t skinKhz, bool burstOpen, uint32_t burstKhz)
{
  if (!burstOpen || !burstKhz) return skinKhz;
  if (!skinKhz) return 0;
  return burstKhz > skinKhz ? burstKhz : skinKhz;
}

// Load decisions between downs for a down hold of downMs at tickMs per decision (at least 1).
inline uint32_t downTicksFor(uint32_t downMs, uint32_t tickMs)
{
  const uint32_t n = tickMs ? (downMs + tickMs - 1) / tickMs : 1;
  return n ? n : 1;
}

// ------------------------------------------------------------------------------------------------- the launch and input boosts
// (owner 2026-11-22 01:02: short boosts as on Android; CPU-PERF.md section 7). The stock perf HAL's hints on this SoC
// (perfboostsconfig.xml, Target sun): first app launch 0x1081 = cpu0-5 min = max 2745.6 MHz, cpu6-7 min = max 4089.6 MHz for
// 1.5 s, sched_boost 1, GPU min_pwrlevel 9 (443 MHz) .. max_pwrlevel 2 (967 MHz), kgsl touch_wake; next launch 0x1082 the same
// for 0.4 s; animation 0x1083 the CPU pin for 0.4 s; scroll / drag 0x1080 / 0x1087 sched_boost 2 and WALT adaptive floors
// (0.6-0.8 / 1.0-1.3 GHz) while the gesture lasts. macOS gives the kernel no such hints, so the events are our own: an exec of an
// app bundle's executable (a kauth file-operation listener) for the launch, and any HID report our input kexts send
// (PianoPerfInput.h) for the input boost.

// The executable of an app bundle (".app/Contents/MacOS/") or, with appex, of an app extension (".appex/Contents/MacOS/"), and not
// an XPC service or a framework's helper. 2026-11-29 (w7-settings-latency): every System Settings pane is an ExtensionKit .appex
// that ExtensionKit spawns at the click (DesktopSettings.appex: ~1 s of main-thread CPU before didBeginHosting); with ".app" only
// those launches got no launch boost and ran on the skin step's 1958 MHz P-cluster cap. The boost's own gates (external power,
// skin under its boost limit, the thermal limit) still hold, so a background extension's exec costs no battery.
inline bool isAppLaunchPath(const char *p, bool appex = true)
{
  if (!p) return false;
  auto has = [p](const char *needle) {
    for (const char *s = p; *s; ++s) {
      const char *a = s, *b = needle;
      while (*a && *b && *a == *b) ++a, ++b;
      if (!*b) return true;
    }
    return false;
  };
  return (has(".app/Contents/MacOS/") || (appex && has(".appex/Contents/MacOS/"))) && !has("/XPCServices/") && !has(".framework/");
}

// The short name of the app (the bundle's last path component without ".app" / ".appex") into out, for the log.
inline void appName(const char *p, char *out, unsigned size)
{
  if (!size) return;
  out[0] = 0;
  if (!p) return;
  const char *end = nullptr;
  for (const char *s = p; *s; ++s)
    if (s[0] == '.' && s[1] == 'a' && s[2] == 'p' && s[3] == 'p' && (s[4] == '/' || (s[4] == 'e' && s[5] == 'x' && s[6] == '/'))) end = s;
  if (!end) return;
  const char *start = end;
  while (start > p && start[-1] != '/') --start;
  unsigned n = 0;
  while (start < end && n + 1 < size) out[n++] = *start++;
  out[n] = 0;
}

enum class BoostKind : uint8_t { none = 0, input = 1, launch = 2 };
inline const char *boostName(BoostKind k) { return k == BoostKind::launch ? "launch" : k == BoostKind::input ? "input" : "none"; }

inline uint64_t boostRemainingNs(uint64_t nowNs, uint64_t eventNs, uint32_t windowMs)
{
  if (!eventNs || eventNs > nowNs) return 0;
  const uint64_t window = uint64_t(windowMs) * 1000000ull;
  const uint64_t age = nowNs - eventNs;
  return age < window ? window - age : 0;
}

// PianoA830 interprets a zero hold as its default touch hold. Skip an expired or sub-ms remainder.
inline uint32_t gpuBoostHoldMs(uint64_t nowNs, uint64_t eventNs, uint32_t windowMs)
{
  return uint32_t(boostRemainingNs(nowNs, eventNs, windowMs) / 1000000ull);
}

// The caller reads nowNs after loading the event timestamps. Prefer a live launch over live input.
inline BoostKind boostAt(uint64_t nowNs, uint64_t launchNs, uint32_t launchMs, uint64_t inputNs, uint32_t inputMs)
{
  if (boostRemainingNs(nowNs, launchNs, launchMs)) return BoostKind::launch;
  if (boostRemainingNs(nowNs, inputNs, inputMs)) return BoostKind::input;
  return BoostKind::none;
}

// High Power (Profile::performance, macOS Energy Mode): the perf cap is the cluster's top level (piano-cpufreq-hpm0/1, default the
// tables' tops 3532.8 / 4320 MHz), over the firmware's sustained level unless the firmware refused such a level this boot; no skin
// table, no onset burst (the ceiling is already the top), the boosts as in Balanced; the hard caps, the power cap and the thermal
// limit (piano-cpufreq-hot) stay on top in Governor::ceilingFor.
struct HighPowerCap {
  uint32_t khz;
  bool aboveSustained;
};
inline HighPowerCap highPowerCap(uint32_t topKhz, bool aboveRefused) { return HighPowerCap{topKhz, !aboveRefused}; }

// ------------------------------------------------------------------------------------------------- the full table (fullopp)
// (owner 2026-11-22 22:43: Android's full CPU table and thermal policy, as the GPU's fullopp line). piano-cpufreq-fullopp=1, at run
// time machdep.piano_cpufreq_fullopp (0/1, the same-boot A/B against the policy above). Numbers as behaviour, from the stock
// Android of this tablet (docs/drivers/thermal.md section 15):
//   - the table: the firmware's 16 + 16 levels (NCC0 384..3532.8, NCC1 1017.6..4320 MHz; 4204.8 / 4320 above NCC1's sustained
//     4089.6), all of them allowed; the thermal daemon's scene decides how much of it a given temperature gets;
//   - the scenes (the CPU rows of the stock thermal daemon's scene files): "normal", the everyday one, is the step table above
//     (kCluster0 / kCluster1, boosts until 48 C); "nolimits" has one step per cluster, 51 C (clear 50 C) -> 748.8 / 1017.6 MHz,
//     boosts until 51 C, i.e. the whole table below 51 C. macOS's Energy Mode picks the scene here: High Power = nolimits,
//     Automatic and Low Power = normal (Low Power keeps the Power Saver caps on top);
//   - in every scene the battery-percentage limit (reverse: at or under the trigger): <= 3 % -> 1785.6 / 1401.6 MHz, <= 1 % ->
//     1363.2 / 1401.6 MHz, cleared at 4 % / 2 %;
//   - the kernel's silicon rule: the cpu zones' passive trip 95 C with 8 C hysteresis, step_wise on the cluster's cpufreq cooling
//     (PianoThermal.cpp: piano-cpufreq-hot=95 and the release point piano-cpufreq-fullopp-release, 87 C); no temperature gate on
//     bursts and boosts beyond the thermal limit itself (piano-cpufreq-fullopp-gate=0).
enum class Scene : uint8_t { normal = 0, nolimits = 1 };
constexpr Step kNolimits0[] = {{51000, 50000, 748800}};
constexpr Step kNolimits1[] = {{51000, 50000, 1017600}};
struct SceneTable {
  const Step *steps[2];
  unsigned count[2];
  int32_t boostLimitMilli;   // no burst or boost from this virtual skin temperature up (the scene's boost_limit)
  const char *name;
  // the boost_limit's clear point ([MONITOR-BOOST_LIMIT] clr: normal 45 C, nolimits 49 C): with the launch clamp (BoostLatch below) a
  // boost_limit reached holds the bursts and boosts until the skin is under this
  int32_t boostClearMilli;
};
inline SceneTable sceneTable(Scene s)
{
  if (s == Scene::nolimits) return SceneTable{{kNolimits0, kNolimits1}, {1, 1}, 51000, "nolimits", 49000};
  return SceneTable{{kCluster0, kCluster1}, {kCluster0Steps, kCluster1Steps}, 48000, "normal", 45000};
}
inline Scene sceneFor(bool highPower) { return highPower ? Scene::nolimits : Scene::normal; }

// The two tables have independent clear points. Observe both even when another scene is active.
class SceneCaps {
 public:
  void update(unsigned cluster, const Skin &skin)
  {
    for (unsigned i = 0; i < 2; ++i) {
      const SceneTable table = sceneTable(Scene(i));
      khz_[i] = caps_[i].update(table.steps[cluster], table.count[cluster], skin.valid, skin.milliC);
    }
  }
  uint32_t khz(Scene scene) const { return khz_[unsigned(scene)]; }
  int step(Scene scene) const { return caps_[unsigned(scene)].step(); }
  bool allowsBoost(Scene scene) const { return scene != Scene::nolimits || !khz(scene); }

 private:
  SkinCap caps_[2];
  uint32_t khz_[2] = {};
};

// The battery-percentage limit: level 0 none, 1 (<= 3 %), 2 (<= 1 %); up at the trigger, down only at the clear point.
// soc < 0 (no reading) keeps the level.
constexpr int32_t kSocTrig[3] = {0, 3, 1}, kSocClr[3] = {0, 4, 2};
constexpr uint32_t kSocKhz[3][2] = {{0, 0}, {1785600, 1401600}, {1363200, 1401600}};
class SocLimit {
 public:
  unsigned update(int32_t soc)
  {
    if (soc < 0) return level_;
    while (level_ < 2 && soc <= kSocTrig[level_ + 1]) ++level_;
    while (level_ > 0 && soc >= kSocClr[level_]) --level_;
    return level_;
  }
  uint32_t khz(unsigned cluster) const { return cluster < 2 ? kSocKhz[level_][cluster] : 0; }
  unsigned level() const { return level_; }

 private:
  unsigned level_ = 0;
};

// The cap of the full table's scene for one cluster: the scene step's (0: none), the battery limit's on top (the lower one wins).
inline uint32_t fullCapKhz(uint32_t sceneKhz, uint32_t socKhz)
{
  if (!socKhz) return sceneKhz;
  if (!sceneKhz) return socKhz;
  return socKhz < sceneKhz ? socKhz : sceneKhz;
}

// ------------------------------------------------------------------------------------------------- the launch clamp (2026-11-29)
// machdep.piano_cpufreq_launch_clamp (root, 0/1; boot default piano-cpufreq-launch-clamp, 1), the full table only. The stock
// Android's launch hint (odm thermalbreakboostconfig.xml PerfBreak, hints 4225/4226 = perf HAL 0x1081/0x1082) pins cpu0 2784 (->
// 2745.6) and cpu6 4089.6 MHz for the launch above the skin step, as min = max in cpufreq QoS: the kernel's 95 C step_wise lowers
// max and the pin follows it down (min <= max) and back up; only boost_limit (48 C, cleared under 45 C; nolimits 51 / 49 C) stops
// it. Before 2026-11-29 the full table cancelled the pin at the first step of the thermal limit (the silicon gate: the limit at its
// top), even 4320 -> 4204.8, which does not constrain a 4089.6 pin, and the P cluster fell to the skin step (1401.6 MHz at 40 C;
// skin-bands c5: 4089.6 for 0.4 s of a 1.5 s pane launch, then 1401.6). With the clamp the launch pin ignores the silicon gate (the
// Governor already holds floor and ceiling under the thermal limit: Governor::ceilingFor, enforce) and the boost_limit latches with
// Android's clear point. Bursts and the input boost keep the silicon gate; piano-cpufreq-fullopp-gate=1 keeps the pin's gate too.

// Android's boost_limit monitor: set at the scene's limit (>=), cleared under its clear point (<); a reading that is not valid keeps
// the state. One latch for both scenes: an Energy Mode change while latched is judged against the new scene's points.
class BoostLatch {
 public:
  bool update(bool valid, int32_t milliC, int32_t limitMilli, int32_t clearMilli)
  {
    if (!valid) return latched_;
    if (milliC >= limitMilli) latched_ = true;
    else if (milliC < clearMilli) latched_ = false;
    return latched_;
  }
  bool latched() const { return latched_; }
  void reset() { latched_ = false; }

 private:
  bool latched_ = false;
};

// Whether the skin holds the bursts and boosts: with the clamp the latch, else the bare limit (before 2026-11-29: no clear point).
inline bool skinHoldsBoosts(bool clamp, bool latched, int32_t skinMilli, int32_t limitMilli)
{
  return clamp ? latched : skinMilli >= limitMilli;
}

// The full table's boost for one cluster at one decision. gateOk: the silicon gate (the thermal limit at its top; with
// piano-cpufreq-fullopp-gate=1 also the temperature gate). Floor in kHz, the launch's cap in MHz (the caller's capKhz; 0 none).
// gateRefused: a boost was due and only the silicon gate refused it (machdep.piano_cpufreq_state pin_cancels= for a launch).
struct FullBoostIn {
  BoostKind kind;
  bool gateOk, clamp, fullGate, socLimited, sceneAllows;
  uint32_t launchMhz, inputMhz;
};
struct FullBoost {
  uint32_t floorKhz = 0, capMhz = 0;
  bool gateRefused = false;
};
inline FullBoost fullBoost(const FullBoostIn &in)
{
  FullBoost b;
  if (in.kind == BoostKind::none || in.socLimited || !in.sceneAllows) return b;
  const bool launch = in.kind == BoostKind::launch;
  if (!in.gateOk && !(launch && in.clamp && !in.fullGate)) {
    b.gateRefused = true;
    return b;
  }
  const uint32_t mhz = launch ? in.launchMhz : in.inputMhz;
  b.floorKhz = mhz * 1000u;
  if (launch) b.capMhz = mhz;
  return b;
}

// The launch pin's telemetry per cluster: ms with the pin applied and the thermal limit under the pin's level (clamped), and the
// launch windows (one per launch event) in which the silicon gate refused or dropped the pin. tick() once per decision; each
// interval counts by the state of the decision that began it.
class PinStats {
 public:
  void tick(uint64_t nowNs, bool limited, bool refused, uint64_t eventNs)
  {
    if (limited_ && atNs_ && nowNs > atNs_) limitedNs_ += nowNs - atNs_;
    atNs_ = nowNs;
    limited_ = limited;
    if (refused && eventNs && eventNs != refusedEvent_) {
      refusedEvent_ = eventNs;
      ++cancels_;
    }
  }
  uint64_t limitedMs() const { return limitedNs_ / 1000000ull; }
  uint32_t cancels() const { return cancels_; }

 private:
  bool limited_ = false;
  uint64_t atNs_ = 0, limitedNs_ = 0, refusedEvent_ = 0;
  uint32_t cancels_ = 0;
};

// ------------------------------------------------------------------------------------------------- the power states (2026-11-29)
// The owner's policy of 2026-11-29 12:00 for the CPU (and, with the same names, the GPU), by the MEASURED power source (PianoThermal's
// power_: not the profile's power, which is "external" in Automatic and High Power whatever the source), the charger's capability
// (BalanceGate: the battery's net current and state of charge, a source of >= 5 W) and macOS's Energy Mode (PianoPolicy's profile):
//   ac-strong     external power and the battery not draining (BalanceGate, owner 13:1x; a source of >= 5 W, the state of charge
//                 >= 80 % always): the performance floor
//   ac-weak       external power with the battery draining under 80 % (or a source under 5 W): no CPU floor
//   battery-high  battery, High Power: the floor (the user chose performance); the launch pin as on power
//   battery-auto  battery, Automatic: today's policy; also a source not known yet (early boot), whatever the mode
//   low-power     Energy Mode Low Power, either source: a "just usable" cap; no boost (as before: Power Saver has no boosts)
//   battery-low   battery under the strict threshold (owner 12:4x; BatteryStrict: entered under 30 %, left at 33 %), whatever the
//                 mode: the Low Power cap, no floor, no launch pin above the cap. At or above it the battery states follow the mode.
// ac-strong gets the floor in Automatic and High Power (owner: on a charger that can give >= 10 W, hold a frequency floor;
// piano-cpufreq-ac-floor-auto=0 keeps it to High Power). Every floor is a Governor floor (never above the ceiling) and every cap a minimum: the thermal limit (95 C), the
// scene's skin steps, the battery-percentage limit and the hard caps always win.
enum class PowerState : uint8_t { acStrong = 0, acWeak = 1, batteryHigh = 2, batteryAuto = 3, lowPower = 4, batteryLow = 5 };
inline const char *powerStateName(PowerState s)
{
  return s == PowerState::acStrong ? "ac-strong" : s == PowerState::acWeak ? "ac-weak" : s == PowerState::batteryHigh ? "battery-high"
         : s == PowerState::batteryAuto ? "battery-auto" : s == PowerState::batteryLow ? "battery-low" : "low-power";
}
// batteryLow: BatteryStrict's verdict (only ever true on a measured battery)
inline PowerState powerState(bool measuredExternal, bool measuredBattery, bool inputStrong, bool lowPower, bool highPower,
                             bool batteryLow = false)
{
  if (measuredBattery && batteryLow) return PowerState::batteryLow;
  if (lowPower) return PowerState::lowPower;
  if (measuredExternal) return inputStrong ? PowerState::acStrong : PowerState::acWeak;
  return highPower && measuredBattery ? PowerState::batteryHigh : PowerState::batteryAuto;
}

// The battery's strict range (machdep.piano_cpufreq_battery_strict_pct: root, 0 off, else the percentage; boot default
// piano-cpufreq-battery-strict-pct, 30): on a measured battery, entered at a state of charge under pct, left at pct + 3 or more
// (30 -> 33 %), between them held; off external power or with pct 0 it is off at once; no reading (soc < 0) keeps the state.
class BatteryStrict {
 public:
  bool update(bool onBattery, int32_t soc, uint32_t pct)
  {
    if (!onBattery || !pct) return strict_ = false;
    if (soc < 0) return strict_;
    if (soc < int32_t(pct)) strict_ = true;
    else if (soc >= int32_t(pct) + 3) strict_ = false;
    return strict_;
  }
  bool strict() const { return strict_; }

 private:
  bool strict_ = false;
};

// The charger's capability in mW (BalanceGate's sanity minimum) from PianoPower's PianoCharge: a fresh PD contract (ContractValid) gives its voltage times the selected
// source object's current (ContractMV x SourceMA: 5 V 3 A = 15 W, 9 V 3 A = 27 W); any charger gives VBUS x AppliedICL (the input current
// limit the charger path was set to: SDP 5 V 0.5 A = 2.5 W, DCP 1.5 A = 7.5 W, QC 9 V 2 A = 18 W); the larger of the two (a contract
// briefly stale does not drop a PD charger to its ICL figure). VBUS under 4 V: no charger.
inline uint32_t chargerCapabilityMw(bool contractValid, uint32_t contractMv, uint32_t sourceMa, uint32_t vbusMv, uint32_t appliedIclMa)
{
  const uint64_t pd = contractValid ? uint64_t(contractMv) * sourceMa / 1000u : 0;
  const uint64_t icl = vbusMv >= 4000 ? uint64_t(vbusMv) * appliedIclMa / 1000u : 0;
  const uint64_t w = pd > icl ? pd : icl;
  return w > 1000000u ? 1000000u : uint32_t(w);
}

// The battery-balance latch (owner 2026-11-29 13:1x, the final AC rule): on external power performance is released (the floor, the
// launch pin; the GPU floor reads the same verdict, acReleased) as long as the battery is not draining. One reading a second:
//   - never released from a source under minSourceMw (5 W: a PC USB port, 2.5 W) or off external power (both reset the latch);
//   - plugged into a sane source: released at once;
//   - state of charge >= holdPct (80 %): always released, whatever the current (near full the charge current tapers to ~0 and,
//     with the charger's input limit lowered at the hold, the battery may cover load spikes; it tops back up);
//   - under holdPct: dropped after windowMs (60 s) of CONTINUOUS draining (owner: "持续净放电 60 秒"): every reading of the last
//     60 s under -deadbandMa (no charge / hold reading in it), all of it released and under holdPct, and their mean under -band, band =
//     graceMa (300 mA) from dropPct (70 %) up to holdPct, deadbandMa (100 mA) under dropPct (no extra grace); a net current at or
//     above -deadbandMa (charging, holding, a taper at ~0 mA) is never draining;
//   - once dropped: released again after every reading for returnMs (30 s) was at or above -deadbandMa, or at holdPct;
//   - flapping guard: a drop within stableMs (5 min) of the release before it doubles the next return hold (up to returnMaxMs,
//     5 min); 5 min released set it back to returnMs.
// No current reading: the latch holds; a state of charge unknown (soc < 0) counts as under dropPct.
struct BalanceConfig {
  uint32_t minSourceMw = 5000;
  int32_t deadbandMa = 100, graceMa = 300;
  uint32_t holdPct = 80, dropPct = 70;
  uint32_t windowMs = 60000, returnMs = 30000, returnMaxMs = 300000, stableMs = 300000;
};
class BalanceGate {
 public:
  bool update(uint64_t nowMs, bool external, uint32_t sourceMw, int32_t soc, bool currentValid, int32_t currentMa,
              const BalanceConfig &c)
  {
    if (!external || sourceMw < c.minSourceMw) {
      *this = BalanceGate();
      return false;
    }
    if (!active_) {
      active_ = released_ = true;
      releasedAtMs_ = windowAtMs_ = nowMs;
      returnHoldMs_ = c.returnMs;
    }
    if (currentValid) {
      push(nowMs, currentMa);
      if (currentMa >= -c.deadbandMa) {
        if (!holding_) {
          holding_ = true;
          holdingSinceMs_ = nowMs;
        }
        draining_ = false;
      } else {
        holding_ = false;
        if (!draining_) {
          draining_ = true;
          drainingSinceMs_ = nowMs;
        }
      }
    }
    const bool high = soc >= 0 && uint32_t(soc) >= c.holdPct;
    if (!released_ && (high || (holding_ && nowMs - holdingSinceMs_ >= returnHoldMs_ && nowMs - droppedAtMs_ >= returnHoldMs_))) {
      released_ = true;
      releasedAtMs_ = windowAtMs_ = nowMs;
    }
    if (high) windowAtMs_ = nowMs;   // the drain window counts only under holdPct
    if (released_ && nowMs - releasedAtMs_ >= c.stableMs) returnHoldMs_ = c.returnMs;
    if (released_ && !high && draining_ && nowMs - drainingSinceMs_ >= c.windowMs && nowMs - windowAtMs_ >= c.windowMs) {
      const int32_t band = soc >= 0 && uint32_t(soc) >= c.dropPct ? c.graceMa : c.deadbandMa;
      int32_t m = 0;
      if (mean(nowMs, c.windowMs, m) && m < -band) {
        if (dropped_ && nowMs - releasedAtMs_ < c.stableMs)
          returnHoldMs_ = returnHoldMs_ * 2 > c.returnMaxMs ? c.returnMaxMs : returnHoldMs_ * 2;
        released_ = false;
        dropped_ = true;
        droppedAtMs_ = nowMs;
        holding_ = false;
      }
    }
    return released_;
  }
  bool released() const { return released_; }
  uint32_t returnHoldMs() const { return returnHoldMs_; }
  // the mean net current over the window (telemetry); false without readings in it
  bool mean(uint64_t nowMs, uint32_t windowMs, int32_t &out) const
  {
    int64_t sum = 0;
    unsigned n = 0;
    for (unsigned i = 0; i < count_; ++i) {
      const Sample &x = ring_[(head_ + kRing - 1 - i) % kRing];
      if (x.ms + windowMs < nowMs || x.ms < windowAtMs_) break;
      sum += x.ma;
      ++n;
    }
    // at least half the window's 1 s readings (a gap in the gauge readings must not decide alone)
    if (!n || n < windowMs / 2000u) return false;
    out = int32_t(sum / n);
    return true;
  }

 private:
  static constexpr unsigned kRing = 128;
  struct Sample {
    uint64_t ms;
    int32_t ma;
  };
  void push(uint64_t ms, int32_t ma)
  {
    ring_[head_] = Sample{ms, ma};
    head_ = (head_ + 1) % kRing;
    if (count_ < kRing) ++count_;
  }
  Sample ring_[kRing] = {};
  unsigned head_ = 0, count_ = 0;
  bool active_ = false, released_ = false, dropped_ = false, holding_ = false, draining_ = false;
  uint64_t releasedAtMs_ = 0, windowAtMs_ = 0, droppedAtMs_ = 0, holdingSinceMs_ = 0, drainingSinceMs_ = 0;
  uint32_t returnHoldMs_ = 0;
};

// The shared verdict: performance released on external power. PianoThermal's CPU thread computes it (machdep.piano_cpufreq_state
// power_state=); the GPU side (PianoThermal.cpp's report to PianoA830) takes this instead of a latch of its own.
inline bool acReleased(PowerState s) { return s == PowerState::acStrong; }

// The GPU's power policy state (combined7: claude/ws-cadence on this PowerState; PianoA830's PianoGpuCeiling.h kPowerGovernor /
// kPowerFloor / kPowerLowCap, sent as "piano-gpu-power-state"), from the SAME computation as the CPU's (the measured source, the
// battery-balance verdict, the Energy Mode): ac-strong, ac-weak with High Power, and battery-high use the floor (piano-gpu-ac-floor).
// low-power uses the Low Power ceiling (piano-gpu-lpm-cap), and the remaining ac-weak and battery-auto use the GPU governor alone.
// battery-low maps to the ceiling too, but PianoThermal sends the state underneath it (powerState(..., batteryLow =
// false)) with the state of charge: the GPU's battery-strict rule is PianoA830's own (machdep.piano_gpu_battery_strict_pct), the
// CPU's is machdep.piano_cpufreq_battery_strict_pct; both default to 30 % (left at 33 %), so on the defaults they switch together.
enum class GpuPowerState : uint8_t { governor = 0, floor = 1, lowCap = 2 };
// piano-dark-idle bit 2: the GPU's floor released while dark too (the governor alone; the Low Power ceiling stays a ceiling).
inline GpuPowerState darkGpuPowerState(GpuPowerState g, bool dark) { return dark && g == GpuPowerState::floor ? GpuPowerState::governor : g; }
inline GpuPowerState gpuPowerState(PowerState s, bool highPower = false)
{
  if (acReleased(s) || s == PowerState::batteryHigh || (s == PowerState::acWeak && highPower))
    return GpuPowerState::floor;
  return s == PowerState::lowPower || s == PowerState::batteryLow ? GpuPowerState::lowCap : GpuPowerState::governor;
}

// The performance floor (machdep.piano_cpufreq_ac_floor: root, 0 off, else cpu6-7's floor in MHz, at most kAcFloorMaxMhz; boot
// default piano-cpufreq-ac-floor, 1958; cpu0-5's piano-cpufreq-ac-floor0, 1555) in ac-strong with High Power (and Automatic with
// autoToo: piano-cpufreq-ac-floor-auto, default 1) and in battery-high. The values are the hispeed levels (piano-cpufreq-hispeed1/0 1800 / 1500 MHz -> the slowest level
// at or above: 1958.4 / 1555.2), the level one busy load decision jumps to anyway: an interaction starts there instead of
// climbing from 1017.6 / 384 MHz, a light load does not sink under it. The upper bound is the stock daily scene's cpu6-7 cap
// below its first trigger (3072 MHz).
// piano-dark-idle bit 2 (2026-11-29, include/PianoDarkIdle.h): `dark` (the display-off mode holds) releases the floor: nothing interactive
// runs on a dark display, and the floor only shortens the first frames of an interaction (it comes back before the backlight).
constexpr uint32_t kAcFloorMaxMhz = 3072;
inline uint32_t perfFloorKhz(unsigned cluster, uint32_t pMhz, uint32_t eMhz, PowerState s, bool highPower, bool autoToo = false,
                             bool dark = false)
{
  if (!pMhz || dark) return 0;
  const bool on = s == PowerState::batteryHigh || (s == PowerState::acStrong && (highPower || autoToo));
  return on ? (cluster ? pMhz : eMhz) * 1000u : 0;
}

// The Low Power cap (machdep.piano_cpufreq_lpm_cap: root, 0 = the Power Saver caps alone as before, else cpu6-7's cap in MHz;
// boot default piano-cpufreq-lpm-cap, 1958; cpu0-5's piano-cpufreq-lpm-cap0, 1555), in low-power only, in MHz (the caller's capKhz
// admits the whole MHz; 0 none), on top of the Power Saver caps (piano-cpufreq-bat0/1, 1785 / 1958). "Just usable": cpu6-7 1958.4
// is the stock daily scene's cap at 37-39 C (Android's UI at a warm skin) and where a System Settings pane measured ~1.0 s
// (w7: the 1958 MHz skin step); one level lower (1689.6) is -14 % clock on the main thread. cpu0-5 1555.2 is the stock daily
// scene's cap at 41-44 C (background and system work; the UI threads run on cpu6-7). No launch pin can lift above it.
// battery-low takes the same cap whatever the mode; with the switch 0 there it takes the Power Saver caps (saverP / saverE), which
// Automatic and High Power do not otherwise apply (their profile's power is external).
inline uint32_t lowPowerCapMhz(unsigned cluster, uint32_t pMhz, uint32_t eMhz, PowerState s, uint32_t saverP = 0, uint32_t saverE = 0)
{
  if (s == PowerState::batteryLow) return pMhz ? (cluster ? pMhz : eMhz) : (cluster ? saverP : saverE);
  if (!pMhz || s != PowerState::lowPower) return 0;
  return cluster ? pMhz : eMhz;
}

// WALT-like demand (piano-cpufreq-walt, machdep.piano_cpufreq_walt; the stock governor is walt, its behaviour from its public
// design): per load window a core's work is its busy share times the cluster's frequency in that window (frequency-invariant,
// kHz-equivalent), a history of kWaltHist windows is kept, and the demand the governor sees is the larger of the latest window and
// the history's mean (WALT's default window statistic, "max of recent and average"). The cluster's demand is the max over its cores;
// the governor then wants demand / target (80 %: the 1.25 headroom), hispeed at >= 90 % busy, ups at once, downs held.
constexpr unsigned kWaltHist = 5;
inline uint32_t workKhz(uint32_t busyPermille, uint32_t khz) { return uint32_t(uint64_t(khz) * busyPermille / 1000u); }
struct WaltCore {
  uint32_t hist[kWaltHist] = {};
  uint8_t n = 0, at = 0;
  uint32_t push(uint32_t work)
  {
    hist[at] = work;
    at = uint8_t((at + 1) % kWaltHist);
    if (n < kWaltHist) ++n;
    uint64_t sum = 0;
    for (unsigned i = 0; i < n; ++i) sum += hist[i];
    const uint32_t mean = uint32_t(sum / n);
    return work > mean ? work : mean;
  }
  void reset() { n = at = 0; }
};

}  // namespace pianothermal::perf

#endif
