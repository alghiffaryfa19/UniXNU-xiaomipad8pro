// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -pthread -I.. gop_mode_transaction_host.cpp -o /tmp/gop_mode_transaction_host && /tmp/gop_mode_transaction_host
#include "GopModes.h"
#include "GopPanelPower.h"

#include <cassert>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

using namespace gopmodes;

namespace {

enum Status { success, aborted, offline, notReady, invalid, unexpectedError };

// QuartzCore 27.3 selector consumers observed by the audit.
struct Caller {
    bool builtin = false, aborts = false, modeMapCleared = false;
    void complete(Status reply)
    {
        if (reply == success) return;
        aborts = builtin;
        modeMapCleared = !builtin;
    }
};

struct Display {
    std::mutex gate;
    std::condition_variable changed;
    gopcompose::PanelPower power;
    bool active = false, closing = false, parked = false;
    bool pendingCompletion = true;
    bool connected = true, timingKnown = true, dpuQuarantined = false;
    bool colorBusy = false;
    unsigned activeHz = 120, id = 1000, hardwareHz = 120, waits = 0, powerWaits = 0, colorWaits = 0;
    uint64_t due = 42;
    Presentation presentation = Presentation::online;
    std::vector<unsigned> hardwareRequests;
    Status injected = success;
    unsigned replyHz = 0;

    Status request(unsigned id, Caller &caller, unsigned color = kColorID)
    {
        const auto selection = select(true, 0, color, id);
        if (selection.action == Action::badColor || selection.action == Action::badTiming) return invalid;
        std::unique_lock lock(gate);
        const auto result = serialize(active, closing, offline, [&] {
            ++waits;
            changed.notify_all();
            changed.wait(lock);
        }, [&] { changed.notify_all(); }, [&] {
            while (!closing && !power.canPresent()) {
                ++powerWaits;
                changed.notify_all();
                changed.wait(lock);
            }
            if (closing || !connected) return offline;
            parked = true;
            while (colorBusy) {
                ++colorWaits;
                changed.notify_all();
                changed.wait(lock);
            }
            const auto reply = switchMode(selection.index, activeHz, success, aborted, offline, notReady,
                [&](unsigned hz, unsigned &verified) {
                    assert(parked && active && pendingCompletion && connected);
                    hardwareRequests.push_back(hz);
                    if (injected == success) hardwareHz = replyHz ? replyHz : hz;
                    verified = replyHz ? replyHz : injected == success ? hz : 0;
                    return injected;
                }, [&](unsigned index) {
                    assert(hardwareHz == kPair[index].hz && parked);
                    activeHz = kPair[index].hz;
                    this->id = kPair[index].id;
                    due = modeDeadline(due, 500, 1000000 / activeHz);
                }, [&](Presentation state) {
                    assert(parked && pendingCompletion);
                    presentation = state;
                    connected = false;
                    timingKnown = state != Presentation::quarantined;
                    dpuQuarantined = !timingKnown;
                    due = 0;
                });
            if (reply == success || reply == notReady) parked = false;
            return reply;
        });
        if (result != success && result != notReady && !closing) assert(!connected && due == 0);
        caller.complete(result);
        return result;
    }

