// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from GopFramebuffer NativeTimedPresent.h (see NOTICE).
#pragma once
#include <stdint.h>

namespace goptimed {

struct Clock {
    uint64_t nowAbsolute, nowContinuous;
    uint64_t lastFrameEnd, period, horizon, accepted;
    bool periodCalibrated = false;
};

enum class Decision { Due, Early, NeedsPhase, OrdinaryUnphased, LatchEscape };

constexpr bool deferred(Decision decision)
{
    return decision == Decision::Early || decision == Decision::NeedsPhase;
}

constexpr bool consecutive(uint64_t now, uint64_t last, uint64_t nominal)
{
    if (!last || now <= last || !nominal)
        return false;
    const uint64_t delta = now - last;
    return delta >= nominal - nominal / 8 && delta <= nominal + nominal / 8;
}

struct VblankPhase {
    static constexpr unsigned kSpanFrames = 64;
    uint64_t last = 0, anchor = 0;
    uint64_t spanStart = 0, measuredPeriod = 0;
    unsigned spanFrames = 0;

    bool observe(uint64_t stamp, uint64_t nominal, bool estimate = false)
    {
        if (stamp == last)
            return false;
        const uint64_t previous = last;
        last = stamp;
        if (!consecutive(stamp, previous, nominal)) {
            anchor = spanStart = measuredPeriod = 0;
            spanFrames = 0;
            return false;
        }
        anchor = stamp;
        if (!estimate)
            return false;
        if (!spanFrames)
            spanStart = previous;
        // Only the endpoint IRQ latencies affect this average.
        if (++spanFrames < kSpanFrames)
            return false;
        const uint64_t average = (stamp - spanStart + kSpanFrames / 2) / kSpanFrames;
        measuredPeriod = measuredPeriod ? (3 * measuredPeriod + average + 2) / 4 : average;
        spanFrames = 0;
        return true;
    }

    // A new swap can rearm the watchdog before it fires. Expire the phase
    // anyway once the same 2.5 periods have passed without a hardware sample.
    bool usable(uint64_t now, uint64_t nominal) const
    {
        return anchor && (now <= anchor || now - anchor <= nominal * 5 / 2);
    }

    void reset() { *this = {}; }
};

inline Decision decide(uint64_t requestedContinuous, const Clock &c)
{
    if (!requestedContinuous || !c.period || c.nowContinuous < c.nowAbsolute)
        return Decision::Due;
    const uint64_t asleep = c.nowContinuous - c.nowAbsolute;
    if (requestedContinuous <= asleep)
        return Decision::Due;
    const uint64_t requested = requestedContinuous - asleep;
    if (requested <= c.nowAbsolute || requested - c.nowAbsolute <= c.period / 2 || requested - c.nowAbsolute > c.horizon)
        return Decision::Due;

    const uint64_t lastFrameEnd = c.lastFrameEnd > c.nowAbsolute ? c.nowAbsolute : c.lastFrameEnd;
    const uint64_t span = c.period + c.period / 16;
    const bool ordinary = c.accepted && (requested <= c.accepted || requested - c.accepted <= span);
    const uint64_t elapsed = lastFrameEnd ? c.nowAbsolute - lastFrameEnd : 0;
    const uint64_t agePeriods = elapsed / c.period;
    const uint64_t maxAge = c.periodCalibrated ? 120 : 16;
    if (!lastFrameEnd || agePeriods >= maxAge)
        return ordinary ? Decision::OrdinaryUnphased : Decision::NeedsPhase;

    const uint64_t untilNext = c.period - elapsed % c.period;
    if (agePeriods) {
        const uint64_t sinceEdge = elapsed % c.period;
        const uint64_t uncertainty = agePeriods * (c.period / (c.periodCalibrated ? 4096 : 512));
        if (sinceEdge <= uncertainty || untilNext <= uncertainty)
            return ordinary ? Decision::OrdinaryUnphased : Decision::NeedsPhase;
    }
    const uint64_t untilRequested = requested - c.nowAbsolute;
    if (untilRequested <= untilNext || untilRequested - untilNext <= c.period / 2)
        return Decision::Due;

    // With one free page, finish_update can stamp the next edge plus 7/8 period.
    // Let that stamp through while explicit targets at or beyond the following edge wait.
    const uint64_t afterNext = untilRequested - untilNext;
    if (agePeriods <= 2 && afterNext > c.period * 3 / 4 && afterNext < c.period - c.period / 16)
        return Decision::LatchEscape;
    return Decision::Early;
}

} // namespace goptimed
