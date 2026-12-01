// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. gop_swap_tickets_host.cpp -o /tmp/gop_swap_tickets_host && /tmp/gop_swap_tickets_host
//
// GopSwapTickets.h: the ticket table's rules, and a model of the whole swap service (a compositor with three pages on a 120 Hz
// heartbeat, one GPU ring, the family's one current swap, one worker that waits for the selected sequence and then flips, a
// latch at the next refresh) that checks the invariants the pipeline must keep and what it changes. The model's rates are
// properties of the model's loads, not tablet measurements.
#include "GopSwapTickets.h"

#include <cassert>
#include <cstdio>
#include <deque>
#include <functional>
#include <queue>
#include <vector>

using namespace gopticket;

#define CHECK(x) do { if (!(x)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

static int tableRules()
{
    int a, b, c, d, e, f;   // addresses stand in for requests
    Table t;
    uint32_t ring = 100;
    unsigned reads = 0;
    const auto read = [&](uint32_t *s) { reads++; *s = ring; return true; };
    const auto dead = [&](uint32_t *) { reads++; return false; };

    // First sight takes the ring's newest sequence once; a later look never refreshes it.
    Seen q1[] = {{&a, 1, 1, 1}};
    t.observe(q1, 1, false, 1000, read);
    CHECK(t.stats.captured == 1 && reads == 1 && t.live() == 1 && t.stats.readySet == 1 && t.stats.mainOnly == 1);
    ring = 105;
    Seen q2[] = {{&a, 1, 1, 1}, {&b, 2, 3, 1}};
    t.observe(q2, 2, false, 3000, read);
    CHECK(t.stats.captured == 2 && reads == 2 && t.find(&a, 1)->fence == 100 && t.find(&b, 2)->fence == 105);
    CHECK(t.stats.readyClear == 1 && t.stats.otherLayers == 1);
    t.observe(q2, 2, false, 3500, read);
    CHECK(reads == 2);   // nothing new: the provider is not asked

    // PROGRAM: the ticket's sequence, never newer than the ring's newest; the ticket is consumed.
    ring = 110;
    Selection s = t.select(&a, 1, 9000, true, true, ring);
    CHECK(s.fenced && s.fence == 100 && s.source == Source::Ticket && t.live() == 1);
    CHECK(t.stats.used == 1 && t.stats.early == 1 && t.stats.leadUs == 8000 && t.stats.excluded == 10);
    s = t.select(&a, 1, 9000, true, true, ring);   // a second PROGRAM of the same key has none
    CHECK(s.source == Source::Program && s.fence == 110);

    // The live switch off: today's sequence, the ticket still consumed.
    s = t.select(&b, 2, 9500, false, true, ring);
    CHECK(s.source == Source::Off && s.fence == 110 && t.live() == 0);

    // A swap PROGRAMmed in the call that first saw it: the same sequence as today (not counted as early).
    Seen q3[] = {{&c, 3, 1, 1}};
    t.observe(q3, 1, false, 10000, read);
    s = t.select(&c, 3, 10000, true, true, ring);
    CHECK(s.source == Source::Ticket && s.fence == 110 && t.stats.early == 1);

    // The provider does not answer at capture: no ticket, PROGRAM as today.
    Seen q4[] = {{&d, 4, 1, 1}};
    t.observe(q4, 1, false, 11000, dead);
    CHECK(t.stats.failed == 1 && t.live() == 0);
    s = t.select(&d, 4, 11000, true, true, ring);
    CHECK(s.source == Source::Program);
    // It does not answer at PROGRAM: no fence, with or without a ticket (today's path).
    t.observe(q4, 1, false, 12000, read);
    s = t.select(&d, 4, 12000, true, false, 0);
    CHECK(!s.fenced && s.source == Source::NoAnswer && t.live() == 0);

    // A request the family dropped from its queue: its ticket goes; a reused address with another swap ID is another key.
    Seen q5[] = {{&e, 5, 1, 0}};
    t.observe(q5, 1, false, 13000, read);
    Seen q6[] = {{&e, 6, 1, 0}};
    t.observe(q6, 1, false, 13500, read);
    CHECK(t.stats.pruned == 1 && t.live() == 1 && !t.find(&e, 5) && t.find(&e, 6));
    t.observe(nullptr, 0, false, 13600, read);
    CHECK(t.stats.pruned == 2 && t.live() == 0);

    // Too old, and ahead of the ring (it restarted): today's sequence.
    Seen q7[] = {{&f, 7, 1, 1}};
    t.observe(q7, 1, false, 20000, read);
    s = t.select(&f, 7, 20000 + kMaxAgeUs + 1, true, true, ring);
    CHECK(s.source == Source::Stale && s.fence == ring);
    t.observe(q7, 1, false, 30000, read);
    s = t.select(&f, 7, 30100, true, true, 5);   // the ring's newest is behind the ticket
    CHECK(s.source == Source::Ahead && s.fence == 5);

    // Sequence numbers wrap.
    ring = 0xfffffffeu;
    t.observe(q7, 1, false, 40000, read);
    s = t.select(&f, 7, 40100, true, true, 3);
    CHECK(s.source == Source::Ticket && s.fence == 0xfffffffeu && t.stats.excluded == 10 + 5);

    // More queued than slots: the rest is PROGRAMmed as today; display off or stop leaves nothing.
    int many[kSlots + 2];
    Seen q8[kSlots + 2];
    for (unsigned i = 0; i < kSlots + 2; i++) q8[i] = {&many[i], 100 + i, 1, 1};
    const uint64_t overflowBefore = t.stats.overflow;
    t.observe(q8, kSlots + 2, true, 50000, read);
    CHECK(t.live() == kSlots && t.stats.overflow == overflowBefore + 3);
    s = t.select(&many[kSlots], 100 + kSlots, 50100, true, true, ring);
    CHECK(s.source == Source::Program);
    t.clear();
    CHECK(t.live() == 0 && t.stats.cleared == kSlots);
    s = t.select(&many[0], 100, 50200, true, true, ring);
    CHECK(s.source == Source::Program);

    CHECK(enabled(1, 2, true, true, true, true, false, false));
    CHECK(!enabled(0, 2, true, true, true, true, false, false) && !enabled(2, 2, true, true, true, true, false, false));
    CHECK(!enabled(1, 1, true, true, true, true, false, false) && !enabled(1, 2, false, true, true, true, false, false));
    CHECK(!enabled(1, 2, true, false, true, true, false, false) && !enabled(1, 2, true, true, false, true, false, false));
    CHECK(!enabled(1, 2, true, true, true, false, false, false) && !enabled(1, 2, true, true, true, true, true, false));
    CHECK(!enabled(1, 2, true, true, true, true, false, true));
    return 0;
}

