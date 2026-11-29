// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of GopLateBoost.h: the late-frame boost rule of NativeGopDisplay (native-gop-display-late-boost).
#include <cstdint>
#include <cstdio>
#include "GopLateBoost.h"

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

using namespace goplateboost;
static constexpr uint64_t kMs = 1000000ull, kUs = 1000ull;

static void testArguments()
{
    CHECK(available(120, 120, true, true));
    CHECK(!available(60, 60, true, true));
    CHECK(!available(120, 60, true, true));
    CHECK(!available(60, 120, true, true));
    CHECK(!available(120, 120, false, true));
    CHECK(!available(120, 120, true, false));
    CHECK(validMhz(0) && validMhz(222) && validMhz(607) && validMhz(1100));
    CHECK(!validMhz(1) && !validMhz(16) && !validMhz(160) && !validMhz(221) && !validMhz(1101) && !validMhz(0xffffffffu));
}

static void testOffAndBaseline()
{
    State s;
    CHECK(!decide(s, 0, 9000 * kUs, true, 10 * kMs));       // off: never
    CHECK(s.lateWaits == 1 && s.requests == 0 && s.begun == 0 && s.lastRequestNs == 0);
    CHECK(!decide(s, 0, 2999 * kUs, true, 20 * kMs));
    CHECK(s.lateWaits == 1);                                 // below the enter threshold: not late
    CHECK(!decide(s, 16, 9000 * kUs, true, 30 * kMs));       // a GMU level is not a frequency: refused, counted late
    CHECK(s.lateWaits == 2 && s.requests == 0);
    CHECK(!decide(s, 607, 2000000 * kUs, false, 40 * kMs));  // the hang guard ended it: no request, not counted
    CHECK(s.lateWaits == 2 && s.requests == 0);
}

static void testEnterSustainSpacing()
{
    State s;
    uint64_t now = 1000 * kMs;
    CHECK(!decide(s, 607, 2999 * kUs, true, now));           // not late enough to enter
    CHECK(decide(s, 607, 3000 * kUs, true, now));            // enter
    CHECK(s.begun == 1 && s.requests == 1 && inForce(s, now));
    // 120 /s swaps under the floor, each 2 ms of GPU: renewed at most every 50 ms, never dropped while they keep coming.
    unsigned sent = 0;
    for (unsigned i = 1; i <= 120; ++i) {
        now += 8333 * kUs;
        if (decide(s, 607, 2000 * kUs, true, now))
            ++sent;
        CHECK(inForce(s, now));
    }
    CHECK(sent >= 16 && sent <= 20);                         // one second: about every 50 ms (6 periods = 50 ms)
    CHECK(s.begun == 1 && s.requests == 1 + sent);
    // Under the floor the frame is cheap (below the sustain threshold): no renewal, the boost runs out, a cheap frame does not re-enter.
    const uint64_t last = s.lastRequestNs;
    for (unsigned i = 0; i < 30; ++i) {
        now += 8333 * kUs;
        CHECK(!decide(s, 607, 999 * kUs, true, now));
    }
    CHECK(s.lastRequestNs == last && !inForce(s, now));
    CHECK(!decide(s, 607, 2000 * kUs, true, now));           // 2 ms no longer renews: nothing is in force
    CHECK(decide(s, 607, 7400 * kUs, true, now));            // late again: a new boost
    CHECK(s.begun == 2);
    // Spacing: a second late wait 10 ms later does not send; one 50 ms later does.
    CHECK(!decide(s, 607, 7400 * kUs, true, now + 10 * kMs));
    CHECK(decide(s, 607, 7400 * kUs, true, now + 50 * kMs));
    CHECK(s.begun == 2);
    // Exactly at the hold's end it is still in force; one nanosecond later it is a new boost.
    State t;
    CHECK(decide(t, 734, 5000 * kUs, true, 5 * kMs));
    CHECK(inForce(t, 5 * kMs + kHoldMs * kMs) && !inForce(t, 5 * kMs + kHoldMs * kMs + 1));
    CHECK(decide(t, 734, 1000 * kUs, true, 5 * kMs + kHoldMs * kMs) && t.begun == 1);
    CHECK(!decide(t, 734, 1000 * kUs, true, 5 * kMs + 2 * kHoldMs * kMs + 1) && t.begun == 1);
}

static void testSwitchOffAndClock()
{
    State s;
    CHECK(decide(s, 607, 8000 * kUs, true, 0));              // time 0 is a valid clock value
    CHECK(s.lastRequestNs != 0 && inForce(s, 10 * kMs));
    CHECK(!decide(s, 0, 8000 * kUs, true, 20 * kMs));        // switched off: the state forgets the boost
    CHECK(!inForce(s, 20 * kMs));
    CHECK(!decide(s, 607, 2000 * kUs, true, 30 * kMs));      // back on: must enter again
    CHECK(decide(s, 607, 3000 * kUs, true, 40 * kMs) && s.begun == 2);
    CHECK(!inForce(s, 30 * kMs));                            // a clock before the request: not in force (no underflow)
}

// The cadence model of the analysis: one swap outstanding, heartbeat every period, latch on the panel's own grid at a phase;
// GPU time per frame = work / MHz. Returns new frames per second over 2 s.
static double cadence(uint32_t boostMhz, double phaseMs, double workMsAt222, double cpuMs)
{
    const double P = 1000.0 / 120;
    State s;
    double mhz = 222, boostUntil = -1, busyUntil = -1;
    unsigned frames = 0;
    for (unsigned tick = 0; tick < 240; ++tick) {
        const double t = tick * P;
        if (t < busyUntil)
            continue;                                         // the previous swap has not completed: no page
        if (t >= boostUntil)
            mhz = 222;
        const double gpu = workMsAt222 * 222 / mhz;
        const double flush = t + cpuMs + gpu;
        double latch = phaseMs;
        while (latch < flush)
            latch += P;
        if (decide(s, boostMhz, uint64_t(gpu * 1e6), true, uint64_t(flush * 1e6))) {
            mhz = boostMhz;
            boostUntil = flush + kHoldMs;
        }
        busyUntil = latch;
        ++frames;
    }
    return frames / 2.0;
}

static void testCadenceModel()
{
    // Off: 7.4 ms of GPU at the floor: every second heartbeat, at any latch phase.
    for (double phase = 0.5; phase < 8.3; phase += 1.0) {
        const double off = cadence(0, phase, 7.4, 0.5);
        CHECK(off >= 59 && off <= 61);
    }
    // On at 607 MHz: 2.7 ms of GPU; 120 /s while the latch phase leaves room, 60 /s in the rest of the beat.
    unsigned full = 0, half = 0;
    for (double phase = 0.25; phase < 8.3; phase += 0.5) {
        const double on = cadence(607, phase, 7.4, 0.5);
        CHECK(on >= 59 && on <= 121);
        full += on >= 118;
        half += on <= 62;
    }
    CHECK(full >= 9 && full + half == 17);                   // more than half of the phases reach 120 /s; none is in between
    // A cheap desktop never asks.
    State s;
    for (unsigned i = 0; i < 100; ++i)
        CHECK(!decide(s, 607, 900 * kUs, true, i * 8 * kMs));
    CHECK(s.requests == 0 && s.lateWaits == 0);
}

int main()
{
    testArguments();
    testOffAndBaseline();
    testEnterSustainSpacing();
    testSwitchOffAndClock();
    testCadenceModel();
    std::printf("gop_late_boost_host: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
