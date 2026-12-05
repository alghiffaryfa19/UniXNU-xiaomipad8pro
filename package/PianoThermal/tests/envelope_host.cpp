// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of Envelope.h (the hardware safety envelope, owner 2026-11-29 13:3x): the skin curve's rungs and hysteresis, the
// comparison with the stock daily scene at 37-44 C, the battery guard, and a model of cpuTick's full-table branch (Governor, the
// 95 C limit, the launch pin, the performance floor) that checks every poll: never above the junction limit, never above the skin
// ceiling's caps once it holds, never above the battery guard's caps, no floor while the battery is warm.
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. envelope_host.cpp -o /tmp/envelope_host && /tmp/envelope_host
#include "Envelope.h"
#include "Governor.h"
#include "Cluster.h"
#include "../../include/PianoDarkIdle.h"
#include <cstdio>
#include <initializer_list>

using namespace pianothermal;
using namespace pianothermal::perf;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

constexpr uint32_t kNcc1[] = {1017600, 1209600, 1401600, 1689600, 1958400, 2246400, 2438400, 2649600, 2841600, 3072000, 3283200,
                              3513600, 3801600, 4089600, 4204800, 4320000};
constexpr uint32_t kNcc0[] = {384000, 556800, 748800, 960000, 1152000, 1363200, 1555200, 1785600, 1996800, 2227200, 2400000, 2745600,
                              2918400, 3072000, 3321600, 3532800};
constexpr uint32_t kTop[2] = {3532800, 4320000};
static uint32_t orTop(unsigned cluster, uint32_t khz) { return khz ? khz : kTop[cluster]; }

// the rungs: rising triggers, falling caps, each clear point under its trigger and at or above the rung below's trigger - 1 C
static void testShape()
{
  for (unsigned c = 0; c < 2; ++c) {
    const Step *t = envelopeTable(c);
    for (unsigned i = 0; i < kEnvelopeSteps; ++i) {
      CHECK(t[i].clrMilli < t[i].trigMilli);
      CHECK(t[i].trigMilli < kTouchLimitMilli);
      if (i) {
        CHECK(t[i].trigMilli > t[i - 1].trigMilli);
        CHECK(t[i].khz <= t[i - 1].khz);
        CHECK(t[i].clrMilli >= t[i - 1].clrMilli);
      }
    }
    // the ceiling: the stock daily scene's own last caps; the emergency rung the slowest levels
    CHECK(t[kEnvelopeCeiling].khz == (c ? 1017600u : 748800u));
    CHECK(t[kEnvelopeSteps - 1].khz == (c ? 1017600u : 384000u));
    CHECK(t[kEnvelopeCeiling].trigMilli == 45000 && t[kEnvelopeCeiling].clrMilli == 44000);
    CHECK(t[0].trigMilli == 42000);   // nothing below 42 C
  }
  CHECK(kEnvelopeCeilingMilli + 3000 == kTouchLimitMilli);   // TS1 48 C - 3 C
  CHECK(kEnvelopeBoostLimitMilli == kEnvelopeCeilingMilli && kEnvelopeBoostClearMilli < kEnvelopeBoostLimitMilli);
}

// rising from cool: no cap under 42 C, then the rungs; at every 0.1 C from 37 to 44 C both clusters above the stock daily scene
static void testRisingAgainstComfort()
{
  for (unsigned c = 0; c < 2; ++c) {
    EnvelopeCap e;
    SceneCaps s;
    for (int32_t m = 30000; m <= 50000; m += 100) {
      const uint32_t env = e.update(c, true, m);
      s.update(c, Skin{true, m, kSkinMask});
      const uint32_t comfort = s.khz(Scene::normal);
      if (m < 42000) CHECK(env == 0);
      if (m >= 37000 && m <= 44000) CHECK(orTop(c, env) > orTop(c, comfort));   // higher than today at 37-44 C
      if (m >= 45000) CHECK(env <= envelopeTable(c)[kEnvelopeCeiling].khz && e.atCeiling());
      if (m >= 47000) CHECK(env == envelopeTable(c)[kEnvelopeSteps - 1].khz);
      // never above the nolimits scene's own cap where it has one (51 C)
      if (s.khz(Scene::nolimits)) CHECK(orTop(c, env) <= s.khz(Scene::nolimits));
    }
  }
  // the numbers the analysis quotes (rising): 42 C 2745.6 / 3072, 44 C 1996.8 / 1958.4 against the stock 1555.2 / 1017.6
  EnvelopeCap e0, e1;
  CHECK(e0.update(0, true, 42000) == 2745600 && e1.update(1, true, 42000) == 3072000);
  CHECK(e0.update(0, true, 44000) == 1996800 && e1.update(1, true, 44000) == 1958400);
  SceneCaps s;
  s.update(0, Skin{true, 44000, kSkinMask});
  CHECK(s.khz(Scene::normal) == 1555200);
  SceneCaps s1;
  s1.update(1, Skin{true, 44000, kSkinMask});
  CHECK(s1.khz(Scene::normal) == 1017600);
}