// ------------------------------------------------------------------------------------------------------------- the model
struct Load {
    uint64_t wsCpuUs, wsGpuUs;     // the compositor's CPU time before it submits, and its GPU job
    uint64_t appGpuUs, appAtUs;    // an application's GPU job every heartbeat, submitted this long after it (0 cost: none)
    unsigned pages = 3;            // the compositor's pages: 3 lets it submit one swap behind the current one, 2 none
    uint64_t phaseUs = 500;        // its heartbeat after each refresh (a free-running timer: any phase)
};
struct Events {
    uint64_t hangAtUs = 0, hangForUs = 0;   // the GPU retires nothing in this window
    uint64_t offAtUs = 0, onAtUs = 0;       // display off .. on (sleep/wake): the service quiesces, the ring restarts
    uint64_t switchOffAtUs = 0;             // the live switch goes off here
};
struct Result {
    uint64_t latched = 0, timeouts = 0, tearRisk = 0, sameWindow = 0, disorder = 0, fenceOutside = 0, earlyComplete = 0;
    uint64_t latencyUs = 0;   // submit to latch, summed
    uint64_t firstLatchUs = 0, lastLatchUs = 0, twoPeriod = 0, maxOutstanding = 0, offDrops = 0, usedWhileOff = 0;
    Stats stats;
    double hz() const { return latched > 1 ? (latched - 1) * 1e6 / double(lastLatchUs - firstLatchUs) : 0; }
};

