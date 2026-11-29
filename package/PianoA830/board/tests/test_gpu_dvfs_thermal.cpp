// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline board integration test for docs/drivers/gpu-dvfs-thermal.md.
// cc -std=c11 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -c ../../adreno830/platform/sm8750/Sm8750Tsens.c -o "$(dirname /tmp/test_gpu_dvfs_thermal)/test_gpu_dvfs_tsens.o" && c++ -std=c++20 -O1 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined -fno-sanitize-recover=all -DADRENO830_HOST_TEST -DADRENO830_MACOS -I.. -Ihost-include -I../../adreno830 -I../../adreno830/tests -I../../adreno830/platform/sm8750 -I../../../include test_gpu_dvfs_thermal.cpp ../../adreno830/A830Dcvs.cpp ../../adreno830/A830PowerState.cpp ../../adreno830/A830Recovery.cpp "$(dirname /tmp/test_gpu_dvfs_thermal)/test_gpu_dvfs_tsens.o" -o /tmp/test_gpu_dvfs_thermal && /tmp/test_gpu_dvfs_thermal
#include "A830PowerFakes.h"
#include "A830Qualification.h"
#include "A830QualificationTop.h"
#include "PianoGpuCeiling.h"
#include "../../../include/PianoGpuBattery.h"
#include "PianoGpuInputs.h"
#include "../../../PianoPolicy/Policy.h"
#include "../../../PianoThermal/BoardTemps.h"
#include "../../../PianoThermal/Envelope.h"
#include <algorithm>
#include <atomic>
#include <iterator>
#include <thread>
#include <vector>