// hysteresis: each rung leaves only under its own clear point; the ceiling holds until under 44 C
static void testHysteresis()
{
  EnvelopeCap e;
  CHECK(e.update(1, true, 43200) == 2438400 && e.step() == 1);
  CHECK(e.update(1, true, 42100) == 2438400);              // over 42.0: held
  CHECK(e.update(1, true, 41900) == 3072000);              // under 42.0: one rung down (41.9 >= 41.0)
  CHECK(e.update(1, true, 40999) == 0 && e.step() == -1);  // under 41.0: no cap
  CHECK(e.update(1, true, 45000) == 1017600 && e.atCeiling());
  CHECK(e.update(1, true, 44100) == 1017600 && e.atCeiling());   // the ceiling held down to 44.0
  CHECK(e.update(1, true, 43990) == 1401600 && !e.atCeiling());  // under 44.0: the 44.5 rung (left under 43.5)
  CHECK(e.update(1, true, 43400) == 1958400);
  CHECK(e.update(0, true, 47000) == 384000 && e.atCeiling());
  CHECK(e.update(0, true, 45500) == 384000);               // the emergency rung held down to 45.0
  CHECK(e.update(0, true, 44900) == 748800 && e.atCeiling());   // then the ceiling, held to 44.0
  // a fault: the ceiling rung (or the emergency one when it holds), hysteresis kept
  EnvelopeCap f;
  CHECK(f.update(1, true, 40000) == 0);
  CHECK(f.update(1, false, 0) == 1017600 && f.atCeiling() && f.fault());
  CHECK(f.update(1, true, 40000) == 0 && !f.atCeiling());
  CHECK(f.update(0, true, 47500) == 384000 && f.update(0, false, 0) == 384000);
  // the boost latch on the envelope's points
  BoostLatch l;
  CHECK(!l.update(true, 44900, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  CHECK(l.update(true, 45000, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  CHECK(l.update(true, 43000, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  CHECK(!l.update(true, 42999, kEnvelopeBoostLimitMilli, kEnvelopeBoostClearMilli));
  // skinLimits: the selected policy's step and latch points
  EnvelopeCap e2;
  SceneCaps sc;
  e2.update(1, true, 43000);
  sc.update(1, Skin{true, 43000, kSkinMask});
  const SkinLimits a = skinLimits(true, e2, sc, Scene::normal), b = skinLimits(false, e2, sc, Scene::normal);
  CHECK(a.stepKhz == 2438400 && a.boostLimitMilli == 45000 && a.boostClearMilli == 43000);
  CHECK(b.stepKhz == 1401600 && b.boostLimitMilli == 48000 && b.boostClearMilli == 45000);
  const SkinLimits n = skinLimits(false, e2, sc, Scene::nolimits);
  CHECK(n.stepKhz == 0 && n.boostLimitMilli == 51000 && n.boostClearMilli == 49000);
}

static void testBatteryGuard()
{
  int32_t t = 0;
  CHECK(!batteryTemp(false, 0, false, 0, t));
  CHECK(batteryTemp(true, 41000, false, 0, t) && t == 41000);
  CHECK(batteryTemp(true, 41000, true, 43500, t) == 2 && t == 43500);       // the warmer counts
  CHECK(batteryTemp(true, 46000, true, 43500, t) == 1 && t == 46000);
  CHECK(batteryTemp(true, 50000, true, 50000, t) == 3 && t == 50000);
  CHECK(batteryTemp(false, 46000, true, 130000, t) == false);          // out of range: none
  CHECK(batteryTemp(true, 130000, true, 39000, t) && t == 39000);
  BatteryGuard g;
  CHECK(g.update(true, 44900) == BatteryHeat::normal);
  CHECK(g.update(true, 45000) == BatteryHeat::warm);
  CHECK(g.update(true, 43000) == BatteryHeat::warm);                   // held down to 43.0
  CHECK(g.update(true, 42999) == BatteryHeat::normal);
  CHECK(g.update(true, 48000) == BatteryHeat::hot);                    // straight to hot
  CHECK(g.update(true, 45500) == BatteryHeat::hot);
  CHECK(g.update(true, 44900) == BatteryHeat::warm);                   // under 45: warm, until under 43
  CHECK(g.update(true, 56000) == BatteryHeat::critical);
  CHECK(g.update(true, 50000) == BatteryHeat::critical);
  CHECK(g.update(true, 49900) == BatteryHeat::hot);
  CHECK(g.update(false, 0) == BatteryHeat::hot && g.unknown());        // no reading keeps a higher level
  CHECK(g.update(true, 40000) == BatteryHeat::normal && !g.unknown());
  CHECK(g.update(false, 0) == BatteryHeat::warm);                      // no reading is never cool: no release
  CHECK(g.update(true, 40000) == BatteryHeat::normal);
  // the actions
  CHECK(batteryDemoted(PowerState::acStrong, BatteryHeat::normal) == PowerState::acStrong);
  CHECK(batteryDemoted(PowerState::acStrong, BatteryHeat::warm) == PowerState::acWeak);
  CHECK(batteryDemoted(PowerState::batteryHigh, BatteryHeat::warm) == PowerState::batteryAuto);
  CHECK(batteryDemoted(PowerState::lowPower, BatteryHeat::hot) == PowerState::lowPower);
  CHECK(batteryDemoted(PowerState::batteryLow, BatteryHeat::critical) == PowerState::batteryLow);
  CHECK(perfFloorKhz(1, 1958, 1555, batteryDemoted(PowerState::acStrong, BatteryHeat::warm), true, true) == 0);
  CHECK(perfFloorKhz(1, 1958, 1555, batteryDemoted(PowerState::batteryHigh, BatteryHeat::warm), true, true) == 0);
  CHECK(perfFloorKhz(1, 1958, 1555, batteryDemoted(PowerState::acStrong, BatteryHeat::normal), true, true) == 1958000);
  CHECK(!batteryHoldsBoosts(BatteryHeat::warm) && batteryHoldsBoosts(BatteryHeat::hot) && batteryHoldsBoosts(BatteryHeat::critical));
  CHECK(batteryCapMhz(1, BatteryHeat::warm, 1958, 1555, 1958, 1785) == 0);
  CHECK(batteryCapMhz(1, BatteryHeat::hot, 1958, 1555, 1958, 1785) == 1958 && batteryCapMhz(0, BatteryHeat::hot, 1958, 1555, 1958, 1785) == 1555);
  CHECK(batteryCapMhz(1, BatteryHeat::hot, 0, 0, 1958, 1785) == 1958 && batteryCapMhz(0, BatteryHeat::hot, 0, 0, 1958, 1785) == 1785);
  CHECK(batteryCapMhz(0, BatteryHeat::critical, 1958, 1555, 1958, 1785) == 384 && batteryCapMhz(1, BatteryHeat::critical, 0, 0, 0, 0) == 1017);
}

// ------------------------------------------------------------------------------------------------- the full-table branch model
namespace envsim {
constexpr uint64_t kPollMs = 5;
struct Scenario {
  int32_t (*skin)(uint64_t ms);
  bool (*skinValid)(uint64_t ms);
  int32_t (*batt)(uint64_t ms);
  ThermalInput (*heat)(uint64_t ms);
  uint64_t launchEveryMs = 3000;   // an app launch this often (the launch pin, 1.5 s)
  uint64_t endMs = 60000;
  bool envelope = true, guard = true, highPower = false;
};
struct Result {
  unsigned polls = 0, aboveLimit = 0, aboveCeiling = 0, aboveBattery = 0, floorWhileWarm = 0, boostWhileHot = 0;
  uint64_t topMsCool = 0, coolMs = 0;          // ms at the cluster's top level while skin < 42 C and no heat
  uint32_t minKhzCool = 0xffffffffu;
};
inline Result run(unsigned c, const Scenario &p)
{
  Result r;
  const uint32_t *t = c ? kNcc1 : kNcc0;
  GovernorConfig gc;
  gc.externalKhz = capKhz(c ? 4320 : 3532);
  gc.batteryKhz = capKhz(c ? 1958 : 1785);
  gc.hispeedKhz = c ? 1800000 : 1500000;
  gc.stepMs = 5;
  Governor g;
  g.init(CpuMode::govern, gc, t, 16, c ? 13 : 15, 0);
  g.setRiseMs(100);
  EnvelopeCap env;
  SceneCaps scene;
  BoostLatch latch;
  BatteryGuard guard;
  const Scene sc = sceneFor(p.highPower);
  for (uint64_t ms = 0; ms < p.endMs; ms += kPollMs) {
    const ThermalInput th = p.heat ? p.heat(ms) : ThermalInput{true, -150, -70, false};
    g.thermal(th, ms);
    const bool sv = p.skinValid ? p.skinValid(ms) : true;
    const int32_t skin = p.skin(ms);
    env.update(c, sv, skin);
    scene.update(c, Skin{sv, skin, kSkinMask});
    const SkinLimits sl = skinLimits(p.envelope, env, scene, sc);
    latch.update(sv, skin, sl.boostLimitMilli, sl.boostClearMilli);
    const int32_t b = p.batt ? p.batt(ms) : 35000;
    int32_t bt = 0;
    const BatteryHeat heat = p.guard ? guard.update(batteryTemp(true, b, false, 0, bt), bt) : BatteryHeat::normal;
    const PowerState ps = batteryDemoted(powerState(true, false, true, false, p.highPower), heat);
    const bool boosts = sv && !latch.latched() && !batteryHoldsBoosts(heat);
    const uint64_t launchMs = p.launchEveryMs ? ms / p.launchEveryMs * p.launchEveryMs : 0;
    const BoostKind bk = boosts ? boostAt(ms * 1000000ull, launchMs ? launchMs * 1000000ull : 1, 1500, 0, 200) : BoostKind::none;
    const bool gateOk = g.limit() >= g.count() - 1u;
    const FullBoost fb = fullBoost({bk, gateOk, true, false, false, p.envelope || scene.allowsBoost(sc), c ? 4089u : 2745u,
                                    c ? 1958u : 1152u});
    const uint32_t stepKhz = sl.stepKhz;
    uint32_t perfKhz = stepKhz ? stepKhz : capKhz(c ? 4320 : 3532);
    if (capKhz(fb.capMhz) > perfKhz) perfKhz = capKhz(fb.capMhz);
    const uint32_t floorKhz = perfFloorKhz(c, 1958, 1555, ps, p.highPower, true);
    g.setBoostFloor(fb.floorKhz > floorKhz ? fb.floorKhz : floorKhz);
    g.setDownTicks(downTicksFor(100, 20));
    g.setRuntimeCaps(false, 0, perfKhz, true);
    // the tail of cpuTick: a skin fault (Perf.h skinFaultCap), the envelope's ceiling, the battery guard's cap
    if (!sv) g.setRuntimeCaps(false, 0, fullCapKhz(g.perfKhz(), skinFaultCap(c)));
    if (p.envelope && env.atCeiling()) g.setRuntimeCaps(false, 0, fullCapKhz(g.perfKhz(), env.khz()));
    const uint32_t bcap = capKhz(batteryCapMhz(c, heat, 1958, 1555, 1958, 1785));
    if (bcap) g.setRuntimeCaps(false, 0, fullCapKhz(g.perfKhz(), bcap));
    const unsigned level = ms % 20 == 0 ? g.tick({1000, PowerSource::external}) : g.enforce(PowerSource::external);
    const uint32_t khz = g.khz(level);
    ++r.polls;
    r.aboveLimit += level > g.limit();
    if (p.envelope && env.atCeiling() && khz > env.khz()) ++r.aboveCeiling;
    if (bcap && khz > bcap) ++r.aboveBattery;
    if (heat >= BatteryHeat::warm && floorKhz) ++r.floorWhileWarm;
    if (heat >= BatteryHeat::hot && fb.floorKhz) ++r.boostWhileHot;
    if (ms >= 1000 && sv && skin < 42000 && th.hotExcessDeci < 0 && heat == BatteryHeat::normal) {   // after the first ramp-up
      r.coolMs += kPollMs;
      if (khz == t[15]) r.topMsCool += kPollMs;
      if (khz < r.minKhzCool) r.minKhzCool = khz;
    }
  }
  return r;
}
// skin: 36 C, up 0.5 C/s to 49 C, held, down to 36 C (a sustained load against a ceiling it must respect)
inline int32_t rampSkin(uint64_t ms)
{
  const int64_t s = int64_t(ms);
  if (s < 26000) return 36000 + int32_t(s / 2);           // 36 -> 49 C
  if (s < 34000) return 49000;
  if (s < 60000) return 49000 - int32_t((s - 34000) / 2); // 49 -> 36 C
  return 36000;
}
inline int32_t coolSkin(uint64_t) { return 38000; }
inline int32_t battRamp(uint64_t ms)
{
  const int64_t s = int64_t(ms);
  if (s < 20000) return 40000 + int32_t(s * 16 / 20);     // 40 -> 56 C
  if (s < 30000) return 56000;
  return 56000 - int32_t((s - 30000) * 16 / 30);          // 56 -> 40 C
}
inline bool faultMid(uint64_t ms) { return ms < 20000 || ms >= 30000; }
inline ThermalInput hotEvery(uint64_t ms)   // the junction at its 95 C trip for 30 ms of every 700 ms
{
  return ms % 700 < 30 ? ThermalInput{true, 5, 85, false} : ms % 700 < 300 ? ThermalInput{true, -30, 50, false}
                                                                           : ThermalInput{true, -150, -70, false};
}
}  // namespace envsim

static void testModel()
{
  using namespace envsim;
  for (unsigned c = 0; c < 2; ++c) {
    // the skin ramp: never above the ceiling's caps once it holds, never above the junction limit
    Scenario a{rampSkin, nullptr, nullptr, nullptr};
    const Result ra = run(c, a);
    CHECK(ra.polls == 12000 && ra.aboveLimit == 0 && ra.aboveCeiling == 0 && ra.aboveBattery == 0);
    // cool skin, cool battery, no junction heat: the top level (the floor and the pin never pull it down)
    Scenario b{coolSkin, nullptr, nullptr, nullptr};
    const Result rb = run(c, b);
    CHECK(rb.coolMs > 0 && rb.topMsCool == rb.coolMs && rb.minKhzCool == kTop[c]);
    if (rb.topMsCool != rb.coolMs) std::printf("cool c%u: %llu of %llu ms at the top, min %u kHz\n", c, (unsigned long long)rb.topMsCool,
                                               (unsigned long long)rb.coolMs, rb.minKhzCool);
    // the battery ramp 40 -> 56 -> 40 C: no floor from 45 C, no boost from 48 C, the caps hold
    Scenario d{coolSkin, nullptr, battRamp, nullptr};
    const Result rd = run(c, d);
    CHECK(rd.aboveBattery == 0 && rd.floorWhileWarm == 0 && rd.boostWhileHot == 0 && rd.aboveLimit == 0);
    // junction heat on top of the ramp: the 95 C limit still wins every poll
    Scenario e{rampSkin, nullptr, battRamp, hotEvery};
    const Result re = run(c, e);
    CHECK(re.aboveLimit == 0 && re.aboveCeiling == 0 && re.aboveBattery == 0 && re.floorWhileWarm == 0);
    // a skin fault in the middle of the ramp: the ceiling's caps (and the stock fault caps) hold through it
    Scenario f{rampSkin, faultMid, nullptr, nullptr};
    const Result rf = run(c, f);
    CHECK(rf.aboveCeiling == 0 && rf.aboveLimit == 0);
    // High Power: the envelope also caps the nolimits scene's free band 45-51 C
    Scenario h{rampSkin, nullptr, nullptr, nullptr};
    h.highPower = true;
    const Result rh = run(c, h);
    CHECK(rh.aboveCeiling == 0 && rh.aboveLimit == 0);
    // policy 0 (the stock comfort scenes) keeps its behaviour: the model's comfort run is allowed above 45 C's caps (nolimits)
    Scenario k{rampSkin, nullptr, nullptr, nullptr};
    k.envelope = false;
    k.highPower = true;
    const Result rk = run(c, k);
    CHECK(rk.aboveLimit == 0);
  }
}

// combined8 (THERMAL-ENVELOPE.md 4.4 item 3): the GPU's power state under the battery guard (PianoThermal.cpp gpuPowerStateReport):
// normal = Perf.h gpuPowerState exactly (the guard off reads normal: today), warm = the demoted state (no GPU floor where the CPU loses
// its floor), hot and critical keep the floor off; the demotion is idempotent (the battery-strict branch is demoted
// again); the CPU's floor and the GPU's floor go off together.
static void testGpuPowerState()
{
  const PowerState all[] = {PowerState::acStrong, PowerState::acWeak, PowerState::batteryHigh, PowerState::batteryAuto,
                            PowerState::lowPower, PowerState::batteryLow};
  for (const PowerState s : all) {
    CHECK(gpuPowerStateGuarded(s, BatteryHeat::normal) == gpuPowerState(s));
    CHECK(gpuPowerStateGuarded(s, BatteryHeat::hot) == gpuPowerState(batteryDemoted(s, BatteryHeat::hot)));
    CHECK(gpuPowerStateGuarded(s, BatteryHeat::critical) == gpuPowerState(batteryDemoted(s, BatteryHeat::critical)));
    const GpuPowerState warm = gpuPowerStateGuarded(s, BatteryHeat::warm);
    CHECK(warm != GpuPowerState::floor);                                             // warm: never a floor
    CHECK(warm == gpuPowerState(batteryDemoted(s, BatteryHeat::warm)));
    CHECK(batteryDemoted(batteryDemoted(s, BatteryHeat::warm), BatteryHeat::warm) == batteryDemoted(s, BatteryHeat::warm));
    // the lower power states keep their own: Low Power / battery-low stay at the ceiling, the governor stays the governor
    if (gpuPowerState(s) != GpuPowerState::floor) CHECK(warm == gpuPowerState(s));
    for (const BatteryHeat h : {BatteryHeat::normal, BatteryHeat::warm, BatteryHeat::hot, BatteryHeat::critical}) {
      // the CPU floor (perfFloorKhz on the demoted state) and the GPU floor are on together or off together
      const PowerState d = batteryDemoted(s, h);
      const bool cpuFloor = perfFloorKhz(1, 1958, 1555, d, false, true) != 0;
      const bool gpuFloor = gpuPowerStateGuarded(s, h) == GpuPowerState::floor;
      CHECK(cpuFloor == gpuFloor);
      // never a floor and never more than the governor from warm up
      if (h != BatteryHeat::normal) CHECK(!gpuFloor);
    }
  }
  CHECK(gpuPowerStateGuarded(PowerState::acStrong, BatteryHeat::normal) == GpuPowerState::floor);
  CHECK(gpuPowerStateGuarded(PowerState::acStrong, BatteryHeat::warm) == GpuPowerState::governor);
  CHECK(gpuPowerStateGuarded(PowerState::batteryHigh, BatteryHeat::warm) == GpuPowerState::governor);
  CHECK(gpuPowerStateGuarded(PowerState::lowPower, BatteryHeat::warm) == GpuPowerState::lowCap);
  CHECK(gpuPowerStateGuarded(PowerState::acWeak, BatteryHeat::normal, true) == GpuPowerState::floor);
  CHECK(darkGpuPowerState(gpuPowerStateGuarded(PowerState::acWeak, BatteryHeat::normal, true), true) == GpuPowerState::governor);
  for (const BatteryHeat h : {BatteryHeat::warm, BatteryHeat::hot, BatteryHeat::critical}) {
    CHECK(gpuPowerStateGuarded(PowerState::acWeak, h, true) == GpuPowerState::governor);
    CHECK(gpuPowerStateGuarded(PowerState::acStrong, h, true) == GpuPowerState::governor);
  }
  // the guard's levels through the hysteresis, with the GPU state on an ac-strong charger
  BatteryGuard g;
  struct Row { int32_t milli; GpuPowerState want; };
  const Row rows[] = {{40000, GpuPowerState::floor},  {44999, GpuPowerState::floor},    {45000, GpuPowerState::governor},
                      {43000, GpuPowerState::governor}, {42999, GpuPowerState::floor},  {48000, GpuPowerState::governor},
                      {45000, GpuPowerState::governor},  {44999, GpuPowerState::governor}, {55000, GpuPowerState::governor},
                      {50000, GpuPowerState::governor},  {49999, GpuPowerState::governor},   {44999, GpuPowerState::governor},
                      {42999, GpuPowerState::floor}};
  for (const Row &r : rows) CHECK(gpuPowerStateGuarded(PowerState::acStrong, g.update(true, r.milli)) == r.want);
  CHECK(gpuPowerStateGuarded(PowerState::acStrong, g.update(false, 0)) == GpuPowerState::governor);   // no reading: no floor
}

// piano-dark-idle bit 2 (include/PianoDarkIdle.h): while dark the external-power floors go (CPU and GPU) in every power state, the
// ceilings stay (Low Power, the guard); lit, the floors as before; the tick and the firmware check while dark.
static void testDarkIdle()
{
  using namespace perf;
  for (PowerState s : {PowerState::acStrong, PowerState::batteryHigh, PowerState::acWeak, PowerState::batteryAuto, PowerState::lowPower,
                       PowerState::batteryLow}) {
    for (unsigned c = 0; c < 2; ++c) {
      CHECK(perfFloorKhz(c, 1958, 1555, s, true, true, true) == 0);
      CHECK(perfFloorKhz(c, 1958, 1555, s, true, true, false) == perfFloorKhz(c, 1958, 1555, s, true, true));
    }
    const GpuPowerState g = gpuPowerStateGuarded(s, BatteryHeat::normal);
    CHECK(darkGpuPowerState(g, true) == (g == GpuPowerState::floor ? GpuPowerState::governor : g));
    CHECK(darkGpuPowerState(g, false) == g);
    CHECK(darkGpuPowerState(gpuPowerStateGuarded(s, BatteryHeat::hot), true) == gpuPowerState(batteryDemoted(s, BatteryHeat::hot)));   // a ceiling stays
  }
  CHECK(perfFloorKhz(1, 1958, 1555, PowerState::acStrong, true, true, false) == 1958000);   // lit: back
  CHECK(pianodark::cpuTickMs(20, true, true) == pianodark::kCpuTickMs && pianodark::cpuTickMs(20, false, true) == 20);
  CHECK(pianodark::cpuTickMs(100, true, true) == 250 && pianodark::cpuTickMs(1000, true, true) == 1000);
  // the poll tiers keep theirs under a 250 ms base (Cluster.h pollPeriodMs takes the shorter): fast 10, clock 100, warm 250
  CHECK(pollPeriodMs(Poll::fast, 250, 250, 10, 100) == 10 && pollPeriodMs(Poll::clock, 250, 250, 10, 100) == 100);
  CHECK(pollPeriodMs(Poll::warm, 250, 250, 10, 100) == 250 && pollPeriodMs(Poll::base, 250, 250, 10, 100) == 250);
  CHECK(pianodark::cpuFwCheckMs(1000, true) == pianodark::kCpuFwCheckMs && pianodark::cpuFwCheckMs(1000, false) == 1000);
}

int main()
{
  testShape();
  testRisingAgainstComfort();
  testHysteresis();
  testBatteryGuard();
  testModel();
  testGpuPowerState();
  testDarkIdle();
  if (failures) {
    std::printf("envelope_host: %d of %d checks FAILED\n", failures, checks);
    return 1;
  }
  std::printf("envelope_host: all %d checks passed\n", checks);
  return 0;
}