struct Model {
    static constexpr uint64_t kPeriod = 8333, kLatchMargin = 300, kPrepare = 330, kPoll = 1000, kBudget = 1000000;
    struct Swap {
        uint32_t id;
        uint32_t ownSeq;       // the compositor's GPU job for this frame
        uint64_t submitUs;
    };
    struct Event {
        uint64_t at, order;
        std::function<void()> run;
        bool operator<(const Event &o) const { return at != o.at ? at > o.at : order > o.order; }
    };
    std::priority_queue<Event> events;
    uint64_t now = 0, order = 0;
    // The GPU: one ring, jobs in order.
    uint32_t submitted = 0;
    uint64_t gpuFree = 0;
    std::vector<uint64_t> retireAt{0};   // by sequence
    uint32_t ringBase = 0;               // sequences below it belong to a ring before a restart (all retired)
    Events ev;
    // The family and the display.
    std::deque<Swap> queue;
    std::vector<Swap> storage;   // stable addresses stand in for requests
    bool hasCurrent = false, on = true, pipeline, use = true, rendering = false;
    Swap current{};
    unsigned outstanding = 0;
    uint32_t nextID = 1, lastLatchedID = 0;
    uint64_t lastLatchWindow = 0;
    Table table;
    Result r;
    Load load;

    Model(bool pipe, Load l, Events e) : ev(e), pipeline(pipe), load(l) { storage.reserve(1 << 16); }
    void at(uint64_t t, std::function<void()> f) { events.push({t, order++, std::move(f)}); }
    uint32_t gpuSubmit(uint64_t cost)
    {
        uint64_t start = now > gpuFree ? now : gpuFree;
        if (ev.hangForUs && start < ev.hangAtUs + ev.hangForUs && start + cost > ev.hangAtUs)
            start = ev.hangAtUs + ev.hangForUs;   // the job that meets the hang retires only after it
        gpuFree = start + cost;
        retireAt.push_back(gpuFree);
        return ++submitted;
    }
    uint32_t gpuRetired() const
    {
        uint32_t s = submitted;
        while (s > ringBase && retireAt[s] > now) s--;
        return s;
    }
    const void *key(const Swap &s) const { return &storage[s.id - 1]; }
    void swapBegin()
    {
        if (!on) {
            table.clear();
            return;
        }
        if (pipeline) {
            Seen seen[kSlots];
            unsigned n = 0;
            for (const Swap &s : queue)
                if (n < kSlots) seen[n++] = {key(s), s.id, 1, 0};   // the ready mask is not part of the rule
            table.observe(seen, n, queue.size() > kSlots, now, [&](uint32_t *seq) { *seq = submitted; return true; });
        }
        if (hasCurrent || queue.empty()) return;
        current = queue.front();
        queue.pop_front();
        hasCurrent = true;
        uint32_t fence = submitted;
        if (pipeline) {
            const Selection s = table.select(key(current), current.id, now, use, true, submitted);
            fence = s.fence;
            if (s.source == Source::Ticket && !use) r.usedWhileOff++;
        }
        // Never before the frame's own GPU job, never after what PROGRAM reads today.
        if (int32_t(fence - current.ownSeq) < 0 || int32_t(submitted - fence) < 0) r.fenceOutside++;
        worker(fence, now);
    }
    void worker(uint32_t fence, uint64_t began)
    {
        if (int32_t(gpuRetired() - fence) >= 0) {
            const uint64_t flush = now + kPrepare;
            const uint64_t window = (flush + kLatchMargin + kPeriod - 1) / kPeriod;   // the refresh that latches it
            at(window * kPeriod, [this, flush, window] { latch(flush, window); });
            return;
        }
        if (now - began >= kBudget) {   // the hang guard: not drawn, the swap completes, the previous frame stays
            r.timeouts++;
            at(now, [this] { complete(); });
            return;
        }
        at(now + kPoll, [this, fence, began] { worker(fence, began); });
    }
    void latch(uint64_t flush, uint64_t window)
    {
        if (flush < retireAt[current.ownSeq] && current.ownSeq > ringBase) r.tearRisk++;   // flipped before its frame was drawn
        if (window <= lastLatchWindow) r.sameWindow++;                                      // two flips in one latch window
        if (current.id <= lastLatchedID) r.disorder++;
        if (lastLatchWindow && window == lastLatchWindow + 2) r.twoPeriod++;
        lastLatchWindow = window;
        lastLatchedID = current.id;
        r.latencyUs += now - current.submitUs;
        if (!r.latched++) r.firstLatchUs = now;
        r.lastLatchUs = now;
        complete();
    }
    void complete()
    {
        if (!hasCurrent) r.earlyComplete++;
        hasCurrent = false;
        outstanding--;   // the page the previous frame held is the compositor's again
        swapBegin();
    }
    void heartbeat(uint64_t k)
    {
        if (ev.offAtUs && now >= ev.offAtUs && now < ev.onAtUs) {
            if (on) {   // display off: the compositor stops, queued swaps are dropped by the family, the ring restarts
                on = false;
                r.offDrops += queue.size();
                outstanding -= unsigned(queue.size());
                queue.clear();
                swapBegin();
            }
        } else if (!on) {
            on = true;
            ringBase = submitted;   // everything before is retired; new sequences start again from here
        }
        if (ev.switchOffAtUs && now >= ev.switchOffAtUs) use = false;
        if (on && load.appGpuUs) at(now + load.appAtUs, [this] { gpuSubmit(load.appGpuUs); });
        if (on && !rendering && outstanding < load.pages - 1) {   // a free page: the one on glass and the outstanding swaps hold theirs
            rendering = true;
            at(now + load.wsCpuUs, [this] {
                rendering = false;
                if (!on) return;
                Swap s{nextID++, gpuSubmit(load.wsGpuUs), now};
                storage.push_back(s);
                queue.push_back(s);
                if (++outstanding > r.maxOutstanding) r.maxOutstanding = outstanding;
                swapBegin();
            });
        }
        at((k + 1) * kPeriod + load.phaseUs, [this, k] { heartbeat(k + 1); });
    }
    Result run(uint64_t untilUs)
    {
        at(load.phaseUs, [this] { heartbeat(0); });
        while (!events.empty() && events.top().at <= untilUs) {
            Event e = events.top();
            events.pop();
            now = e.at;
            e.run();
        }
        r.stats = table.stats;
        return r;
    }
};