namespace {

using pianothermal::adc::channelIndex;
using pianothermal::adc::Snapshot;

constexpr Adreno830Level bin2[] = PIANO_GPU_BIN2_LEVELS;
constexpr uint32_t ddr[] = PIANO_GPU_DDR_KBPS;
constexpr A830DcvsTable table{bin2, std::size(bin2), ddr, std::size(ddr)};
constexpr uint32_t expectedMhz[] = {160, 222, 342, 389, 443, 525, 607, 660, 734, 832, 900, 967, 1050, 1100};
static_assert(std::size(bin2) == std::size(expectedMhz));
constexpr uint64_t ms = 1'000'000;
constexpr int adcChannels[] = {channelIndex("batt"), channelIndex("quiet"), channelIndex("charger"),
                               channelIndex("wifi"), channelIndex("msm"), channelIndex("xo")};
static_assert(std::size(adcChannels) == PIANO_SKIN_COUNT);

A830PowerState power;
A830Recovery recovery;
A830Dcvs dcvs;
A830Qualification guard;
pianogpu::CeilingSlots slots;
unsigned unsafeExits;
unsigned lowVotes;

void boot(uint32_t maxMhz = 1100, uint8_t skinTable = 1)
{
  adreno830_dcvs_set_ceiling(0);
  resetAll();
  power = {};
  recovery = {};
  dcvs = {};
  guard = {};
  slots = {};
  unsafeExits = lowVotes = 0;
  adreno830_profile_value = A830ProfileAnnibale;
  gQueuePower = &power;
  CHECK(power.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
  A830RecoveryOps recoveryOps = gRecoveryOps;
  recoveryOps.qualificationLowVote = [](void *, bool) {
    CHECK(gEnv.locked && power.qualificationBlocked() && power.qualificationEffectiveCap() == 1);
    ++lowVotes;
    return kIOReturnSuccess;
  };
  CHECK(recovery.init(A830RecoveryConfig{}, gIo, gPowerEnv, gPowerOps, recoveryOps, &power) == kIOReturnSuccess);
  power.start(1, 2);
  guard.init(&power, &recovery, true, [](void *, A830ExitOrigin origin) {
    CHECK(origin == A830ExitOrigin::Raw105);
    ++unsafeExits;
  });
  guard.fullopp();
  guard.daily();
  CHECK(guard.setTop(14));
  guard.thermal().skinTable = skinTable;

  A830DcvsConfig config;
  config.qualificationR3b = config.qualification607 = config.kgsl = config.acd = true;
  config.maxGiven = true;
  config.maxLevel = 14;
  config.maxMhz = maxMhz;
  config.minMhz = 222;
  config.initialLevel = 1;
  config.windowMs = 10;
  config.idleMs = 80;
  config.sustainKhz = 0;
  A830DcvsOps ops = gDcvsOps;
  ops.qualificationService = [](void *, uint64_t now) { guard.checkLease(now); };
  ops.qualificationThermal = [](void *) { return guard.thermalSnapshot(); };
  CHECK(dcvs.init(config, table, gIo, gPowerEnv, ops, &power, &recovery, nullptr) == kIOReturnSuccess);
  CHECK(dcvs.start() == kIOReturnSuccess);
}

struct Sensors {
  Snapshot adc;
  piano_skin_temps skin{};
  uint32_t gpuValid = 0xff;
  int16_t die = 706;
  // combined8: >= 0 = PianoThermal's skin policy in the version-2 reading, and the qualification thread's table choice
  // (A830R3bThermal::selectTable with the board's machdep.piano_gpu_skin_table) before each guard round; -1 = the table set by boot()
  int policy = -1;
  uint32_t boardTable = 1, overrideMode = 0;
  bool attached = false;

  void refreshAdc(int32_t skinMilli, int32_t xoMilli = 40000)
  {
    adc.state = PIANO_BOARD_TEMPS_RUNNING;
    adc.periodMs = 5000;
    ++adc.rounds;
    // Equal synthetic thermistor values give the requested proxy through the documented weights and integer rounding.
    const int32_t ntc = ((skinMilli - 1600) * 1000 + 942) / 943;
    for (const int channel : adcChannels) {
      adc.validMask |= 1u << channel;
      adc.atUs[channel] = gEnv.now / 1000;
      adc.milliC[channel] = ntc;
    }
    adc.milliC[channelIndex("xo")] = xoMilli;
  }

  void refreshSkin()
  {
    skin.version = PIANO_SKIN_TEMPS_VERSION;
    CHECK(pianothermal::adc::fillSkinTemps(adc, gEnv.now / 1000, &skin, 2, policy >= 0 ? uint32_t(policy) : 0u));
  }

  void heartbeat()
  {
    const Sm8750TsensIo tsens{this, [](void *context, uint32_t offset) -> uint32_t {
      const auto &s = *static_cast<Sensors *>(context);
      const unsigned zone = (offset - Sm8750TsensStatusBase) / Sm8750TsensStatusStride - Sm8750TsensGpuFirst;
      CHECK(zone < Sm8750TsensGpuSensors);
      const int16_t deci = zone == 7 ? s.die : s.die - 20;
      return (s.gpuValid & (1u << zone) ? uint32_t(Sm8750TsensValidBit) : 0u) |
             (uint32_t(deci) & Sm8750TsensTempMask);
    }};
    Sm8750TsensSample gpu{};
    Sm8750TsensReadGpu(&tsens, &gpu);
    piano_gpu_temps board{};
    board.version = PIANO_GPU_TEMPS_VERSION;
    const bool ok = pianothermal::adc::fillGpuTemps(adc, gEnv.now / 1000, &board);
    refreshSkin();
    if (policy >= 0) guard.thermal().selectTable(&skin, boardTable, overrideMode, attached);
    guard.tick(gEnv.now, gpu, board, ok, false, &skin);
  }

  void tick(unsigned elapsedMs = 100)
  {
    gEnv.now += elapsedMs * ms;
    heartbeat();
    service(elapsedMs);
  }

  void setSkin(int32_t skinMilli, int32_t xoMilli = 40000)
  {
    refreshAdc(skinMilli, xoMilli);
    refreshSkin();
    CHECK(skin.virtual_valid && skin.virtual_milli_c == skinMilli);
    tick();
  }

  static void service(unsigned elapsedMs)
  {
    gHw.busyTicks += uint64_t(A830_XO_HZ) * elapsedMs / 1000;
    dcvs.noteSubmit();
    dcvs.serviceTick(gEnv.now);
  }

  // Wait for the two auto-arm rounds, then let the cool die ladder climb from level 3 to 14.
  void warmup(int32_t skinMilli)
  {
    const uint64_t start = gEnv.now;
    for (unsigned i = 0; i <= 280; ++i) {
      gEnv.now = start + i * 100 * ms;
      if (i % 50 == 0) refreshAdc(skinMilli);
      heartbeat();
      service(100);
      if (i < 50) CHECK(!guard.high() && dcvs.ceiling() <= 3);
      if (i == 50) CHECK(guard.high());
    }
    CHECK(guard.high() && guard.thermal().step == 14 && !guard.reason());
  }
};

void setCeiling(uintptr_t client, uint32_t khz)
{
  bool changed;
  CHECK(slots.set(client, khz, &changed));
  if (changed) adreno830_dcvs_set_ceiling(slots.effective);
}

void expectVote(uint8_t level, uint32_t khz)
{
  if (dcvs.ceiling() != level || dcvs.level() != level || power.votedLevel() != level)
    std::fprintf(stderr, "expected %u, ceiling %u voted %u, table %u skin %d band %u inherited %u pack kHz %u\n",
                 level, dcvs.ceiling(), power.votedLevel(), guard.thermal().skinTable, guard.thermal().skinMilli,
                 guard.thermal().activeBand(), guard.thermal().previousBand, slots.packKhz);
  CHECK(dcvs.ceiling() == level && dcvs.level() == level && power.votedLevel() == level);
  CHECK(dcvs.khz(level) == khz && !gOps.votes.empty() && gOps.votes.back().first == level);
}

void testLadder()
{
  boot();
  for (uint8_t level = 1; level <= table.count; ++level) {
    const uint32_t khz = expectedMhz[level - 1] * 1000;
    CHECK(dcvs.khz(level) == khz && Adreno830FulloppMhz[level] == expectedMhz[level - 1]);
    CHECK(dcvs.levelAtLeast(khz) == level && dcvs.levelAtMost(khz) == level);
    CHECK(dcvs.levelAtMost(khz - 1) == (level == 1 ? 1 : level - 1));
    CHECK(dcvs.levelAtLeast(khz + 1) == (level == table.count ? level : level + 1));
    if (level > 1) CHECK(dcvs.khz(level - 1) < khz);
  }
  CHECK(dcvs.levelAtLeast(0) == 1 && dcvs.levelAtMost(UINT32_MAX) == 14);
  for (uint8_t invalid : {0, 15, 16, 255}) {
    CHECK(!dcvs.khz(invalid) && !dcvs.busOf(invalid));
    CHECK(!guard.setTop(invalid) && guard.top() == 14);
  }
  Adreno830Board board{};
  board.flags = 1u << Adreno830KnobDcvsMax;
  board.qualification_r3b = board.qualification_fullopp = 1;
  board.knobs.dcvs_max_mhz = 1100;
  board.knobs.maxlevel = 14;
  CHECK(adreno830_qualification_top(&board) == 14);
  for (uint32_t invalid : {0u, 15u, 256u + 14, UINT32_MAX}) {
    board.knobs.maxlevel = invalid;
    CHECK(adreno830_qualification_top(&board) == 0);
  }
  A830DcvsConfig config;
  for (uint8_t invalid : {0, 15, 255}) {
    config.initialLevel = invalid;
    A830Dcvs rejected;
    CHECK(rejected.init(config, table, gIo, gPowerEnv, gDcvsOps, &power, nullptr, nullptr) == kIOReturnBadArgument);
  }

  // An unrestricted, cool guard lets DCVS visit every OPP via consecutive cap requests.
  Sensors sensors;
  sensors.warmup(22000);
  expectVote(14, 1100000);
  for (uint8_t level = 13; level >= 1; --level) {
    setCeiling(2, expectedMhz[level - 1] * 1000);
    sensors.tick();
    expectVote(level, expectedMhz[level - 1] * 1000);
  }
  for (uint8_t level = 2; level <= 14; ++level) {
    setCeiling(2, expectedMhz[level - 1] * 1000);
    sensors.tick();
    expectVote(level, expectedMhz[level - 1] * 1000);
  }

  // Exercise the 1050 MHz devfreq limit as an explicit frequency cap. The board table still has level 14.
  boot(1050);
  sensors = {};
  sensors.warmup(22000);
  expectVote(13, 1050000);
}

void expectThermalVote(uint8_t level)
{
  CHECK(uint8_t(guard.thermalSnapshot()) == level);
  expectVote(level, expectedMhz[level - 1] * 1000);
}

void testSkinBands()
{
  struct Band {int32_t enter, release; uint8_t level;};
  const Band docked[] = {{35000, 33000, 13}, {45000, 43000, 12}, {47000, 45000, 11}, {49000, 47000, 10},
                         {51000, 49000, 9}, {53000, 51000, 7}, {55000, 53000, 6}};
  const Band handheld[] = {{25000, 23000, 13}, {45000, 42000, 9}};
  // combined8: the hardware safety envelope (skin table 2), the CPU curve's points
  const Band envelope[] = {{42000, 41000, 13}, {43000, 42000, 12}, {44000, 43000, 10}, {44500, 43500, 9}, {45000, 44000, 9},
                           {47000, 45000, 7}};
  const Band cover[] = {{46000, 44000, 13}, {48000, 46000, 11}, {50000, 48000, 9}, {53000, 51000, 7}, {56000, 54000, 3}};
  for (uint8_t selector : {0, 1, 2, 3}) {
    boot(1100, selector);
    Sensors sensors;
    sensors.warmup(22000);
    const Band *bands = selector == 3 ? cover : selector == 2 ? envelope : selector ? docked : handheld;
    const unsigned count = selector == 3 ? std::size(cover) : selector == 2 ? std::size(envelope) : selector ? std::size(docked) : std::size(handheld);
    for (unsigned i = 0; i < count; ++i) {
      const Band &band = bands[i];
      const uint8_t previous = i ? bands[i - 1].level : 14;
      sensors.setSkin(band.enter - 1);
      expectThermalVote(previous);
      sensors.setSkin(band.enter);
      expectThermalVote(band.level);
      if (selector == 1) CHECK(guard.thermal().band == i + 1);
      if (selector == 2) CHECK(guard.thermal().envBand == i + 1 && guard.thermal().activeBand() == i + 1);
      sensors.setSkin(band.enter - 1);
      expectThermalVote(band.level);
      sensors.setSkin(band.release);
      expectThermalVote(band.level);
      sensors.setSkin(band.release - 1);
      expectThermalVote(previous);
      sensors.setSkin(band.enter);
      expectThermalVote(band.level);
    }
    sensors.setSkin(22000);
    expectThermalVote(14);
    sensors.setSkin(22000, 77999);
    expectThermalVote(14);
    sensors.setSkin(22000, 78000);
    expectThermalVote(9);
    sensors.setSkin(22000, 70000);
    expectThermalVote(9);
    sensors.setSkin(22000, 69999);
    expectThermalVote(14);
  }
}

void testSkinFaults()
{
  boot();
  Sensors sensors;
  sensors.warmup(22000);
  expectThermalVote(14);
  const uint32_t wifi = 1u << channelIndex("wifi");
  const uint32_t charger = 1u << channelIndex("charger");

  // A stale skin thermistor expires after two ADC periods while the guard's msm/quiet input stays healthy.
  sensors.adc.atUs[channelIndex("batt")] = gEnv.now / 1000 - 10'000'000;
  sensors.refreshSkin();
  CHECK(sensors.skin.virtual_valid);
  sensors.tick(1);
  sensors.refreshSkin();
  CHECK(!sensors.skin.virtual_valid);
  sensors.tick();
  expectThermalVote(9);
  CHECK(guard.high() && guard.thermal().cause == A830R3bThermal::CauseSkinUnknown);

  // A partial snapshot and an out-of-range XO both prevent a return to full operation.
  sensors.refreshAdc(22000);
  sensors.adc.validMask &= ~wifi;
  sensors.refreshSkin();
  sensors.tick();
  expectThermalVote(9);
  sensors.setSkin(22000, 125001);
  CHECK(!guard.thermal().skinValid);
  expectThermalVote(9);
  sensors.refreshAdc(22000);
  sensors.adc.validMask &= ~charger;
  sensors.refreshSkin();
  sensors.tick();
  expectThermalVote(9);
  sensors.adc.pinHeldMask = charger;
  sensors.refreshSkin();
  CHECK(sensors.skin.virtual_valid && !((sensors.skin.virtual_used >> PIANO_SKIN_CHARGER) & 1u));
  sensors.tick();
  expectThermalVote(14);

  // Unknown skin retains the previous lower ceiling across table changes until a fresh reading can release it.
  sensors.setSkin(55000);
  expectThermalVote(6);
  sensors.adc.disabledMask = wifi;
  guard.thermal().skinTable = 0;
  sensors.refreshSkin();
  sensors.tick();
  expectThermalVote(6);
  CHECK(guard.thermal().band == 7 && guard.thermal().skin45 && guard.high());
  guard.thermal().skinTable = 1;
  sensors.tick();
  expectThermalVote(6);
  sensors.adc.disabledMask = 0;
  sensors.setSkin(53000);
  expectThermalVote(6);
  sensors.setSkin(52999);
  expectThermalVote(7);
}

void testInconsistentSkinSnapshot()
{
  Sensors sensors;
  sensors.refreshAdc(22000);
  sensors.refreshSkin();
  A830R3bThermal thermal;
  thermal.useAndroid();
  thermal.skinTick(&sensors.skin);
  CHECK(thermal.skinValid && thermal.skinCap == 14);
  // A producer can only omit the charger from the validity mask if its
  // virtual sensor also omitted it from the calculation.
  auto inconsistent = sensors.skin;
  inconsistent.valid &= ~(1u << PIANO_SKIN_CHARGER);
  thermal.skinTick(&inconsistent);
  CHECK(!thermal.skinValid && thermal.skinCap == 9);
  inconsistent = sensors.skin;
  inconsistent.disabled = 1u << PIANO_SKIN_XO;
  thermal.skinTick(&inconsistent);
  CHECK(!thermal.skinValid && thermal.skinCap == 9);
  thermal.skinTick(&sensors.skin);
  CHECK(thermal.skinValid && thermal.skinCap == 14);
}

void testHotSkinWithInvalidXo()
{
  boot();
  Sensors sensors;
  sensors.warmup(34000);
  expectThermalVote(14);
  CHECK(guard.thermal().skinValid);

  const uint32_t xo = 1u << channelIndex("xo");
  sensors.refreshAdc(55000);
  sensors.adc.validMask &= ~xo;
  sensors.refreshSkin();
  CHECK(sensors.skin.virtual_valid && sensors.skin.virtual_milli_c == 55000 &&
        !(sensors.skin.valid & (1u << PIANO_SKIN_XO)));
  const size_t votes = gOps.votes.size();
  sensors.tick();
  CHECK(!guard.thermal().skinValid && power.qualificationCap() == 6);
  CHECK(gOps.votes.size() == votes + 1 && dcvs.khz(gOps.votes.back().first) <= 525000);
  expectThermalVote(6);

  sensors.setSkin(53000);
  CHECK(guard.thermal().skinValid);
  expectThermalVote(6);
  // Cooling with XO still missing must hold the binding cap until both inputs are valid.
  sensors.refreshAdc(32000);
  sensors.adc.validMask &= ~xo;
  sensors.refreshSkin();
  sensors.tick();
  CHECK(!guard.thermal().skinValid);
  expectThermalVote(6);

  sensors.setSkin(32000);
  CHECK(guard.thermal().skinValid && guard.thermal().skinCap == 14 && power.qualificationCap() == 14);
  CHECK(guard.high() && !guard.reason());
}

void testAdvancingAdcRounds()
{
  boot();
  Sensors sensors;
  sensors.setSkin(22000);
  const Snapshot first = sensors.adc;
  for (unsigned i = 0; i < 49; ++i) sensors.tick();
  CHECK(!guard.high() && guard.thermal().entryRounds == 1);

  sensors.refreshAdc(22000);
  const Snapshot second = sensors.adc;
  sensors.adc.rounds = first.rounds;
  sensors.refreshSkin();
  sensors.tick();
  CHECK(guard.thermal().healthy && !guard.high() && dcvs.ceiling() == 3);

  for (const char *channel : {"msm", "quiet"}) {
    sensors.adc = second;
    const int i = channelIndex(channel);
    sensors.adc.atUs[i] = first.atUs[i];
    sensors.refreshSkin();
    sensors.tick();
    CHECK(guard.thermal().healthy && !guard.high() && dcvs.ceiling() == 3);
  }

  sensors.adc = second;
  sensors.refreshSkin();
  sensors.tick();
  CHECK(guard.thermal().healthy && guard.ready() && guard.high());
}

void expectHardFallback(Sensors &sensors, A830QualReason reason, unsigned exits = 0)
{
  sensors.tick();
  CHECK(!guard.high() && power.qualificationLatched() && guard.reason() == reason);
  CHECK(unsafeExits == exits && lowVotes == 0 && !recovery.pending() && !power.qualificationBlocked());
  CHECK(power.votedLevel() == 1 && power.votedBus() == 2 && dcvs.level() == 1 && dcvs.ceiling() == 1);
  sensors.die = 706;
  sensors.gpuValid = 0xff;
  sensors.setSkin(22000);
  sensors.setSkin(22000);
  CHECK(!guard.high() && guard.ready() && !guard.arm() && guard.reason() == reason);
  CHECK(dcvs.level() == 1 && dcvs.ceiling() == 1 && lowVotes == 0 && unsafeExits == exits);
}

void testHardFaults()
{
  for (uint32_t valid : {0xfeu, 0u}) {
    boot();
    Sensors sensors;
    sensors.warmup(22000);
    sensors.gpuValid = valid;
    expectHardFallback(sensors, A830QualSensor);
  }

  boot();
  Sensors sensors;
  sensors.warmup(22000);
  sensors.die = -401;
  expectHardFallback(sensors, A830QualSensor);

  for (const char *channel : {"msm", "quiet"}) {
    boot();
    sensors = {};
    sensors.warmup(22000);
    const int sensor = channelIndex(channel);
    sensors.adc.atUs[sensor] = (gEnv.now + 100 * ms) / 1000 - 10'000'000;
    sensors.tick();
    CHECK(guard.high());
    expectHardFallback(sensors, A830QualSensor);

    boot();
    sensors = {};
    sensors.warmup(22000);
    sensors.adc.milliC[sensor] = 125001;
    expectHardFallback(sensors, A830QualSensor);

    boot();
    sensors = {};
    sensors.warmup(22000);
    sensors.adc.validMask &= ~(1u << sensor);
    expectHardFallback(sensors, A830QualSensor);
  }

  boot();
  sensors = {};
  sensors.warmup(22000);
  // A late heartbeat expires the permit even with otherwise fresh readings.
  gEnv.now += 151 * ms;
  expectHardFallback(sensors, A830QualSensor);

  for (int16_t die : {1000, 1049, 1050}) {
    boot();
    sensors = {};
    sensors.warmup(22000);
    sensors.die = die;
    if (die == 1050) {
      sensors.gpuValid = 0x80;  // a single VALID hotspot still invokes the independent unsafe exit
      sensors.adc.validMask = 0;
    }
    expectHardFallback(sensors, A830QualGpuHot, die == 1050 ? 1 : 0);
  }

  boot();
  sensors = {};
  sensors.warmup(22000);
  sensors.setSkin(22000, 89999);
  expectThermalVote(9);
  sensors.refreshAdc(22000, 90000);
  sensors.refreshSkin();
  expectHardFallback(sensors, A830QualBoardHot);
}

void testFilteredDieStep()
{
  boot();
  Sensors sensors;
  sensors.warmup(22000);
  sensors.die = 999;
  for (unsigned i = 0; i < 10; ++i) sensors.tick();
  expectThermalVote(12);
  sensors.die = 949;
  sensors.tick();
  CHECK(guard.thermal().raw < 950 && guard.thermal().filter16 >= 950 * 16);
  CHECK(guard.thermal().downs == 3 && guard.high());
  expectThermalVote(11);
}

pianopolicy::Config energyConfig()
{
  pianopolicy::Config config;
  config.act = config.lpmOnly = config.gpuNeeded = true;
  return config;
}

void applyEnergyMode(pianopolicy::Engine &engine, pianopolicy::Inputs inputs, uint32_t profile, uint32_t khz,
                     bool profileChanged = true)
{
  using namespace pianopolicy;
  inputs.gpuClients = pianogpu::kCeilingClients;
  bool profileAction = false;
  const bool slotChanged = engine.gpuWritten() != khz;
  const Actions actions = engine.step(inputs, gEnv.now / ms);
  CHECK(actions.n == unsigned(profileChanged) + unsigned(slotChanged));
  for (unsigned i = 0; i < actions.n; ++i) {
    const Action &action = actions.a[i];
    if (action.kind == Kind::thermalProfile) {
      CHECK(!profileAction && action.value == profile);
      profileAction = true;
      engine.profileDone(action.value, Result::taken);
    } else if (action.kind == Kind::gpuCeiling) {
      CHECK(action.client == pianogpu::kCeilingPolicy && action.value == khz);
      setCeiling(action.client, action.value);
      CHECK(engine.gpuDone(action.value, Result::taken, inputs.thermal, action.client).n == 0);
    } else {
      CHECK(false);
    }
  }
  CHECK(profileAction == profileChanged);
  CHECK(engine.gpuOwnSlot() && engine.gpuWritten() == khz && slots.khz[pianogpu::kCeilingPolicy] == khz);
}

void testEnergyModes()
{
  using namespace pianopolicy;
  for (const Power source : {Power::external, Power::battery}) {
    boot();
    Sensors sensors;
    sensors.warmup(45800);
    Engine engine(energyConfig());
    Inputs input;
    input.power = source;
    input.thermalProfiles = kThermalPerformance;
    applyEnergyMode(engine, input, kThermalBalanced, 0);
    expectThermalVote(12);
    input.lpm = true;
    applyEnergyMode(engine, input, kThermalSaver, 342000);
    sensors.tick();
    expectVote(3, 342000);
    CHECK(uint8_t(guard.thermalSnapshot()) == 12 && slots.holder() == pianogpu::kCeilingPolicy);

    // Thermal slot 0 can lower the cap even during Low Power. High Power and Balanced leave that slot in force.
    input.thermal = Thermal::passive;
    setCeiling(pianogpu::kCeilingThermal, 160000);
    sensors.tick();
    expectVote(1, 160000);
    input.hpm = true;
    applyEnergyMode(engine, input, kThermalSaver, 342000, false);
    sensors.tick();
    expectVote(1, 160000);
    input.lpm = false;
    applyEnergyMode(engine, input, kThermalPerformance, 0);
    if (source == Power::external) {
      using namespace pianothermal::perf;
      const PowerState weak = powerState(true, false, false, false, true);
      const uint32_t state = uint32_t(gpuPowerStateGuarded(weak, BatteryHeat::normal, true));
      const uint32_t floor = pianogpu::powerFloorMhz(state, pianogpu::kAcFloorDefaultMhz);
      CHECK(weak == PowerState::acWeak && floor == 607);
      dcvs.setAcFloor(floor * 1000u);
    }
    sensors.tick();
    expectVote(1, 160000);
    input.hpm = false;
    applyEnergyMode(engine, input, kThermalBalanced, 0);
    dcvs.setAcFloor(0);
    sensors.tick();
    expectVote(1, 160000);
    CHECK(slots.holder() == pianogpu::kCeilingThermal);
    setCeiling(pianogpu::kCeilingThermal, 0);
    sensors.tick();
    expectThermalVote(12);

    input.thermal = Thermal::normal;
    input.hpm = true;
    applyEnergyMode(engine, input, kThermalPerformance, 0);
    input.power = source == Power::external ? Power::battery : Power::external;
    applyEnergyMode(engine, input, kThermalPerformance, 0, false);
    sensors.tick();
    CHECK(guard.thermal().skinTable == 1);
    expectThermalVote(12);
    guard.thermal().skinTable = 0;
    sensors.tick();
    expectThermalVote(9);
    input.hpm = false;
    applyEnergyMode(engine, input, kThermalBalanced, 0);
    sensors.tick();
    expectThermalVote(9);
  }
}

void testEnergyModeSkinTransitions()
{
  using namespace pianopolicy;
  constexpr unsigned automatic = 0, low = 1, high = 2;
  constexpr uint32_t profiles[] = {kThermalBalanced, kThermalSaver, kThermalPerformance};
  constexpr unsigned transitions[] = {automatic, low, high, automatic, high, low, automatic};
  for (const Power source : {Power::external, Power::battery}) {
    for (const uint8_t docked : {0, 1}) {
      boot(1100, docked);
      Sensors sensors;
      sensors.warmup(22000);
      Engine engine(energyConfig());
      Inputs input;
      input.power = source;
      input.thermalProfiles = kThermalPerformance;
      unsigned previous = 3;
      const auto checkMode = [&](unsigned mode, uint8_t skinLevel, uint8_t passive = 0) {
        input.lpm = mode == low;
        input.hpm = mode == high;
        applyEnergyMode(engine, input, profiles[mode], input.lpm ? 342000 : 0, mode != previous);
        previous = mode;
        sensors.tick();
        CHECK(uint8_t(guard.thermalSnapshot()) == skinLevel);
        const uint8_t level = passive ? passive : input.lpm ? 3 : skinLevel;
        expectVote(level, expectedMhz[level - 1] * 1000);
      };
      const int32_t enter = docked ? 55000 : 45000;
      const int32_t release = docked ? 53000 : 42000;
      const uint8_t held = docked ? 6 : 9;
      for (const unsigned mode : transitions) checkMode(mode, 14);
      sensors.setSkin(enter);
      for (const unsigned mode : transitions) checkMode(mode, held);
      sensors.setSkin(release);
      for (const unsigned mode : transitions) checkMode(mode, held);

      sensors.adc.atUs[channelIndex("batt")] = gEnv.now / 1000 - 10'000'000;
      sensors.refreshSkin();
      CHECK(sensors.skin.virtual_valid);
      sensors.tick(1);
      sensors.refreshSkin();
      CHECK(!sensors.skin.virtual_valid);
      for (const unsigned mode : transitions) checkMode(mode, held);

      input.thermal = Thermal::passive;
      setCeiling(pianogpu::kCeilingThermal, 160000);
      for (const unsigned mode : transitions) checkMode(mode, held, 1);
      checkMode(low, held, 1);
      input.thermal = Thermal::normal;
      setCeiling(pianogpu::kCeilingThermal, 0);
      checkMode(low, held);
      checkMode(high, held);
      CHECK(guard.high() && guard.thermal().cause == A830R3bThermal::CauseSkinUnknown);
      sensors.setSkin(release - 1);
      checkMode(high, docked ? 7 : 13);
    }
  }
}

void testSimultaneousTripAndModeChange()
{
  using namespace pianopolicy;
  enum class Fault { none, staleSkin, disabledXo, staleBoard, partialTsens, implausibleTsens };
  struct Band {
    int32_t skinMilli;
    int16_t die;
    uint8_t docked, mobile;
    bool passive;
  };
  constexpr Band bands[] = {{22000, 706, 14, 14, false}, {40000, 950, 13, 13, false},
                            {55000, 999, 6, 9, false}, {55000, 1000, 1, 1, true}};
  constexpr uint32_t profiles[] = {kThermalBalanced, kThermalSaver, kThermalPerformance};
  constexpr unsigned low = 1, high = 2;
  for (const Power source : {Power::external, Power::battery}) {
    for (const bool docked : {false, true}) {
      for (const auto &band : bands) {
        for (const auto fault : {Fault::none, Fault::staleSkin, Fault::disabledXo,
                                 Fault::staleBoard, Fault::partialTsens, Fault::implausibleTsens}) {
          for (unsigned from = 0; from < std::size(profiles); ++from) {
            for (unsigned to = 0; to < std::size(profiles); ++to) {
              boot(1100, docked);
              Sensors sensors;
              sensors.warmup(band.skinMilli);
              Engine engine(energyConfig());
              Inputs input;
              input.power = source;
              input.thermalProfiles = kThermalPerformance;
              const auto apply = [&](unsigned mode, bool changed) {
                input.lpm = mode == low;
                input.hpm = mode == high;
                applyEnergyMode(engine, input, profiles[mode], input.lpm ? 342000 : 0, changed);
              };
              apply(from, true);
              sensors.tick();
              const auto before = gEnv.now;
              sensors.die = band.die;
              if (fault == Fault::staleSkin)
                sensors.adc.atUs[channelIndex("wifi")] = before / 1000 - 10'000'000;
              if (fault == Fault::disabledXo) sensors.adc.disabledMask = 1u << channelIndex("xo");
              if (fault == Fault::staleBoard)
                sensors.adc.atUs[channelIndex("msm")] = before / 1000 - 10'000'000;
              if (fault == Fault::partialTsens) sensors.gpuValid = 0x7f;
              if (fault == Fault::implausibleTsens) sensors.die = -401;
              if (band.passive) {
                input.thermal = Thermal::passive;
                setCeiling(pianogpu::kCeilingThermal, 160000);
              }
              gEnv.now += 100 * ms;
              sensors.heartbeat();
              // Simulate a vote caller that captured its timestamp just before the new heartbeat.
              guard.checkLease(before);
              apply(to, to != from);
              Sensors::service(100);

              const bool hard = band.passive || fault == Fault::partialTsens ||
                                fault == Fault::implausibleTsens || fault == Fault::staleBoard;
              uint8_t guardCap = docked ? band.docked : band.mobile;
              if (fault == Fault::staleSkin || fault == Fault::disabledXo)
                guardCap = std::min<uint8_t>(guardCap, A830R3bThermal::Skin45Level);
              const uint8_t expected = hard ? 1 : to == low ? 3 : guardCap;
              CHECK(dcvs.ceiling() == expected && dcvs.level() <= expected && power.votedLevel() <= expected);
              CHECK(guard.high() == !hard && power.qualificationLatched() == hard);
              if (hard) CHECK(lowVotes == 0 && !recovery.pending() && !power.qualificationBlocked());
            }
          }
        }
      }
    }
  }
}

void testAtomicCapHandoff()
{
  A830PowerState state;
  resetAll();
  CHECK(state.init(A830PowerConfig{}, gIo, gPowerEnv, gPowerOps) == kIOReturnSuccess);
  state.setQualificationLease(UINT64_MAX);
  state.setQualificationCeiling(1, 2);
  std::atomic<bool> reading = false, done = false;
  bool escaped = false;
  std::thread reader([&] {
    reading.store(true);
    do {
      uint8_t level = 14, bus = 11;
      state.limitQualification(level, bus);
      escaped |= level > 3 || bus > 3;
    } while (!done.load());
  });
  while (!reading.load()) std::this_thread::yield();
  for (unsigned i = 0; i < 250'000; ++i) {
    state.setQualificationExternal(3, 3);
    state.setQualificationCeiling(14, 11);
    state.setQualificationCeiling(1, 2);
    state.setQualificationExternal(0, 0);
  }
  done.store(true);
  reader.join();
  // At every instant the guard or the external slot clamps the vote.
  CHECK(!escaped && !state.qualificationLatched());
}

void testParkBeforeDcvsStart()
{
  adreno830_dcvs_park();
  boot();
  Sensors sensors;
  // Fresh cool samples and moving both external slots cannot undo a boot-long park.
  for (unsigned i = 0; i <= 60; ++i) {
    if (i % 50 == 0) sensors.refreshAdc(22000);
    setCeiling(pianogpu::kCeilingPolicy, i % 2 ? 342000 : 0);
    setCeiling(pianogpu::kCeilingThermal, i % 2 ? 0 : 160000);
    sensors.tick();
    CHECK(dcvs.ceiling() == 1 && dcvs.level() == 1 && power.votedLevel() == 1);
    power.setWakeTargets(14, 11, 14, 11);
    CHECK(power.qualificationEffectiveCap(A830ExitContext::Power, 14) == 1);
  }
}

void testSustain()
{
  using namespace pianopolicy;
  boot();
  Sensors sensors;
  sensors.warmup(41200);
  Engine engine(energyConfig());
  Inputs input;
  input.hpm = true;
  input.thermalProfiles = kThermalPerformance;
  applyEnergyMode(engine, input, kThermalPerformance, 0);
  expectThermalVote(13);

  // Interpolate the documented endpoints over 600 s of sustained demand. ADC conversions arrive every 5 s,
  // the guard reads the skin API every 100 ms, and DCVS services 10 ms windows in between.
  constexpr unsigned durationMs = 600'000;
  const uint64_t start = gEnv.now;
  for (unsigned elapsedMs = 0; elapsedMs <= durationMs; elapsedMs += 10) {
    gEnv.now = start + elapsedMs * ms;
    if (elapsedMs % 5000 == 0) sensors.refreshAdc(41200 + int32_t(elapsedMs * 4600ull / durationMs));
    if (elapsedMs % 100 == 0) {
      sensors.die = 706 + int16_t(elapsedMs * 135 / durationMs);
      sensors.heartbeat();
    }
    if (elapsedMs) Sensors::service(10);
    // The linear proxy first reaches 45 C at the 500 s ADC round.
    const uint8_t expected = elapsedMs < 500'000 ? 13 : 12;
    expectThermalVote(expected);
    CHECK(guard.high() && guard.thermal().healthy && guard.thermal().skinValid && !guard.reason());
    CHECK(guard.thermal().step == 14 && guard.thermal().downs == 0 && guard.thermal().band == (expected == 13 ? 1 : 2));
    if (elapsedMs == 0) CHECK(guard.thermal().skinMilli == 41200 && guard.thermal().raw == 706);
  }
  CHECK(gEnv.now - start == durationMs * ms && guard.thermal().skinMilli == 45800 && guard.thermal().raw == 841);
  CHECK(guard.thermal().cause == A830R3bThermal::CauseSkinBand);
  CHECK(!lowVotes && !unsafeExits && !dcvs.stats().voteFailures && !recovery.stats().recoveries);

  // Extend beyond the measured envelope. The skin crossing binds immediately and a return to 45.8 C retains it.
  sensors.setSkin(47000);
  expectThermalVote(11);
  sensors.setSkin(45800);
  expectThermalVote(11);
  sensors.setSkin(44999);
  expectThermalVote(12);

  sensors.die = 949;
  sensors.tick();
  CHECK(guard.thermal().step == 14 && !guard.thermal().downs);
  sensors.die = 950;
  sensors.tick();
  CHECK(guard.thermal().step == 13 && guard.thermal().downs == 1);
  expectThermalVote(12);
  for (uint8_t step = 13; step >= 3; --step) {
    for (unsigned tick = 1; tick <= 5; ++tick) {
      sensors.tick();
      const uint8_t expected = tick == 5 && step > 3 ? step - 1 : step;
      CHECK(guard.high() && guard.thermal().step == expected);
      const uint8_t cap = std::min<uint8_t>(12, expected);
      expectThermalVote(cap);
    }
  }
  CHECK(guard.thermal().downs == 11 && guard.thermal().cause == A830R3bThermal::CauseLadder);

  // Recovery needs filtered die at or below 90 C and two continuously cool seconds with valid skin.
  sensors.die = 901;
  for (unsigned i = 0; i < 30; ++i) {
    sensors.tick();
    expectThermalVote(3);
    CHECK(!guard.thermal().coolSince);
  }
  sensors.die = 899;
  sensors.refreshAdc(44999);
  sensors.adc.validMask &= ~(1u << channelIndex("wifi"));
  sensors.refreshSkin();
  for (unsigned i = 0; i < 30; ++i) {
    sensors.tick();
    expectThermalVote(3);
    CHECK(!guard.thermal().coolSince);
  }
  CHECK(guard.thermal().filter16 <= 900 * 16);
  sensors.setSkin(44999);
  CHECK(guard.thermal().coolSince == gEnv.now);
  expectThermalVote(3);
  const unsigned ups = guard.thermal().ups;
  for (unsigned i = 1; i <= 20; ++i) {
    sensors.tick();
    expectThermalVote(i == 20 ? 4 : 3);
  }
  CHECK(guard.high() && guard.thermal().ups == ups + 1 && !guard.reason());
}

// combined8 (the hardware safety envelope, docs/drivers/thermal.md section 16): the whole chain with PianoThermal's one skin switch:
// the ADC snapshot -> fillSkinTemps (version 2, skin_policy) -> the qualification thread's selectTable -> the guard -> DCVS -> the vote.
//   - the GPU's rungs are the CPU curve's (Envelope.h EnvelopeCap fed the same readings: the same rung at every step of a 0.1 C sweep);
//   - the vote never exceeds the envelope's rung (45 C: 734 MHz, 47 C: 607), a floor and a boost at the top stay under it;
//   - against today's docked table: higher from 37 to 41.9 C (1100 vs 1050), equal 42-42.9; counted (not required) above;
//   - policy 0 is today exactly (the same votes as the docked / Android table set directly), the switch works both ways at run time;
//   - a skin fault holds 734 MHz or a tighter hot rung.
constexpr uint8_t kEnvelopeLevel[] = {13, 12, 10, 9, 9, 7};   // per Envelope.h rung (kEnvelope0/1 index)
uint8_t envelopeLevel(int rung) { return rung < 0 ? 14 : kEnvelopeLevel[rung]; }

std::vector<uint8_t> sweepVotes(int policy, uint32_t boardTable, uint8_t directTable, const std::vector<int32_t> &sweep)
{
  boot(1100, directTable);
  Sensors sensors;
  sensors.policy = policy;
  sensors.boardTable = boardTable;
  sensors.warmup(22000);
  std::vector<uint8_t> votes;
  for (const int32_t m : sweep) {
    sensors.setSkin(m);
    votes.push_back(dcvs.level());
  }
  return votes;
}

void testEnvelope()
{
  static_assert(std::size(kEnvelopeLevel) == pianothermal::perf::kEnvelopeSteps);
  // the two kexts' shared numbers: PianoThermal's GpuPowerState / BatteryHeat are PianoA830's kPower* / kBattery*
  static_assert(uint32_t(pianothermal::perf::GpuPowerState::governor) == pianogpu::kPowerGovernor &&
                uint32_t(pianothermal::perf::GpuPowerState::floor) == pianogpu::kPowerFloor &&
                uint32_t(pianothermal::perf::GpuPowerState::lowCap) == pianogpu::kPowerLowCap);
  static_assert(uint32_t(pianothermal::perf::BatteryHeat::normal) == pianogpu::kBatteryNormal &&
                uint32_t(pianothermal::perf::BatteryHeat::warm) == pianogpu::kBatteryWarm &&
                uint32_t(pianothermal::perf::BatteryHeat::hot) == pianogpu::kBatteryHot &&
                uint32_t(pianothermal::perf::BatteryHeat::critical) == pianogpu::kBatteryCritical);
  static_assert(A830R3bThermal::EnvelopeBands == pianothermal::perf::kEnvelopeSteps);
  // the tables agree point by point: the same triggers and clear points as the CPU curve, the ceiling rung at 45 C
  for (unsigned i = 0; i < A830R3bThermal::EnvelopeBands; ++i) {
    CHECK(A830R3bThermal::Envelope[i].on == pianothermal::perf::kEnvelope0[i].trigMilli);
    CHECK(A830R3bThermal::Envelope[i].off == pianothermal::perf::kEnvelope0[i].clrMilli);
    CHECK(A830R3bThermal::Envelope[i].level == kEnvelopeLevel[i]);
  }
  CHECK(A830R3bThermal::Envelope[pianothermal::perf::kEnvelopeCeiling].on == pianothermal::perf::kEnvelopeCeilingMilli &&
        A830R3bThermal::Envelope[pianothermal::perf::kEnvelopeCeiling].level == A830R3bThermal::EnvelopeCeilingLevel &&
        expectedMhz[A830R3bThermal::EnvelopeCeilingLevel - 1] == 734 && expectedMhz[kEnvelopeLevel[5] - 1] == 607 &&
        A830R3bThermal::EnvelopeFaultLevel == A830R3bThermal::EnvelopeCeilingLevel);

  std::vector<int32_t> sweep;
  for (int32_t m = 30000; m <= 50000; m += 100) sweep.push_back(m);
  for (int32_t m = 50000; m >= 30000; m -= 100) sweep.push_back(m);
  for (int32_t m = 30000; m <= 46000; m += 700) sweep.push_back(m);   // a coarser second pass: other phases of the hysteresis

  // 1. policy 1 (the board says docked): the envelope, rung for rung with the CPU curve; never above its rung
  boot(1100, 1);
  Sensors sensors;
  sensors.policy = 1;
  sensors.boardTable = 1;
  sensors.warmup(22000);
  CHECK(guard.thermal().skinTable == 2 && guard.thermal().envelopePolicy);
  pianothermal::perf::EnvelopeCap cpu0, cpu1;
  A830R3bThermal docked, android;   // today's two tables on the same readings (skinTick only)
  docked.android = android.android = true;
  docked.skinTable = 1;
  unsigned higher = 0, equal = 0, lower = 0, ceilingRounds = 0, emergencyRounds = 0;
  bool rising = true;
  int32_t last = 0;
  for (const int32_t m : sweep) {
    rising = m >= last;
    last = m;
    sensors.setSkin(m);
    cpu0.update(0, true, m);
    cpu1.update(1, true, m);
    docked.skinTick(&sensors.skin);
    android.skinTick(&sensors.skin);
    const uint8_t want = envelopeLevel(cpu0.step());
    CHECK(cpu1.step() == cpu0.step() && guard.thermal().envBand == cpu0.step() + 1);
    expectThermalVote(want);
    CHECK(guard.thermal().skinCap == want && (want == 14 || guard.thermal().cause == A830R3bThermal::CauseSkinBand));
    // the hard ceilings of the envelope, whatever the hysteresis
    if (m >= 45000) { CHECK(dcvs.level() <= 9 && cpu0.atCeiling()); ++ceilingRounds; }
    if (m >= 47000) { CHECK(dcvs.level() <= 7); ++emergencyRounds; }
    if (cpu0.atCeiling()) CHECK(dcvs.level() <= 9);
    if (rising && m < 42000) CHECK(dcvs.level() == 14);
    // against today, rising from 37 C
    if (rising && m >= 37000 && m < 45000) {
      const uint8_t today = docked.skinCap;
      CHECK(android.skinCap == today);   // both today's tables cap 1050 between 37 and 45 C
      if (m < 42000) CHECK(want > today);
      else if (m < 43000) CHECK(want == today);
      if (want > today) ++higher; else if (want == today) ++equal; else ++lower;
    }
  }
  CHECK(higher >= 50 && equal >= 10 && ceilingRounds > 0 && emergencyRounds > 0);
  std::printf("envelope vs today's docked table, rising 37.0-44.9 C (a 0.1 C and a 0.7 C pass): higher at %u points (37-41.9 C: 1100 vs 1050 MHz), "
              "equal at %u (42-42.9 C), lower at %u (43-44.9 C: 967 / 832 / 734 vs 1050, the specified approach)\n",
              higher, equal, lower);

  // 2. the ceiling holds against a floor and a boost at the top
  sensors.setSkin(30000);
  expectThermalVote(14);
  dcvs.setAcFloor(1100000);
  sensors.setSkin(45000);
  expectThermalVote(9);
  dcvs.requestBoost(1100000, 1000);
  sensors.tick();
  expectThermalVote(9);
  sensors.setSkin(47000);
  expectThermalVote(7);
  sensors.setSkin(45000);
  expectThermalVote(7);   // the emergency rung leaves under 45 C
  sensors.setSkin(44999);
  expectThermalVote(9);
  sensors.setSkin(44000);
  expectThermalVote(9);   // the ceiling leaves under 44 C
  sensors.setSkin(43999);
  expectThermalVote(9);
  dcvs.setAcFloor(0);
  for (unsigned i = 0; i < 12; ++i) sensors.tick();   // the boost's hold ends

  // 3. a skin fault on the envelope: 734 (the ceiling rung); a fresh reading releases
  sensors.setSkin(30000);
  expectThermalVote(14);
  sensors.adc.atUs[channelIndex("batt")] = gEnv.now / 1000 - 10'000'000;
  sensors.tick(1);
  sensors.tick();
  CHECK(guard.thermal().skinTable == 2);
  expectThermalVote(9);
  CHECK(guard.thermal().cause == A830R3bThermal::CauseSkinUnknown);
  sensors.setSkin(30000);
  expectThermalVote(14);

  // 4. the switch at run time (PianoThermal's machdep.piano_cpufreq_skin_policy): 46 C reads 734 / 967 (docked) / 734 (android)
  sensors.setSkin(46000);
  expectThermalVote(9);
  sensors.policy = 0;
  sensors.tick();
  CHECK(guard.thermal().skinTable == 1);
  expectThermalVote(12);
  sensors.boardTable = 0;
  sensors.tick();
  CHECK(guard.thermal().skinTable == 0);
  expectThermalVote(9);
  sensors.policy = 1;
  sensors.tick();
  CHECK(guard.thermal().skinTable == 2);
  expectThermalVote(9);
  // a failed PianoThermal call (a zeroed reading) keeps the policy it read last: the envelope's fault cap, not the board's
  guard.thermal().selectTable(nullptr, 1);
  CHECK(guard.thermal().skinTable == 2);
  sensors.setSkin(30000);
  expectThermalVote(14);

  // 5. policy 0 is today: the same votes as the docked table (and Android's normal scene) set directly, over the whole sweep
  CHECK(sweepVotes(0, 1, 0, sweep) == sweepVotes(-1, 1, 1, sweep));
  CHECK(sweepVotes(0, 0, 1, sweep) == sweepVotes(-1, 0, 0, sweep));
  CHECK(sweepVotes(1, 0, 0, sweep) == sweepVotes(-1, 0, 2, sweep));   // policy 1 = table 2, whatever the board's table
  CHECK(sweepVotes(0, 1, 0, sweep) != sweepVotes(1, 1, 0, sweep));    // a negative control: the switch changes the votes

  // The power state under pack heat retains only the independent Low Power cap.
  using pianothermal::perf::BatteryHeat;
  using pianothermal::perf::PowerState;
  boot(1100, 1);
  sensors = {};
  sensors.policy = 1;
  sensors.warmup(22000);
  sensors.setSkin(30000);
  expectThermalVote(14);
  for (const PowerState ps : {PowerState::acStrong, PowerState::acWeak, PowerState::batteryHigh, PowerState::batteryAuto,
                              PowerState::lowPower})
    for (const BatteryHeat heat : {BatteryHeat::normal, BatteryHeat::warm, BatteryHeat::hot, BatteryHeat::critical})
      for (const uint32_t lpm : {342u, 0u, 1100u, 222u}) {
        const uint32_t reported = uint32_t(pianothermal::perf::gpuPowerStateGuarded(ps, heat));
        const uint32_t state = pianogpu::powerStateEffective(reported, false, uint32_t(heat));
        const uint32_t floor = pianogpu::powerFloorMhz(state, pianogpu::kAcFloorDefaultMhz);
        const uint32_t cap = pianogpu::powerCapMhz(state, lpm);
        dcvs.setAcFloor(floor * 1000u);
        setCeiling(pianogpu::kCeilingLowPower, cap * 1000u);
        sensors.tick();
        if (heat >= BatteryHeat::warm) {
          CHECK(!floor && state != pianogpu::kPowerFloor);
          CHECK(state == (ps == PowerState::lowPower ? pianogpu::kPowerLowCap : pianogpu::kPowerGovernor));
        } else {
          CHECK(state == uint32_t(pianothermal::perf::gpuPowerState(ps)));
          if (ps == PowerState::acStrong || ps == PowerState::batteryHigh) CHECK(floor == 607);
        }
        if (state != pianogpu::kPowerLowCap) CHECK(dcvs.level() == 14);   // a busy GPU, a cool skin: the whole table
      }
  dcvs.setAcFloor(0);
  setCeiling(pianogpu::kCeilingLowPower, 0);
  sensors.tick();
  expectThermalVote(14);
}

void testHotProfileSwitch()
{
  boot();
  Sensors s;
  s.policy = 1;
  s.warmup(22000);
  s.setSkin(47000);
  expectThermalVote(7);
  // The cover can change during a missing thermal-service round. Retain the policy and the hot handheld cap.
  const piano_skin_temps unread{};
  guard.thermal().selectTable(&unread, 1, 0, true);
  guard.thermal().skinTick(&unread);
  CHECK(guard.thermal().skinTable == 3 && guard.thermal().skinCap == 7);
  s.attached = true;
  s.tick();
  CHECK(guard.thermal().skinTable == 3);
  expectThermalVote(7);
  s.setSkin(45000);
  expectThermalVote(7);
  s.setSkin(44999);
  expectThermalVote(9);
  s.setSkin(41000);
  expectThermalVote(13);
  s.setSkin(40999);
  expectThermalVote(14);
  s.setSkin(56000);
  expectThermalVote(3);
  s.overrideMode = 1; // force handheld even with the cover attached
  s.tick();
  CHECK(guard.thermal().skinTable == 2);
  expectThermalVote(3);
  s.adc.validMask &= ~(1u << channelIndex("wifi"));
  s.tick();
  expectThermalVote(3);
  s.overrideMode = 2;
  s.attached = false;
  s.tick();
  CHECK(guard.thermal().skinTable == 3);
  expectThermalVote(3);
  s.overrideMode = 0;
  s.setSkin(54000);
  expectThermalVote(3);
  s.setSkin(53999);
  expectThermalVote(7);
  s.setSkin(22000);
  s.overrideMode = 2;
  s.adc.validMask &= ~(1u << channelIndex("wifi"));
  s.tick();
  CHECK(guard.thermal().skinTable == 3 && !guard.thermal().skinValid);
  expectThermalVote(9);
  s.policy = 0;
  s.boardTable = 0;
  s.setSkin(22000);
  CHECK(guard.thermal().skinTable == 0);
  expectThermalVote(14);
}

void testPackLadder()
{
  using namespace pianogpu;
  boot();
  Sensors s;
  s.policy = 1;
  s.attached = true;
  s.warmup(22000);
  PackLadder pack;
  const auto observe = [&](bool valid, int32_t packMilli, unsigned expectedRung, unsigned expectedLevel,
                           int32_t skinMilli, unsigned expectedVote, bool enabled = true) {
    pack.update(valid, packMilli);
    const unsigned report = packReport(2, pack.activeRung(enabled));
    CHECK(packReportValid(report));
    const unsigned rung = report >> 2;
    CHECK(rung == expectedRung && packLevel(rung) == expectedLevel);
    bool changed;
    slots.setPack(rung ? Adreno830FulloppMhz[packLevel(rung)] * 1000u : 0, &changed);
    if (changed) adreno830_dcvs_set_ceiling(slots.effective);
    s.setSkin(skinMilli);
    expectVote(expectedVote, expectedMhz[expectedVote - 1] * 1000u);
  };
  CHECK(!packReportValid(packReport(0, 6)) && !packReportValid(UINTPTR_MAX));
  const unsigned levels[] = {14, 13, 11, 9, 7, 3};
  observe(false, 0, 0, 14, 43999, 14);
  observe(true, 48000, 0, 14, 43999, 14);
  for (unsigned i = 1; i <= 5; ++i) {
    const int32_t enter = 48000 + int(i) * 2000;
    observe(true, enter - 1, i-1, levels[i-1], 43999, levels[i-1]);
    observe(true, enter, i, levels[i], 43999, levels[i]);
    observe(false, 0, i, levels[i], 43999, levels[i]);
  }
  observe(false, 0, 0, 14, 50000, 9, false);  // guard off immediately, skin still binds
  observe(false, 0, 5, 3, 50000, 3);          // guard on with missing pack holds the hot rung
  for (unsigned i = 5; i; --i) {
    const int32_t clear = 46000 + int(i) * 2000;
    observe(true, clear, i, levels[i], 43999, levels[i]);
    observe(true, clear - 1, i-1, levels[i-1], 43999, levels[i-1]);
  }
  // Three modeled minutes at full demand, 100 ms guard rounds, five 36-second plateaux.
  // Cross the old cliffs first, then alternate which sensor binds. Every vote must hit the eligible OPP.
  struct Point { int32_t pack, skin; unsigned rung, level, vote; };
  const Point load[] = {{48000,44500,0,14,14},{50000,46000,1,13,13},{52000,46000,2,11,11},
                        {52000,50000,2,11,9},{54000,53000,3,9,7}};
  for (const auto &v : load) {
    observe(true, v.pack, v.rung, v.level, v.skin, v.vote);
    for (unsigned tick = 1; tick < 360; ++tick) {
      if (tick % 50 == 0) s.refreshAdc(v.skin);
      s.tick();
      expectVote(v.vote, expectedMhz[v.vote - 1] * 1000u);
    }
  }
}

}  // namespace

int main()
{
  testLadder();
  testSkinBands();
  testSkinFaults();
  testInconsistentSkinSnapshot();
  testHotSkinWithInvalidXo();
  testAdvancingAdcRounds();
  testHardFaults();
  testFilteredDieStep();
  testEnergyModes();
  testEnergyModeSkinTransitions();
  testSimultaneousTripAndModeChange();
  testAtomicCapHandoff();
  testSustain();
  testEnvelope();
  testHotProfileSwitch();
  testPackLadder();
  testParkBeforeDcvsStart();   // last: the park holds for the rest of the process
  std::printf("PASS: GPU DVFS and thermal policy (%u checks)\n", gChecks);
}
