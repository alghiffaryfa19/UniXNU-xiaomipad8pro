// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of GopFrameInfo.h (native-gop-display-frame-info): schema, packet, hand-off, the reported time, and a model of the
// 27.3 consumer (IOMFBDisplay::add_timing + the heartbeat timer's phase alignment) fed by a 119.9984 Hz panel.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "GopFrameInfo.h"

static int checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

using namespace gopframeinfo;

static void testSchema()
{
    CHECK(validMode(0) && validMode(1) && validMode(2) && !validMode(3));
    CHECK(validPhaseUs(0) && validPhaseUs(500) && validPhaseUs(-4000) && validPhaseUs(4000) && !validPhaseUs(4001) && !validPhaseUs(-4001));
    CHECK(enabled(1, 2, true, 120, 120, true, true, true, false) && enabled(2, 2, true, 120, 120, true, true, true, false));
    CHECK(!enabled(0, 2, true, 120, 120, true, true, true, false));    // off
    CHECK(!enabled(3, 2, true, 120, 120, true, true, true, false));
    CHECK(!enabled(1, 1, true, 120, 120, true, true, true, false));    // 27.0.1 layout
    CHECK(!enabled(1, 2, false, 120, 120, true, true, true, false));   // second display
    CHECK(!enabled(1, 2, true, 60, 60, true, true, true, false) && !enabled(1, 2, true, 120, 60, true, true, true, false));
    CHECK(!enabled(1, 2, true, 120, 120, false, true, true, false));   // no refresh contract
    CHECK(!enabled(1, 2, true, 120, 120, true, false, true, false));   // copies
    CHECK(!enabled(1, 2, true, 120, 120, true, true, false, false));   // completion before the latch
    CHECK(!enabled(1, 2, true, 120, 120, true, true, true, true));     // dynamic 60/120
    unsigned count = 9, flags = 9;
    char name[64];
    std::memset(name, 'x', sizeof name);
    CHECK(enumerate(0, &count, name, &flags) && count == 2 && flags == 0 && !std::strcmp(name, "Presentation_time"));
    CHECK(enumerate(1, &count, name, &flags) && !std::strcmp(name, "Presentation_delta"));
    CHECK(!enumerate(2, &count, name, &flags) && count == 2 && name[0] == 0);
    CHECK(!enumerate(0, nullptr, name, &flags) && !enumerate(0, &count, nullptr, &flags) && !enumerate(0, &count, name, nullptr));
    CHECK(validMask(0) && validMask(3) && validMask(0x80000003u) && !validMask(4) && !validMask(0x40000001u));
}

static void testPacket()
{
    const uint64_t t = 0x0000001234567890ull, prev = t - 200000;
    Packet p = pack(3, 77, t, prev);
    CHECK(p.count == 6 && p.args[0] == 0x80000003u && p.args[1] == 77 && p.args[2] == 0x34567890u && p.args[3] == 0x12u &&
          p.args[4] == 200000 && p.args[5] == 0);
    p = pack(0x80000001u, 0, t, 0);                 // time only; swap ID 0 is a valid ID
    CHECK(p.count == 4 && p.args[0] == 0x80000001u && p.args[1] == 0 && p.args[2] == 0x34567890u && p.args[3] == 0x12u);
    p = pack(2, 5, t, 0);                           // delta only, first packet: 0
    CHECK(p.count == 4 && p.args[0] == 0x80000002u && p.args[2] == 0 && p.args[3] == 0);
    CHECK(pack(3, 5, 0, prev).count == 0);          // nothing to report
    CHECK(pack(3, 5, prev, prev).count == 0 && pack(3, 5, prev - 1, prev).count == 0);   // a time that does not advance
    CHECK(pack(0, 5, t, prev).count == 0 && pack(0x80000000u, 5, t, prev).count == 0 && pack(4, 5, t, prev).count == 0);
}

