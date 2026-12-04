// SPDX-License-Identifier: BSD-2-Clause-Patent
// The GPU's external ceiling, one slot per caller (docs/policy.md §5.3, docs/drivers/gpu.md "Ceiling slots"):
// callPlatformFunction("piano-gpu-ceiling", false, (void *)(uintptr_t)kHz, (void *)(uintptr_t)client, ...) on the PianoA830 service.
// Client 0 (param2 null: every caller before the slots, PianoThermal's passive trip), 1 the power profile (PianoPolicy), 2 and 3 free
// for later callers; kHz 0 clears that caller's slot. The DCVS ceiling is the lowest non-zero slot (adreno830_dcvs_set_ceiling), so
// no caller can raise the GPU over another's limit, and clearing one leaves the others in force. The service publishes the number
// of slots as piano-gpu-ceiling-clients; a client id past it is refused (kIOReturnBadArgument) and changes nothing.
// Portable (no IOKit): tests/test_gpu_ceiling.cpp. The kext serialises set() with a lock (any caller thread).
#pragma once
#include <stdint.h>
#include "../../include/PianoGpuBattery.h"

namespace pianogpu {

constexpr unsigned kCeilingClients = 4;
enum : unsigned { kCeilingThermal = 0, kCeilingPolicy = 1, kCeilingLowPower = 3 };

inline const char *ceilingClientName(unsigned client)
{
  switch (client) {
  case kCeilingThermal: return "thermal";
  case kCeilingPolicy: return "power profile";
  case kCeilingLowPower: return "low power 60 Hz";
  case kCeilingPack: return "battery temperature";
  default: return "client";
  }
}

struct CeilingSlots {
  uint32_t khz[kCeilingClients] = {};
  uint32_t packKhz = 0;   // private pack guard, outside the four public client slots
  uint32_t effective = 0;   // the lowest non-zero slot, 0 for none (what the DCVS has)

