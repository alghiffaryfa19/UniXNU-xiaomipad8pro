// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoWifi: the cold-boot calibration (piano-wifi-cal=1) and the soft radio off (piano-wifi-softoff=1|2), the parts the host tests
// hold without the chip (tests/qmi_host.cpp). New code for this repository; the sequence is the one the Linux driver of this
// tablet runs (ath12k on piano: at the first ready indication the mode 7, the wait for the service's calibration-done indication
// 0x003e, the mode OFF, the firmware powered down and up again, then the host capability with cal_done 1 and the normal mission
// mode), read for its order and its message identifiers only.
//
// The calibration's result lives in the host's memory: the region of type 4 (the calibration database) the firmware asks for at
// every start. The ladder's restart frees the whole DMA window and allocates it again from its start (zeroed), so that region is
// carved once from the window's top instead, where no restart's allocations reach, and given back at the same address on every
// later pass: zeroed while no calibration is in it, untouched once one is.
//
// Defaults: piano-wifi-cal absent or 0 is today's exchange exactly (cal_done 0, mode 0, the region from the window's start like
// every other); piano-wifi-softoff absent or 0 is today's radio off exactly (WLAN_EN low, PERST# asserted).
#pragma once
#include <stdint.h>
#include "WifiMhi.h"

namespace pianowifi {

constexpr uint32_t kCalTimeoutMsDefault = 30000;   // piano-wifi-caltimeout: from the answer to mode 7 to the done indication

// ------------------------------------------------------------------------------------------- the calibration database's region
struct WifiCalDb {
  uint8_t *va = nullptr;
  uint64_t bus = 0;
  uint32_t bytes = 0;                // what was carved (the largest size asked for so far)
  unsigned carves = 0, reuses = 0, zeroed = 0, kept = 0, refused = 0;
  bool lastKept = false;             // the last answer kept the contents (a calibrated pass)
};

// The top of the window, `bytes` long, aligned as arenaAlloc aligns, taken out of the arena for good (its `bytes` shrinks), zeroed.
// Null when it would reach what is already allocated.
inline uint8_t *arenaCarveTail(Arena &a, uint32_t n, uint64_t *bus)
{
  if (!a.va || !n || n > a.bytes) return nullptr;
  const uint64_t align = arenaAlign(n);
  const uint64_t top = a.bus + a.bytes;
  const uint64_t at = (top - n) & ~(align - 1);
  if (at < a.bus + a.used) return nullptr;
  a.bytes = uint32_t(at - a.bus);
  if (bus) *bus = at;
  uint8_t *p = a.va + (at - a.bus);
  uint32_t i = 0;
  for (; i + 8 <= n; i += 8) *reinterpret_cast<uint64_t *>(p + i) = 0;
  for (; i < n; ++i) p[i] = 0;
  return p;
}

// The answer for a region of type 4: carved on the first request, the same address afterwards. `keep`: this pass was told that a
// calibration was done (cal_done 1), so what the firmware wrote there is left as it is; otherwise it is zeroed, as every region of
// today's exchange is. A larger size than the one carved is answered from the window's start (zeroed, nothing kept): 0 then, and
// the owner falls back to its own allocation.
inline uint64_t wifiCalDbRegion(WifiCalDb &db, Arena &a, uint32_t bytes, bool keep, uint8_t **va)
{
  if (!bytes) return 0;
  if (!db.va) {
    uint64_t bus = 0;
    uint8_t *p = arenaCarveTail(a, bytes, &bus);
    if (!p) {
      ++db.refused;
      return 0;
    }
    db.va = p;
    db.bus = bus;
    db.bytes = bytes;
    ++db.carves;
    db.lastKept = false;
    if (va) *va = p;
    return bus;
  }
  if (bytes > db.bytes) {
    ++db.refused;
    return 0;
  }
  ++db.reuses;
  db.lastKept = keep;
  if (keep) {
    ++db.kept;
  } else {
    ++db.zeroed;
    uint32_t i = 0;
    for (; i + 8 <= db.bytes; i += 8) *reinterpret_cast<uint64_t *>(db.va + i) = 0;
    for (; i < db.bytes; ++i) db.va[i] = 0;
  }
  if (va) *va = db.va;
  return db.bus;
}

// ---------------------------------------------------------------------------------------------- the calibration across passes
enum WifiCalPass : unsigned { kCalPassNone = 0, kCalPassCalibrate = 1, kCalPassCalibrated = 2 };
enum WifiCalOutcome : unsigned {
  kCalNotAsked = 0,      // piano-wifi-cal absent or 0
  kCalPending,           // asked for, the first pass has not reached the ready indication yet
  kCalDone,              // mode 7 accepted, the done indication came: every later pass says cal_done 1
  kCalRefused,           // mode 7 refused: today's exchange went on in the same pass
  kCalTimedOut,          // no answer to mode 7, or no done indication within piano-wifi-caltimeout: restarted without it
};
inline const char *wifiCalOutcomeName(unsigned o)
{
  switch (o) {
  case kCalNotAsked: return "not asked for (piano-wifi-cal=0)";
  case kCalPending: return "asked for, not yet run";
  case kCalDone: return "done (cal_done 1 from the next pass on)";
  case kCalRefused: return "refused by the firmware (today's exchange in the same pass)";
  default: return "timed out (the restart goes without it, as today)";
  }
}

struct WifiCalState {
  unsigned arg = 0;                  // piano-wifi-cal
  unsigned outcome = kCalNotAsked;
  unsigned restarts = 0;             // calibration passes that ended in a restart (at most one a boot)
  uint64_t asked = 0, accepted = 0, indicated = 0, ended = 0;   // ms timestamps of the first pass's steps (0: not reached)
};

inline void wifiCalInit(WifiCalState &s, unsigned arg)
{
  s = WifiCalState{};
  s.arg = arg == 1 ? 1u : 0u;
  s.outcome = s.arg ? kCalPending : kCalNotAsked;
}

// What the next pass's exchange does: calibrate once (the first pass that reaches the ready indication), then cal_done 1 on every
// pass after a calibration that came; nothing at all without the argument, or after a refusal or a timeout.
inline unsigned wifiCalPassMode(const WifiCalState &s)
{
  if (!s.arg) return kCalPassNone;
  if (s.outcome == kCalPending) return kCalPassCalibrate;
  if (s.outcome == kCalDone) return kCalPassCalibrated;
  return kCalPassNone;
}

// After a pass's exchange ended (done, stopped or a calibration pass): the outcome it settles. True when the owner must restart
// the firmware for the calibration (the client ended in kWlfwStepCalDone). A calibration pass a stop interrupted (the client
// stopped before its ready indication or in a calibration step with no deadline passed) leaves the calibration pending.
template <class Client>
inline bool wifiCalAfterExchange(WifiCalState &s, const Client &c, bool calEnded)
{
  if (c.cal != kCalPassCalibrate) return false;
  if (c.calRefused) {
    s.outcome = kCalRefused;
    return false;
  }
  if (!calEnded) return false;       // a failure or a stop: the next pass tries again
  s.outcome = c.calIndicated ? kCalDone : kCalTimedOut;
  ++s.restarts;
  return true;
}

// ------------------------------------------------------------------------------------------------------ the soft radio off
// piano-wifi-softoff: 0 (absent) today's hard off; 1 the station torn down (the scan stopped, the virtual device deleted, the rings
// disabled) and the firmware put OFF over its QMI service, WLAN_EN high and the chip powered; 2 the same without the mode OFF (the
// firmware left in mission mode with no virtual device, what the Linux driver's interface down leaves). The radio's next ON is
// today's clean restart (the chip is powered down first). A system sleep, a shutdown, a dead chip or a chip this driver does not
// hold take today's hard off.
enum WifiSoftOff : unsigned { kSoftOffNone = 0, kSoftOffModeOff = 1, kSoftOffMission = 2 };
inline unsigned wifiSoftOffArg(uint32_t arg) { return arg == 1 || arg == 2 ? unsigned(arg) : 0u; }
inline unsigned wifiSoftOffAction(unsigned arg, bool chipHeld, bool chipDead, bool systemStop)
{
  if (!arg || !chipHeld || chipDead || systemStop) return kSoftOffNone;
  return arg;
}
inline const char *wifiSoftOffName(unsigned how)
{
  return how == kSoftOffModeOff ? "the firmware put OFF over QMI"
         : how == kSoftOffMission ? "the firmware left in mission mode"
                                  : "WLAN_EN low (hard)";
}

}  // namespace pianowifi