static void testHandoff()
{
    Completion c{41, 1000};
    CHECK(c.take(40) == 0 && c.serial == 0 && c.time == 0);   // another job's time is dropped, not kept for a later swap
    c = {41, 1000};
    CHECK(c.take(41) == 1000 && c.take(41) == 0);             // once
    c = {0, 1000};
    CHECK(c.take(0) == 0);                                    // no serial waits
    Pending p{0, 500};
    CHECK(p.take(1) == 0 && p.take(0) == 0);                  // a mismatch consumes it
    p = {0, 500};
    CHECK(p.take(0) == 500 && p.take(0) == 0);                // swap ID 0
}

static void testRelbufInfo()
{
    constexpr uint64_t presented = 0x1234567890ull, requested = 0xfedcba9876ull, latch = 0x9034567890ull;
    const char *names[] = {"Presentation_time", "Presentation_delta", "Requested_presentation"};
    for (unsigned index = 0; index < 4; ++index) {
        unsigned count = 0, flags = 9;
        char name[64];
        std::memset(name, 'x', sizeof name);
        CHECK(enumerate(index, &count, name, &flags, true) == (index < 3));
        CHECK(count == 3 && flags == 0);
        char expected[64] = {};
        if (index < 3)
            std::strcpy(expected, names[index]);
        CHECK(std::memcmp(name, expected, sizeof name) == 0);
    }
    for (unsigned mask = 0; mask < 8; ++mask) {
        for (unsigned split : {0u, kSplit}) {
            const uint64_t values[] = {presented, 200000, requested};
            uint64_t expected[8] = {mask | kSplit, 21};
            unsigned count = mask ? 2 : 0;
            for (unsigned bit = 0; bit < 3; ++bit) {
                if (mask & (1u << bit)) {
                    expected[count++] = uint32_t(values[bit]);
                    expected[count++] = values[bit] >> 32;
                }
            }
            const auto packet = pack(mask | split, 21, presented, presented - 200000, true, requested);
            CHECK(packet.count == count);
            CHECK(std::memcmp(packet.args, expected, count * sizeof(uint64_t)) == 0);
            CHECK(validMask(mask | split, true) && validMask(mask | split) == (mask < 4));
        }
    }
    CHECK(!validMask(8, true) && !validMask(0x40000001u, true));
    CHECK(pack(4, 21, 0, 0, true, requested).count == 0);
    CHECK(pack(7, 21, presented, presented, true, requested).count == 0);
    uint64_t absolute = 0;
    Completion job{41, presented, latch};
    CHECK(job.take(41, &absolute) == presented && absolute == latch);
    CHECK(job.take(41, &absolute) == 0 && absolute == 0);
    job = {41, presented, latch};
    CHECK(job.take(42, &absolute) == 0 && absolute == 0);
    CHECK(job.take(41, &absolute) == 0 && absolute == 0);
    Pending swap{21, presented, latch};
    CHECK(swap.take(21, &absolute) == presented && absolute == latch);
    CHECK(swap.take(21, &absolute) == 0 && absolute == 0);
    swap = {21, presented, latch};
    CHECK(swap.take(20, &absolute) == 0 && absolute == 0);
    CHECK(swap.take(21, &absolute) == 0 && absolute == 0);
}

static void testStamp()
{
    const uint64_t P = 200000, L = 1000000000ull;             // 24 MHz ticks: 8.33 ms
    CHECK(stamp(L, P, 0) == L);                               // the latch itself
    CHECK(stamp(L, P, -2400) == L - 2400);                    // before the latch
    CHECK(stamp(L, P, 12000) == L + 12000 - P);               // 0.5 ms after a latch: the same grid point one period back
    CHECK(stamp(L, P, int64_t(P)) == L);                      // a whole period is the latch
    for (int64_t phase : {int64_t(-96000), int64_t(-1), int64_t(0), int64_t(1), int64_t(12000), int64_t(96000)}) {
        const uint64_t s = stamp(L, P, phase);
        CHECK(s && s <= L && L - s < P + 96001);              // never in the future
        CHECK((int64_t(s) - int64_t(L) - phase) % int64_t(P) == 0);   // on the grid latch + phase
        CHECK(stamp(L + P, P, phase) == s + P);               // consecutive latches: consecutive times
    }
    CHECK(stamp(0, P, 0) == 0 && stamp(L, 0, 0) == 0 && stamp(100, P, -100) == 0 && stamp(100, P, 12000) == 0);
    CHECK(stamp(L, P, int64_t(P) + 1) == 0);                  // more than a period ahead: refused
}

