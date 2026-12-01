// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "GopRefresh.h"

namespace gopmodes {

constexpr unsigned kColorID = 100, kTimingID = 1000;
constexpr bool wantsPair(uint32_t option, unsigned abi, bool external, unsigned bootHz, bool builtin, bool direct)
{
    return option == 1 && abi == 2 && !external && bootHz == 120 && (builtin || !direct);
}

constexpr bool readyPair(bool requested, bool dpuReady, unsigned verifiedHz)
{
    return requested && dpuReady && verifiedHz == 120;
}

struct Timing {
    unsigned id, hz;
};
constexpr Timing kPair[] = {{kTimingID, 120}, {kTimingID + 1, 60}};

constexpr unsigned count(bool paired) { return paired ? 2 : 1; }
constexpr Timing timing(bool paired, unsigned fixedHz, unsigned index)
{
    return paired ? kPair[index] : Timing{kTimingID, fixedHz};
}

enum class Action { badColor, badTiming, unchanged, change };
struct Selection {
    Action action;
    unsigned index = 0;
};

constexpr Selection select(bool paired, unsigned activeHz, unsigned color, unsigned id)
{
    if (color != kColorID)
        return {Action::badColor};
    for (unsigned i = 0; i < count(paired); ++i) {
        const Timing candidate = timing(paired, activeHz, i);
        if (candidate.id == id)
            return {candidate.hz == activeHz ? Action::unchanged : Action::change, i};
    }
    return {Action::badTiming};
}

enum class Presentation { online, disconnected, quarantined };

// Wait releases the family gate. Keep one owner across power waits, and
// let each following request observe the preceding request's actual result.
template <class Status, class Wait, class Wake, class Run>
Status serialize(bool &active, const bool &closing, Status offline, Wait wait, Wake wake, Run run)
{
    while (active && !closing)
        wait();
    if (closing)
        return offline;
    active = true;
    const Status result = run();
    active = false;
    wake();
    return result;
}

template <class Status, class Latch, class Commit, class Disconnect>
Status switchMode(unsigned index, unsigned previousHz, Status success, Status aborted, Status offline,
                  Status notReady, Latch latch, Commit commit, Disconnect disconnect)
{
    const unsigned hz = kPair[index].hz;
    unsigned verified = 0;
    const Status result = latch(hz, verified);
    if (result == notReady)   // power or colour deferred the request before any timing store
        return result;
    if (result == success && verified == hz) {
        if (hz != previousHz)
            commit(index);
        return success;
    }
    const bool rolledBack = result == aborted && verified == previousHz;
    disconnect(rolledBack ? Presentation::disconnected : Presentation::quarantined);
    return rolledBack ? aborted : offline;
}

constexpr uint64_t modeDeadline(uint64_t due, uint64_t now, uint64_t period)
{
    return due ? goprefresh::nextDeadline(0, now, period) : 0;
}

// The hardware still scans at 120 Hz. Cap promotion of new swaps at the
// software rate, including submissions and immediate completion callbacks.
struct PresentationPace {
    uint64_t nextSwap = 0;

    uint64_t deferUntil(uint64_t now) const { return now < nextSwap ? nextSwap : 0; }
    void didProgram(uint64_t now, uint64_t period) { nextSwap = now + period; }
};

}  // namespace gopmodes