static Result run(bool pipe, Load load, Events ev = {}, uint64_t seconds = 20)
{
    Model m(pipe, load, ev);
    return m.run(seconds * 1000000);
}

static int invariants(const char *name, const Result &r)
{
    if (r.tearRisk || r.sameWindow || r.disorder || r.fenceOutside || r.earlyComplete || r.maxOutstanding > 2) {
        std::printf("FAIL %s: tear %llu same-window %llu disorder %llu fence-outside %llu early-complete %llu outstanding %llu\n",
                    name, (unsigned long long)r.tearRisk, (unsigned long long)r.sameWindow, (unsigned long long)r.disorder,
                    (unsigned long long)r.fenceOutside, (unsigned long long)r.earlyComplete, (unsigned long long)r.maxOutstanding);
        return 1;
    }
    return 0;
}

static int model()
{
    struct Case {
        const char *name;
        Load load;
        double min, max;   // modelled new frames per second, with and without the pipeline
    };
    const Case cases[] = {
        // Three pages (the compositor submits one swap behind the current one).
        {"3 pages, GPU 2.5 ms", {1500, 2500, 0, 0}, 119, 121},
        {"3 pages, GPU 6.5 ms", {1500, 6500, 0, 0}, 119, 121},
        {"3 pages, GPU 3.0 + app 4.0 ms", {1500, 3000, 4000, 3000, 3, 4500}, 119, 121},
        // More GPU work per frame than a period (the 2026-11-27 capture's 12.4 ms): GPU-bound.
        {"3 pages, GPU 12.2 + app 0.2 ms", {1500, 12200, 200, 3000}, 76, 82},
        // Two pages: the next frame starts only after the previous latch, so its whole cost must fit one period from a heartbeat
        // whose phase the panel does not set.
        {"2 pages, GPU 2.5 ms, phase 0.5 ms", {1500, 2500, 0, 0, 2, 500}, 119, 121},
        {"2 pages, GPU 2.5 ms, phase 6.5 ms", {1500, 2500, 0, 0, 2, 6500}, 59, 61},
        {"2 pages, GPU 12.2 + app 0.2 ms", {1500, 12200, 200, 3000, 2, 2500}, 39, 61},
    };
    for (const Case &c : cases) {
        const Result off = run(false, c.load), on = run(true, c.load);
        std::printf("model %-36s off %6.2f/s %5llu us  on %6.2f/s %5llu us  (tickets %llu, queued before PROGRAM %llu, "
                    "excluded later work %llu)\n", c.name, off.hz(), (unsigned long long)(off.latencyUs / off.latched), on.hz(),
                    (unsigned long long)(on.latencyUs / on.latched), (unsigned long long)on.stats.used,
                    (unsigned long long)on.stats.overlapped, (unsigned long long)on.stats.early);
        if (invariants(c.name, off) || invariants(c.name, on)) return 1;
        CHECK(off.hz() >= c.min && off.hz() <= c.max && on.hz() >= c.min && on.hz() <= c.max);
        // What the model says about the pipeline: it never costs a frame or latency, and by itself it does not add frames either
        // (the GPU draws the next frame whether or not the worker already waits for it; the rate follows the GPU time per frame
        // and how far ahead the compositor submits).
        CHECK(on.hz() >= off.hz() - 0.01 && on.hz() <= off.hz() + 0.5);
        CHECK(on.latencyUs / on.latched <= off.latencyUs / off.latched);
        CHECK(off.stats.captured == 0 && off.timeouts == 0 && on.timeouts == 0);
        CHECK(on.stats.used >= on.latched && on.stats.program == 0);
        if (c.load.pages == 2) CHECK(on.stats.overlapped == 0 && on.stats.early == 0);   // nothing is ever queued behind
    }
    const Load medium{1500, 3000, 4000, 3000, 3, 4500}, heavy{1500, 12200, 200, 3000};

    // A GPU that retires nothing for 1.5 s: the hang guard fires as without the pipeline, the service recovers.
    Events hang;
    hang.hangAtUs = 5000000;
    hang.hangForUs = 1500000;
    const Result hangOff = run(false, medium, hang), hangOn = run(true, medium, hang);
    std::printf("model GPU hang: timeouts off %llu on %llu, on %6.2f/s overall\n", (unsigned long long)hangOff.timeouts,
                (unsigned long long)hangOn.timeouts, hangOn.hz());
    if (invariants("hang off", hangOff) || invariants("hang on", hangOn)) return 1;
    CHECK(hangOff.timeouts >= 1 && hangOn.timeouts == hangOff.timeouts);
    CHECK(hangOn.latched > 2000 && hangOn.latched + 2 >= hangOff.latched);

    // Sleep and wake under load: the queue is dropped, tickets cleared, the ring restarts; nothing from before is used after.
    Events sleep;
    sleep.offAtUs = 6000000;
    sleep.onAtUs = 9000000;
    const Result slept = run(true, heavy, sleep);
    std::printf("model sleep/wake: %llu latched, %llu swaps dropped at display off, %llu tickets cleared or pruned, %llu timeouts\n",
                (unsigned long long)slept.latched, (unsigned long long)slept.offDrops,
                (unsigned long long)(slept.stats.cleared + slept.stats.pruned), (unsigned long long)slept.timeouts);
    if (invariants("sleep", slept)) return 1;
    CHECK(slept.timeouts == 0 && slept.latched > 1200 && slept.offDrops >= 1 && slept.stats.cleared + slept.stats.pruned >= 1);
    CHECK(slept.stats.ahead == 0 && slept.stats.stale == 0);

    // The live switch off from 10 s: no ticket is used after it, every PROGRAM reads the ring as today.
    Events sw;
    sw.switchOffAtUs = 10000000;
    const Result switched = run(true, heavy, sw);
    std::printf("model live switch off at 10 s: %llu PROGRAMs with a ticket before, %llu with the switch off after\n",
                (unsigned long long)switched.stats.used, (unsigned long long)switched.stats.off);
    if (invariants("switch", switched)) return 1;
    CHECK(switched.usedWhileOff == 0 && switched.stats.off > 500 && switched.stats.used > 500);
    return 0;
}

int main()
{
    if (tableRules() || model()) return 1;
    std::printf("gop_swap_tickets_host: PASS\n");
    return 0;
}
