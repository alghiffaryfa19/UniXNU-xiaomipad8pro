// SPDX-License-Identifier: BSD-2-Clause-Patent
// wake-on-plug (2026-12-01 owner UX): plugging external power while the display is dark lights the display, the way iPad and
// Android do it. The request is IOPMrootDomain::requestUserActive, the API macOS itself uses for this: with a display wrangler
// it is wrangler->activityTickle (xnu iokit/Kernel/IOPMrootDomain.cpp); piano has no wrangler, so the kernel messages powerd
// with kIOPMMessageRequestUserActive and powerd makes the system user-active: the display comes back (the lock screen shows).
// It wakes the display without waking the system from real sleep: in S3 the request is not what does it - the charger attach is
// already a wake source when armed (piano-sleep-wake bit 4, USB-C), and that wake ends in a full wake with the display on.
// That behaviour stays unchanged: this path only runs while the system is awake.
//
// The rules, host-tested (tests/wake_on_plug_host.cpp): the gate machdep.piano_power_wake_on_plug (default 1, boot argument
// piano-power-wake-on-plug=0 for off), attach edges only (a detach never wakes), the system awake, the display KNOWN dark (an
// unknown display is never guessed), the keyboard cover not closed (PianoKeyboard's piano-keyboard-hall 0), and at most one
// request per 10 s so a flapping cable cannot storm the display. The state is one word; the caller owns it.
#ifndef PIANO_POWER_WAKE_ON_PLUG_H
#define PIANO_POWER_WAKE_ON_PLUG_H
#include <stdint.h>

namespace pianopower {

enum WopEdge : int { kWopEdgeNone = 0, kWopEdgeSource = 1, kWopEdgePlan = 2 };
constexpr uint32_t kWopMinMs = 10000;   // the flapping cable's bound: one request per this long at most

struct WopInput {
  bool gate = false;         // machdep.piano_power_wake_on_plug
  int edge = kWopEdgeNone;   // the attach edge seen this pass: the charge link's source attach or the connector plan
  bool awake = true;         // the system is awake: no sleep handover, no shutdown in view (S3: the wake mask does it)
  int display = -1;          // -1 unknown (no dark-idle block), 0 lit, 1 dark (the dark word of pianodark::Block)
  int lid = -1;              // -1 unknown (no PianoKeyboard service), 0 closed, 1 open (piano-keyboard-hall)
  uint64_t nowMs = 0;
};

struct WopState {
  uint64_t lastMs = 0;       // when the last request went out (0: none yet this boot)
};

inline const char *wopEdgeName(int e)
{
  return e == kWopEdgeSource ? "charge-link source attach" : e == kWopEdgePlan ? "connector plan consumer attach" : "none";
}

// The connector plan's own attach edge from its bytes: a fresh committed sample (valid), connected, and the power direction
// known with us the consumer (power 2): external power attached. A provider edge (power 1, our own sourced VBUS) and an
// unknown direction (power 0) are not plugs of external power.
inline bool wopPlanConsumer(uint32_t valid, uint32_t connected, uint32_t power)
{
  return valid != 0 && connected != 0 && power == 2u;
}

// Whether a display wake is requested now, and what to say: the reason, or null for no. A request starts the rate-limit
// window (lastMs); a no leaves the state untouched. A clock that went backwards counts as elapsed: a re-sync is not a flap.
inline const char *wopDecide(const WopInput &in, WopState *st)
{
  if (!in.gate || in.edge == kWopEdgeNone || !in.awake) return nullptr;   // asleep or no edge: nothing to do
  if (in.display != 1) return nullptr;                                    // lit or unknown: nothing to light
  if (in.lid == 0) return nullptr;                                        // the cover is closed: must not wake
  if (st->lastMs && in.nowMs >= st->lastMs && in.nowMs - st->lastMs < kWopMinMs) return nullptr;
  st->lastMs = in.nowMs;
  return in.edge == kWopEdgeSource ? "a source attached on the charge link, the display dark"
                                   : "the connector plan connected as a power consumer, the display dark";
}

}  // namespace pianopower

#endif