  // Reject platform arguments that cannot name a slot or fit in a kHz field.
  bool set(uintptr_t client, uintptr_t value, bool *changed)
  {
    if (changed) *changed = false;
    if (client >= kCeilingClients || value > UINT32_MAX) return false;
    khz[client] = uint32_t(value);
    updateEffective(changed);
    return true;
  }
  void setPack(uint32_t value, bool *changed)
  {
    packKhz = value;
    updateEffective(changed);
  }
  void updateEffective(bool *changed)
  {
    uint32_t lowest = packKhz;
    for (uint32_t k : khz)
      if (k && (!lowest || k < lowest)) lowest = k;
    if (changed) *changed = lowest != effective;
    effective = lowest;
  }
  // The client whose slot holds the effective ceiling (the lowest id on a tie), kCeilingClients for none.
  unsigned holder() const
  {
    for (unsigned c = 0; c < kCeilingClients; ++c)
      if (effective && khz[c] == effective) return c;
    return packKhz ? kCeilingPack : kCeilingClients;
  }
};

// The GPU's power policy (owner 2026-11-29 12:00; PianoThermal reports the state through "piano-gpu-power-state"):
//   kPowerFloor     external power with performance released (PianoThermal's battery-balance verdict, Perf.h acReleased: the
//                   battery not draining, a source of 5 W or more; the CPU floor's own ac-strong) in any Energy Mode but Low
//                   Power, or battery with High Power: a floor
//                   (piano-gpu-ac-floor, machdep.piano_gpu_ac_floor, default 607 MHz) during a submission stream until idle;
//   kPowerLowCap    Energy Mode Low Power on any source: a ceiling (piano-gpu-lpm-cap, machdep.piano_gpu_lpm_cap, default 342 MHz)
//                   in ceiling slot kCeilingLowPower;
//   kPowerGovernor  everything else (Automatic on battery, or on a weak source): the governor alone, as before.
// The thermal ceiling, the skin table and the other slots win in every state: the floor is applied under the ceilings.
// The levels come from one model of the compositor's fence wait: a light desktop's frame took 7.4 ms from WindowServer's heartbeat
// to the flush at 222 MHz (installed line, fence wait 7-9 ms); with about 1 ms that does not scale with frequency and 0.5 ms of the
// display worker's 1 ms fence poll: wait = 1.5 + 6.4 x 222 / MHz ms (powerFenceUs).
//   120 Hz: the floor is the lowest table level at 4 ms or less: 525 MHz 4.2 ms, 607 MHz 3.8 ms -> 607.
//   60 Hz:  one swap is outstanding and the latch comes up to one panel period (8.33 ms) after the flush, so two heartbeats
//           (16.67 ms) hold in every phase only with a wait of 8.33 ms or less: 160 MHz 10.4 ms (no), 222 MHz 7.9 ms (0.4 ms of
//           margin, measured as a rigid 60 /s only with the lightest desktop), 342 MHz 5.7 ms -> 342, the lowest level with margin.
constexpr uint32_t kAcFloorDefaultMhz = 607, kAcFloorMinMhz = 222, kAcFloorMaxMhz = 1100;
constexpr uint32_t kLowCapDefaultMhz = 342, kLowCapMinMhz = 160, kLowCapMaxMhz = 1100;
enum : uint32_t { kPowerGovernor = 0, kPowerFloor = 1, kPowerLowCap = 2 };
constexpr bool powerStateValid(uintptr_t state) { return state <= kPowerLowCap; }
constexpr bool acFloorValid(uintptr_t mhz) { return mhz == 0 || (mhz >= kAcFloorMinMhz && mhz <= kAcFloorMaxMhz); }
constexpr bool lowCapValid(uintptr_t mhz) { return mhz == 0 || (mhz >= kLowCapMinMhz && mhz <= kLowCapMaxMhz); }
constexpr uint32_t powerFloorMhz(uint32_t state, uint32_t floorMhz)
{
  return state == kPowerFloor && acFloorValid(floorMhz) ? floorMhz : 0;
}
constexpr uint32_t powerCapMhz(uint32_t state, uint32_t capMhz)
{
  return state == kPowerLowCap && lowCapValid(capMhz) ? capMhz : 0;
}
// battery-strict (owner 2026-11-29 12:4x; machdep.piano_gpu_battery_strict_pct, default 30, 0 off): on battery under that state
// of charge the Low Power ceiling whatever the Energy Mode, and no floor; entered under the threshold, left at threshold + 3 or
// on external power. At or above it the battery follows the Energy Mode. A charge that cannot be read does not enter or keep it.
constexpr uint32_t kBatteryStrictDefaultPct = 30, kBatteryStrictLeavePct = 3;
constexpr bool batteryStrictValid(uintptr_t pct) { return pct <= 100; }
struct BatteryStrict {
  bool on = false;
  // soc < 0: no reading. Returns the latched state.
  bool update(bool onBattery, int soc, uint32_t pct)
  {
    if (!onBattery || !pct || !batteryStrictValid(pct) || soc < 0 || soc > 100) on = false;
    else if (uint32_t(soc) < pct) on = true;
    else if (uint32_t(soc) >= pct + kBatteryStrictLeavePct) on = false;
    return on;
  }
};
// Temperature removes the floor. Only the actual Low Power state or low SOC selects the Low Power cap.
enum : uint32_t { kBatteryNormal = 0, kBatteryWarm = 1, kBatteryHot = 2, kBatteryCritical = 3 };
constexpr uint32_t powerStateEffective(uint32_t reported, bool batteryStrict, uint32_t batteryHeat = kBatteryNormal)
{
  if (batteryStrict) return kPowerLowCap;
  return reported == kPowerFloor && batteryHeat >= kBatteryWarm ? uint32_t(kPowerGovernor) : reported;
}
constexpr uint32_t powerFenceUs(uint32_t mhz) { return mhz ? 1500 + 6400u * 222u / mhz : 0; }
constexpr uint32_t kFence120Us = 4000, kFence60Us = 8333, kFence60MarginUs = 1000;

// DCVS converts a boost's MHz to kHz in a uint32_t.
inline bool boostArgumentsFit(uintptr_t mhzOrLevel, uintptr_t holdMs, uintptr_t capMhz)
{
  return mhzOrLevel <= UINT32_MAX / 1000u && holdMs <= UINT32_MAX && capMhz <= UINT32_MAX / 1000u;
}

}  // namespace pianogpu