// The consumer (decoded IOMFBDisplay::add_timing): drops a time after now; n = round(delta / nominal); publishes the time; averages
// delta / n (up to 256 samples, then exponentially) when within nominal / 16. The heartbeat timer aligns to the last time and
// that period.
struct Consumer {
    double nominal, last = 0, sum = 0, period;
    unsigned samples = 0, refused = 0;
    explicit Consumer(double n) : nominal(n), period(n) {}
    void add(double t, double now)
    {
        if (t > now) {++refused; return;}
        if (last == 0) {last = t; return;}
        if (last >= t) return;
        const double n = std::round((t - last) / nominal);
        if (n == 0) return;
        const double per = (t - last) / n;
        last = t;
        if (std::fabs(per - nominal) > nominal / 16) return;
        if (samples < 256) {sum += per; period = sum / ++samples;}
        else {sum = sum - sum / 256 + per; period = sum / 256;}
    }
    double tickAfter(double t) const { return last + std::ceil((t - last) / period) * period; }
};

static void testPhaseLock()
{
    const double nominal = 1.0 / 120, panel = 1.0 / 119.9984, tick = 1.0 / 24e6;
    const uint64_t P = 200000;
    for (int phaseUs : {-1000, 0, 500, 2000}) {
        Consumer ca(nominal);
        const int64_t phase = int64_t(phaseUs) * 24;
        double worst = 0, free0 = 0, freeMax = 0;
        unsigned sent = 0;
        uint64_t previous = 0;
        for (unsigned k = 1; k < 120 * 700; ++k) {            // 700 s: more than one whole beat of the free-running timer
            if (k % 2 && k % 1000 > 100) continue;            // a 60 /s stretch, with 120 /s bursts
            const double latch = 100 + k * panel, jitter = ((k * 2654435761u) >> 20 & 0xff) * 1e-6 / 4;   // worker wake-up: 0..64 us
            const uint64_t seen = uint64_t((latch + jitter) / tick);
            const uint64_t s = stamp(seen, P, phase);
            const Packet p = pack(3, k, s, previous);
            CHECK(p.count == 6);
            previous = s;
            ++sent;
            ca.add(s * tick, (seen + 240) * tick);            // delivered 10 us later
            // the next heartbeat after this latch, against the grid latch + phase
            const double next = ca.tickAfter(latch + 100e-6), want = latch + phaseUs * 1e-6;
            double off = std::fmod(next - want, panel);
            if (off > panel / 2) off -= panel;
            if (k > 600 && std::fabs(off) > worst) worst = std::fabs(off);
            // the free-running timer of today, same check
            double f = std::fmod(100 + std::ceil((latch - 100) / nominal) * nominal - latch, panel);
            if (k == 601) free0 = f;
            if (k > 601 && std::fabs(f - free0) > freeMax) freeMax = std::fabs(f - free0);
        }
        CHECK(ca.refused == 0 && sent > 40000);
        CHECK(std::fabs(1 / ca.period - 119.9984) < 0.05);    // the averaged period follows the panel (noisy by the wake-up jitter)
        CHECK(worst < 150e-6);                                // locked: within the worker's wake-up jitter for the whole run
        CHECK(freeMax > 7e-3);                                // today's timer sweeps (nearly) a whole period in the same time
    }
    // A time in the future is refused by the consumer: stamp never produces one.
    Consumer ca(nominal);
    ca.add(10.0, 9.999);
    CHECK(ca.refused == 1);
}

