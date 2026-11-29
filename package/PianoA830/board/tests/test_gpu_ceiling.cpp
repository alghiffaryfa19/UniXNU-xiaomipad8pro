// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoGpuCeiling.h (docs/policy.md §5.3): one slot per caller, the lowest non-zero slot wins, clearing one leaves the
// others in force, an unknown client changes nothing, a repeat changes nothing, the holder on a tie is the lowest id.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. test_gpu_ceiling.cpp -o /tmp/test_gpu_ceiling && /tmp/test_gpu_ceiling
#include <cstring>
#include <initializer_list>
#include "PianoGpuCeiling.h"
#include <cstdio>
#include <cstdlib>

using namespace pianogpu;

static unsigned checks;
#define CHECK(x) do {++checks;if(!(x)){std::fprintf(stderr,"line %d: %s\n",__LINE__,#x);std::exit(1);}}while(0)

int main()
{
  CeilingSlots s;
  bool changed = true;
  CHECK(s.effective == 0 && s.holder() == kCeilingClients);
  // PianoThermal's passive trip (client 0, the old callers' null param2): 160 MHz.
  CHECK(s.set(kCeilingThermal, 160000, &changed) && changed && s.effective == 160000 && s.holder() == kCeilingThermal);
  // Power Saver (client 1) asks 342 MHz: the thermal 160 MHz stays in force.
  CHECK(s.set(kCeilingPolicy, 342000, &changed) && !changed && s.effective == 160000);
  // The trip clears: Power Saver's 342 MHz now.
  CHECK(s.set(kCeilingThermal, 0, &changed) && changed && s.effective == 342000 && s.holder() == kCeilingPolicy);
  // A repeat changes nothing.
  CHECK(s.set(kCeilingPolicy, 342000, &changed) && !changed && s.effective == 342000);
  // A lower thermal ceiling under Power Saver wins; Power Saver ending leaves it.
  CHECK(s.set(kCeilingThermal, 222000, &changed) && changed && s.effective == 222000);
  CHECK(s.set(kCeilingPolicy, 0, &changed) && !changed && s.effective == 222000 && s.holder() == kCeilingThermal);
  // An unknown client: refused, nothing changes.
  CHECK(!s.set(kCeilingClients, 100000, &changed) && !changed && s.effective == 222000);
  CHECK(!s.set(99, 0, nullptr) && s.effective == 222000);
  if (sizeof(uintptr_t) > sizeof(uint32_t)) {
    uintptr_t above32 = uint64_t(UINT32_MAX) + 1;
    CHECK(!s.set(above32 + kCeilingThermal, 100000, &changed) && !changed && s.effective == 222000);
    CHECK(!s.set(kCeilingThermal, above32, &changed) && !changed && s.effective == 222000);
    CHECK(!boostArgumentsFit(342, above32, 0));
  }
  CHECK(boostArgumentsFit(342, 80, 967));
  // The external power + High Power floor: only in that state, only a valid frequency; the default is the lowest table level
  // whose modelled compositor fence wait is 4 ms or less (525 MHz is not).
  CHECK(kAcFloorDefaultMhz == 607 && acFloorValid(0) && acFloorValid(222) && acFloorValid(607) && acFloorValid(1100));
  CHECK(!acFloorValid(1) && !acFloorValid(160) && !acFloorValid(221) && !acFloorValid(1101));
  CHECK(kLowCapDefaultMhz == 342 && lowCapValid(0) && lowCapValid(160) && lowCapValid(342) && lowCapValid(1100));
  CHECK(!lowCapValid(1) && !lowCapValid(159) && !lowCapValid(1101));
  CHECK(powerStateValid(kPowerGovernor) && powerStateValid(kPowerFloor) && powerStateValid(kPowerLowCap) && !powerStateValid(3));
  // Each state: the governor alone (neither), the floor only, the Low Power ceiling only; a switched-off or invalid value: none.
  CHECK(powerFloorMhz(kPowerGovernor, 607) == 0 && powerCapMhz(kPowerGovernor, 342) == 0);
  CHECK(powerFloorMhz(kPowerFloor, 607) == 607 && powerCapMhz(kPowerFloor, 342) == 0);
  CHECK(powerFloorMhz(kPowerLowCap, 607) == 0 && powerCapMhz(kPowerLowCap, 342) == 342);
  CHECK(powerFloorMhz(kPowerFloor, 0) == 0 && powerFloorMhz(kPowerFloor, 160) == 0 && powerCapMhz(kPowerLowCap, 0) == 0 &&
        powerCapMhz(kPowerLowCap, 100) == 0 && powerFloorMhz(7, 607) == 0 && powerCapMhz(7, 342) == 0);
  // battery-strict: on battery under 30 % the Low Power ceiling whatever the reported state; entered under 30, left at 33 or on
  // external power; at or above it the reported state (the Energy Mode) stands; an unread charge or a threshold of 0: never.
  {
    BatteryStrict b;
    CHECK(kBatteryStrictDefaultPct == 30 && batteryStrictValid(0) && batteryStrictValid(100) && !batteryStrictValid(101));
    CHECK(!b.update(true, 100, 30) && !b.update(true, 30, 30));              // 30 % is not under 30 %
    CHECK(b.update(true, 29, 30) && b.update(true, 30, 30) && b.update(true, 32, 30));   // entered; held through 30..32
    CHECK(!b.update(true, 33, 30) && !b.update(true, 31, 30));               // left at 33; 31 does not re-enter
    CHECK(b.update(true, 5, 30) && !b.update(false, 5, 30));                 // external power: off at once, whatever the charge
    CHECK(!b.update(false, 5, 30) && b.update(true, 5, 30));                 // unplugged again under the threshold: on
    CHECK(!b.update(true, -1, 30) && b.update(true, 10, 30) && !b.update(true, 10, 0));  // no reading, and switched off
    CHECK(b.update(true, 10, 30) && !b.update(true, 10, 101) && !b.update(true, 101, 30));
    CHECK(b.update(true, 49, 50) && b.update(true, 52, 50) && !b.update(true, 53, 50));  // another threshold
    for (uint32_t reported : {uint32_t(kPowerGovernor), uint32_t(kPowerFloor), uint32_t(kPowerLowCap)}) {
      CHECK(powerStateEffective(reported, false) == reported);               // at or above the threshold: the Energy Mode
      const uint32_t strict = powerStateEffective(reported, true);
      CHECK(strict == kPowerLowCap && powerFloorMhz(strict, 607) == 0 && powerCapMhz(strict, 342) == 342);   // cap, no floor
    }
  }
  // combined8: the battery guard (PianoThermal's machdep.piano_cpufreq_battery_guard; param4 of piano-gpu-power-state): normal and warm
  // change nothing here (PianoThermal already reported warm's demoted state), hot and critical force the Low Power ceiling in every
  // state and hold it at 342 MHz or lower, also with machdep.piano_gpu_lpm_cap 0 (off) or above 342; no floor with it.
  {
    CHECK(batteryHeatValid(kBatteryNormal) && batteryHeatValid(kBatteryCritical) && !batteryHeatValid(4) && !batteryHeatValid(~0ul));
    for (uint32_t reported : {uint32_t(kPowerGovernor), uint32_t(kPowerFloor), uint32_t(kPowerLowCap)})
      for (bool strict : {false, true})
        for (uint32_t heat : {uint32_t(kBatteryNormal), uint32_t(kBatteryWarm), uint32_t(kBatteryHot), uint32_t(kBatteryCritical)})
          for (uint32_t lpm : {0u, 160u, 222u, 341u, 342u, 343u, 607u, 1100u}) {
            const uint32_t state = powerStateEffective(reported, strict, heat);
            const uint32_t cap = batteryGuardCapMhz(state, powerCapMhz(state, lpm), heat);
            const uint32_t floor = powerFloorMhz(state, 607);
            if (heat >= kBatteryHot) {
              CHECK(state == kPowerLowCap && floor == 0 && cap && cap <= kLowCapDefaultMhz);
              CHECK(cap == (lpm && lpm < kLowCapDefaultMhz && lowCapValid(lpm) ? lpm : kLowCapDefaultMhz));
            } else {
              CHECK(state == powerStateEffective(reported, strict));                 // the state as before
              CHECK(cap == powerCapMhz(state, lpm));                                 // the ceiling as before (0 off stays off)
            }
            CHECK(powerStateEffective(reported, strict, kBatteryNormal) == powerStateEffective(reported, strict));
          }
    // the default argument is the guard's "normal": every caller before it is unchanged
    CHECK(powerStateEffective(kPowerFloor, false) == kPowerFloor && batteryGuardCapMhz(kPowerFloor, 0, kBatteryHot) == 0);
  }
  // The fence model picks the defaults: 120 Hz floor = the lowest daily level at 4 ms or less; 60 Hz ceiling = the lowest level
  // that keeps two heartbeats in every latch phase with 1 ms of margin.
  {
    const uint32_t table[] = {160, 222, 342, 389, 443, 525, 607, 660, 734};
    uint32_t floor = 0, cap = 0;
    for (uint32_t mhz : table) {
      if (!floor && powerFenceUs(mhz) <= kFence120Us) floor = mhz;
      if (!cap && powerFenceUs(mhz) + kFence60MarginUs <= kFence60Us) cap = mhz;
    }
    CHECK(floor == kAcFloorDefaultMhz && cap == kLowCapDefaultMhz);
    CHECK(powerFenceUs(222) == 7900 && powerFenceUs(160) > kFence60Us && powerFenceUs(222) <= kFence60Us && powerFenceUs(0) == 0);
  }
  // The Low Power ceiling is a slot like the others: the lowest wins, the thermal one below it still binds, clearing it leaves them.
  {
    CeilingSlots p;
    bool c = false;
    CHECK(p.set(kCeilingLowPower, 342000, &c) && c && p.effective == 342000 && p.holder() == kCeilingLowPower);
    CHECK(p.set(kCeilingThermal, 222000, &c) && c && p.effective == 222000 && p.holder() == kCeilingThermal);
    CHECK(p.set(kCeilingLowPower, 0, &c) && !c && p.effective == 222000);
    CHECK(p.set(kCeilingThermal, 0, &c) && c && p.effective == 0);
    CHECK(!strcmp(ceilingClientName(kCeilingLowPower), "low power 60 Hz"));
  }
  CHECK(boostArgumentsFit(UINT32_MAX / 1000u, UINT32_MAX, 0));
  CHECK(!boostArgumentsFit(UINT32_MAX / 1000u + 1u, 80, 0));
  CHECK(!boostArgumentsFit(342, 80, UINT32_MAX / 1000u + 1u));
  // A free slot (2) with the same value: the holder is the lowest id.
  CHECK(s.set(2, 222000, &changed) && !changed && s.holder() == kCeilingThermal);
  CHECK(s.set(kCeilingThermal, 0, &changed) && !changed && s.holder() == 2);
  // Everything cleared: no ceiling.
  CHECK(s.set(2, 0, &changed) && changed && s.effective == 0 && s.holder() == kCeilingClients);
  CHECK(kCeilingClients == 4 && ceilingClientName(kCeilingThermal) && ceilingClientName(kCeilingPolicy) && ceilingClientName(3));
  std::printf("PASS: GPU ceiling slots: %u slots, the lowest non-zero wins, clear and repeat, unknown clients refused, the holder "
              "(%u checks)\n", kCeilingClients, checks);
  return 0;
}