    void workerTick()
    {
        if (connected && !parked) pendingCompletion = false;
    }
};

void savedModeAndContention()
{
    Display display;
    Caller saved, following;
    assert(display.request(1002, saved) == invalid && display.hardwareRequests.empty());
    assert(display.request(1000, saved, 101) == invalid && display.hardwareRequests.empty());
    display.power.request(false);
    bool on = true;
    assert(display.power.begin(on) && !on);
    display.power.finish(on);
    display.colorBusy = true;
    std::thread first([&] { assert(display.request(1001, saved) == success); });
    {
        std::unique_lock lock(display.gate);
        display.changed.wait(lock, [&] { return display.powerWaits; });
    }
    std::thread second([&] { assert(display.request(1000, following) == success); });
    {
        std::unique_lock lock(display.gate);
        display.changed.wait(lock, [&] { return display.waits; });
        assert(display.hardwareRequests.empty() && !display.parked);
        assert(display.power.request(true) && display.power.begin(on) && on);
        assert(!display.power.canPresent());
        display.power.finish(on);
        display.changed.notify_all();
        display.changed.wait(lock, [&] { return display.colorWaits; });
        assert(display.hardwareRequests.empty() && display.parked && display.pendingCompletion);
        display.colorBusy = false;
        display.changed.notify_all();
    }
    first.join();
    second.join();
    assert((display.hardwareRequests == std::vector<unsigned>{60, 120}));
    assert(display.activeHz == 120 && display.id == 1000 && !display.parked);
    assert(!saved.aborts && !saved.modeMapCleared && !following.aborts && !following.modeMapCleared);
    const auto due = display.due;
    assert(display.request(1000, saved) == success && display.due == due);
    display.workerTick();
    assert(!display.pendingCompletion);
}

void terminalResults()
{
    const struct {
        Status reply;
        unsigned verifiedHz;
        bool cleanRollback;
    } cases[] = {{aborted, 120, true}, {aborted, 60, false}, {aborted, 0, false},
                 {success, 120, false}, {offline, 0, false}, {unexpectedError, 0, false}};
    for (auto test : cases) {
        Display display;
        Caller caller;
        display.injected = test.reply;
        display.replyHz = test.verifiedHz;
        assert(display.request(1001, caller) == (test.cleanRollback ? aborted : offline));
        assert(caller.modeMapCleared && !caller.aborts && !display.connected && display.parked);
        assert(display.activeHz == 120 && display.id == 1000 && !display.due);
        assert(display.timingKnown == test.cleanRollback && display.dpuQuarantined != test.cleanRollback);
        display.workerTick();
        assert(display.pendingCompletion);
        assert(display.request(1000, caller) == offline && display.hardwareRequests.size() == 1);
    }
    Caller internal{.builtin = true};
    internal.complete(aborted);
    assert(internal.aborts && !internal.modeMapCleared);
    assert(!wantsPair(1, 2, false, 120, false, true));
}

void builtInPacing()
{
    assert(wantsPair(1, 2, false, 120, true, false));
    assert(wantsPair(1, 2, false, 120, true, true));
    assert(!wantsPair(0, 2, false, 120, true, true));
    const auto saved = select(true, 120, kColorID, kPair[1].id);
    assert(saved.action == Action::change && kPair[saved.index].hz == 60);
    const uint64_t period = goprefresh::periodNs(kPair[saved.index].hz);
    PresentationPace pace;
    const uint64_t start = 100;
    assert(!pace.deferUntil(start));
    pace.didProgram(start, period);
    // Several arrivals and a fast completion in the same period must all
    // keep the next swap queued, including at the intervening 120 Hz vsync.
    for (uint64_t elapsed : {uint64_t(0), uint64_t(1), period / 2, period - 1})
        assert(pace.deferUntil(start + elapsed) == start + period);
    assert(!pace.deferUntil(start + period));
    const uint64_t late = start + 5 * period;
    assert(!pace.deferUntil(late));
    pace.didProgram(late, period);
    assert(pace.deferUntil(late + 1) == late + period);
    assert(select(true, 60, kColorID, kPair[1].id).action == Action::unchanged);
    assert(select(true, 60, kColorID, kPair[0].id).action == Action::change);
    assert(!modeDeadline(0, late, period));   // an idle display keeps its timer parked
    assert(modeDeadline(start + period, late, period) == late + period);
}

void stopWhileWaiting()
{
    Display display;
    Caller first, second;
    display.power.request(false);
    std::thread a([&] { assert(display.request(1001, first) == offline); });
    {
        std::unique_lock lock(display.gate);
        display.changed.wait(lock, [&] { return display.powerWaits; });
    }
    std::thread b([&] { assert(display.request(1000, second) == offline); });
    {
        std::unique_lock lock(display.gate);
        display.changed.wait(lock, [&] { return display.waits; });
        display.closing = true;
        display.changed.notify_all();
    }
    a.join();
    b.join();
    assert(!display.active && display.hardwareRequests.empty() && !display.parked);
}

void deferredModeKeepsPresentationOnline()
{
    Display display;
    Caller caller;
    display.injected = notReady;
    const auto due = display.due;
    assert(display.request(1001, caller) == notReady);
    assert(display.connected && !display.parked && !display.dpuQuarantined && display.due == due);
    assert(display.activeHz == 120 && display.hardwareHz == 120 && display.id == 1000);
    display.injected = success;
    assert(display.request(1001, caller) == success && display.activeHz == 60 && display.id == 1001);
    display.workerTick();
    assert(!display.pendingCompletion);
}

} // namespace

int main()
{
    savedModeAndContention();
    builtInPacing();
    terminalResults();
    deferredModeKeepsPresentationOnline();
    stopWhileWaiting();
    std::puts("NativeGopDisplay modes: built-in pacing, saved modes, serialized power/color, terminal results and stop passed");
}