// machdep.native_gop_frame_info_send: 0 reports nothing for a latched swap (the consumer keeps its reference and its timer
// free-runs at the mode's period), 1 re-locks at the next flipped swap; the switch never makes a time in the future.
static void testSendSwitch()
{
    CHECK(validSend(0) && validSend(1) && !validSend(2) && !validSend(-1));
    const uint64_t P = 200000, L = 1000000000ull;
    for (int64_t phase : {int64_t(-24000), int64_t(0), int64_t(12000)}) {
        CHECK(reported(true, L, P, phase) == stamp(L, P, phase));
        CHECK(reported(false, L, P, phase) == 0);
        CHECK(reported(true, 0, P, phase) == 0 && reported(false, 0, P, phase) == 0);
    }
    // The same-boot A/B on the consumer model: 120 s locked, 120 s with send 0, 120 s locked again.
    const double nominal = 1.0 / 120, panel = 1.0 / 119.9984, tick = 1.0 / 24e6;
    const int64_t phase = 500 * 24;
    Consumer ca(nominal);
    uint64_t previous = 0, sent = 0, heldCount = 0;
    double lockedWorst = 0, offDrift = 0, offStart = 0;
    for (unsigned k = 1; k < 120 * 360; ++k) {
        const unsigned second = k / 120;
        const bool send = second < 120 || second >= 240;
        const double latch = 100 + k * panel;
        const uint64_t seen = uint64_t(latch / tick);
        const uint64_t s = reported(send, seen, P, phase);
        if (!send) ++heldCount;
        if (s) {
            const Packet p = pack(3, k, s, previous);
            CHECK(p.count == 6);
            CHECK(s * tick <= latch + 1e-9);   // never in the future
            previous = s;
            ++sent;
            ca.add(s * tick, (seen + 240) * tick);
        }
        const double next = ca.tickAfter(latch + 100e-6), want = latch + 500e-6;
        double off = std::fmod(next - want, panel);
        if (off > panel / 2) off -= panel;
        if (off < -panel / 2) off += panel;
        if ((second >= 10 && second < 120) || second >= 250)
            lockedWorst = std::fabs(off) > lockedWorst ? std::fabs(off) : lockedWorst;
        if (k == 120 * 121) offStart = off;
        if (second >= 121 && second < 240 && std::fabs(off - offStart) > offDrift) offDrift = std::fabs(off - offStart);
    }
    CHECK(ca.refused == 0 && heldCount == 120 * 120 && sent > 120 * 230);
    CHECK(lockedWorst < 50e-6);   // locked before the switch-off and again within 10 s after the switch-on
    // Held after a lock, the consumer keeps the panel's averaged period, not the nominal one: the drift over 120 s stays well under
    // a period, so that arm is "free-running at the last lock", not today's beat (the tablet A/B boots with send 0 for today's).
    CHECK(offDrift < panel / 4);
    // Booted with send 0: no time reaches the consumer, its timer runs at the nominal period from its start: today's beat, which
    // sweeps more than 7 ms against the panel in 700 s (as testPhaseLock's free-running check).
    Consumer cold(nominal);
    double coldStart = 0, coldDrift = 0;
    for (unsigned k = 1; k < 120 * 700; ++k) {
        const double latch = 100 + k * panel;
        CHECK(reported(false, uint64_t(latch / tick), P, phase) == 0);
        double f = std::fmod(cold.tickAfter(latch) - latch, panel);
        if (k == 1) coldStart = f;
        if (std::fabs(f - coldStart) > coldDrift) coldDrift = std::fabs(f - coldStart);
    }
    CHECK(cold.samples == 0 && cold.last == 0 && coldDrift > 7e-3);
}

int main()
{
    testSchema();
    testPacket();
    testHandoff();
    testRelbufInfo();
    testStamp();
    testPhaseLock();
    testSendSwitch();
    std::printf("gop_frame_info_host: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
