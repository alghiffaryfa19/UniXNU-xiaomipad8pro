// SPDX-License-Identifier: BSD-2-Clause-Patent
// The compositor's late frames told to the GPU governor (native-gop-display-late-boost=MHZ, machdep.native_gop_late_boost; default 0:
// off). Analysis: private/host-checks/20261129-ws-cadence/ANALYSIS.md (not in the repository); docs/drivers/native-gop-display.md.
//
// At 120 Hz a swap has one period (8.33 ms) from WindowServer's heartbeat to the latch. On a light desktop the GPU governor sits at
// its demand floor (the load of a 60 /s desktop is below its up rule), where WindowServer's frame took 7-9 ms to retire: the swap
// misses the next latch, WindowServer composes every second heartbeat, and the half rate keeps the load low. The governor has a
// display hook for this, but no display driver of this tablet calls it. Here the worker's own fence wait is the signal:
//   enter:   a retired fence wait of kEnterUs or more asks PianoA830's "piano-gpu-boost" for a floor of MHZ for kHoldMs;
//   sustain: while a request is still in force (kHoldMs), a wait of kSustainUs or more renews it (the same frame at the floor would
//            be late again; without this rule the floor would drop every kHoldMs and the cadence alternate);
//   spacing: at most one request per kSpacingNs (the rule of PianoGpuBoost.h's input sender);
//   never:   a wait the hang guard ended (the GPU is not answering: a floor does not help), or with MHZ 0.
// Every ceiling of the governor (thermal, knob, Low Power) still wins: the request is a floor under them.
#pragma once
#include <stdint.h>

namespace goplateboost {

constexpr uint32_t kEnterUs = 3000;
constexpr uint32_t kSustainUs = 1000;
constexpr uint32_t kHoldMs = 100;
constexpr uint64_t kSpacingNs = 50000000ull;
constexpr uint32_t kMinMhz = 222, kMaxMhz = 1100;   // the daily table's demand floor and top (docs/drivers/gpu-dvfs-thermal.md)

// The published and the scanned rate are both 120 Hz, swaps are flipped and wait for the GPU's fence (as the fence deadline control).
constexpr bool available(uint32_t modeHz, uint32_t publishedHz, bool flip, bool fences)
{
    return modeHz == 120 && publishedHz == 120 && flip && fences;
}

// 0 (off) or a frequency of the table; a GMU level (1..16) or the input boost (0 with a hold) is not accepted here.
constexpr bool validMhz(uint32_t mhz) {return mhz == 0 || (mhz >= kMinMhz && mhz <= kMaxMhz);}

struct State {
    uint64_t lastRequestNs = 0;   // 0: none in force
    uint64_t lateWaits = 0;       // retired waits of kEnterUs or more (counted with the feature off too: the baseline)
    uint64_t begun = 0;           // requests that started a boost (none was in force)
    uint64_t requests = 0;        // requests decided (begun + renewed)
};

constexpr bool inForce(const State &s, uint64_t nowNs)
{
    return s.lastRequestNs != 0 && nowNs >= s.lastRequestNs && nowNs - s.lastRequestNs <= uint64_t(kHoldMs) * 1000000ull;
}

// One finished fence wait, on the display worker. True: send a request for mhz and kHoldMs now.
inline bool decide(State &s, uint32_t mhz, uint64_t waitedNs, bool retired, uint64_t nowNs)
{
    if (!retired)
        return false;
    const uint64_t waitedUs = waitedNs / 1000;
    if (waitedUs >= kEnterUs)
        s.lateWaits++;
    if (!mhz || !validMhz(mhz)) {
        s.lastRequestNs = 0;
        return false;
    }
    const bool active = inForce(s, nowNs);
    if (waitedUs < (active ? kSustainUs : kEnterUs))
        return false;
    if (active && nowNs - s.lastRequestNs < kSpacingNs)
        return false;
    if (!active)
        s.begun++;
    s.requests++;
    s.lastRequestNs = nowNs ? nowNs : 1;
    return true;
}

}  // namespace goplateboost
