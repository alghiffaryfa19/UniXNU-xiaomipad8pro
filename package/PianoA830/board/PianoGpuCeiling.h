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

namespace pianogpu {

constexpr unsigned kCeilingClients = 4;
enum : unsigned { kCeilingThermal = 0, kCeilingPolicy = 1 };

inline const char *ceilingClientName(unsigned client)
{
  switch (client) {
  case kCeilingThermal: return "thermal";
  case kCeilingPolicy: return "power profile";
  default: return "client";
  }
}

struct CeilingSlots {
  uint32_t khz[kCeilingClients] = {};
  uint32_t effective = 0;   // the lowest non-zero slot, 0 for none (what the DCVS has)

  // Reject platform arguments that cannot name a slot or fit in a kHz field.
  bool set(uintptr_t client, uintptr_t value, bool *changed)
  {
    if (changed) *changed = false;
    if (client >= kCeilingClients || value > UINT32_MAX) return false;
    khz[client] = uint32_t(value);
    uint32_t lowest = 0;
    for (uint32_t k : khz)
      if (k && (!lowest || k < lowest)) lowest = k;
    if (changed) *changed = lowest != effective;
    effective = lowest;
    return true;
  }
  // The client whose slot holds the effective ceiling (the lowest id on a tie), kCeilingClients for none.
  unsigned holder() const
  {
    for (unsigned c = 0; c < kCeilingClients; ++c)
      if (effective && khz[c] == effective) return c;
    return kCeilingClients;
  }
};

// The external power + High Power floor (piano-gpu-ac-floor, machdep.piano_gpu_ac_floor): 607 MHz by default. Why 607: on the
// installed line a light desktop's compositor frame took 7.4 ms to retire at the 222 MHz demand floor (fence wait 7-9 ms), so
// WindowServer composed every second 120 Hz heartbeat. With about 1 ms of that not scaling with frequency and 0.5 ms of the
// display worker's 1 ms fence poll, the wait is 1.5 + 6.4 x 222 / MHz: 4.2 ms at 525, 3.8 ms at 607. 607 is the lowest level of the
// table that gives 4 ms or less, and the first tier qualified under the thermal guard. In force only while PianoThermal reports
// external power and High Power; the governor applies it only while the GPU works and under every ceiling.
constexpr uint32_t kAcFloorDefaultMhz = 607, kAcFloorMinMhz = 222, kAcFloorMaxMhz = 1100;
constexpr bool acFloorValid(uintptr_t mhz) { return mhz == 0 || (mhz >= kAcFloorMinMhz && mhz <= kAcFloorMaxMhz); }
constexpr uint32_t acFloorInForce(uint32_t mhz, bool externalHighPower)
{
  return externalHighPower && acFloorValid(mhz) ? mhz : 0;
}
// The compositor's fence wait the comment above models, in microseconds (host test: the default is the lowest level at 4 ms or less).
constexpr uint32_t acFloorFenceUs(uint32_t mhz) { return mhz ? 1500 + 6400u * 222u / mhz : 0; }

// DCVS converts a boost's MHz to kHz in a uint32_t.
inline bool boostArgumentsFit(uintptr_t mhzOrLevel, uintptr_t holdMs, uintptr_t capMhz)
{
  return mhzOrLevel <= UINT32_MAX / 1000u && holdMs <= UINT32_MAX && capMhz <= UINT32_MAX / 1000u;
}

}  // namespace pianogpu
