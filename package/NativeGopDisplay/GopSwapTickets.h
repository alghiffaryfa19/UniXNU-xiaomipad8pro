// SPDX-License-Identifier: GPL-2.0-or-later
// NativeGopDisplay's swap pipeline (boot-arg piano-dpu-pipeline=1, default off), portable and host-tested
// (tests/gop_swap_tickets_host.cpp): no kernel header, no allocation, requests are opaque pointers that are compared and never
// dereferenced.
//
// The family serves one current swap. Without this file its GPU fence is the ring's newest sequence read when the swap is
// PROGRAMmed, which for a swap that waited behind the current one is the moment that one latched: the wait for the GPU starts
// only then, and its target also covers work handed to the GPU after the swap was submitted (the next frame of an application).
// A ticket moves that read to the first time the swap is seen in the family's finalized queue, which is the moment an idle
// queue PROGRAMs a swap today. The GPU then draws the next frame while the previous flip waits for its latch, and the worker
// finds the ticket's sequence retired (or nearly) when the swap becomes current.
//
// What does not change: one current swap, one worker, one flip per latch (PianoDpuFlip returns at the latch), completion at the
// latch, the worker's wait on the selected sequence with its hang guard, and every error path. A ticket is only ever an older
// sequence than the one PROGRAM would read: select() refuses one that is ahead of the ring (a reset), too old, or whose provider
// does not answer now, and then returns exactly what PROGRAM reads today.
#pragma once
#include <stdint.h>

namespace gopticket {

constexpr unsigned kSlots = 4;            // the current swap's successors that can hold a ticket (CoreAnimation keeps at most two)
constexpr uint64_t kMaxAgeUs = 250000;    // a ticket older than this is not used (a stalled queue: read the ring again)

// Internal panel, flip mode, completion at the job's end, GPU fences, the 27.3 request layout; not with direct scanout or the
// dynamic refresh pair (both carry their own producer rules).
constexpr bool enabled(uint32_t arg, unsigned abi, bool internal, bool flip, bool completesAtLatch, bool fences, bool direct,
                       bool dynamicRefresh)
{
    return arg == 1 && abi == 2 && internal && flip && completesAtLatch && fences && !direct && !dynamicRefresh;
}

// One request of the family's finalized queue as swap_begin_gated sees it. layers and ready are the raw 32-bit words of the
// request (diagnostics only: which of them the family's own readiness rule would have passed).
struct Seen {
    const void *request = nullptr;
    uint32_t swapID = 0;
    uint32_t layers = 0, ready = 0;
};

enum class Source : uint8_t {
    Program,    // no ticket: the ring's newest sequence now (today's rule)
    Ticket,     // the ticket's sequence
    Off,        // a ticket existed, the live switch is off
    Stale,      // ... it was older than kMaxAgeUs
    Ahead,      // ... its sequence is ahead of the ring's newest (the ring restarted)
    NoAnswer,   // the provider does not answer now: no fence at all, as today
};

struct Selection {
    bool fenced = false;
    uint32_t fence = 0;
    Source source = Source::Program;
};

struct Stats {
    uint64_t captured = 0;      // tickets taken
    uint64_t failed = 0;        // the provider did not answer at capture (no ticket)
    uint64_t overflow = 0;      // queue entries beyond kSlots (no ticket)
    uint64_t pruned = 0;        // tickets whose request left the queue without being programmed (dropped by the family)
    uint64_t cleared = 0;       // tickets dropped by clear() (display off, stop)
    uint64_t used = 0;          // PROGRAMs that took their ticket's sequence
    uint64_t overlapped = 0;    // ... captured before the call that PROGRAMmed them (the swap was queued behind another)
    uint64_t early = 0;         // ... whose sequence was older than the ring's newest at PROGRAM (work excluded from the wait)
    uint64_t leadUs = 0;        // ... the time between capture and PROGRAM, summed
    uint64_t excluded = 0;      // ... ring sequences between the ticket and the newest, summed
    uint64_t program = 0, off = 0, stale = 0, ahead = 0, noAnswer = 0;   // the other sources
    uint64_t readySet = 0, readyClear = 0;      // at capture: the family's ready mask covered the swap's layers, or not
    uint64_t mainOnly = 0, otherLayers = 0;     // at capture: raw layers == 1, or anything else
};

struct Table {
    struct Ticket {
        const void *request = nullptr;
        uint32_t swapID = 0;
        uint32_t fence = 0;
        uint64_t atUs = 0;
        bool live = false;
    };
    Ticket tickets[kSlots];
    Stats stats;

    unsigned live() const
    {
        unsigned n = 0;
        for (const Ticket &t : tickets) n += t.live;
        return n;
    }
    Ticket *find(const void *request, uint32_t swapID)
    {
        for (Ticket &t : tickets)
            if (t.live && t.request == request && t.swapID == swapID) return &t;
        return nullptr;
    }
    // Display off, stop, a provider change: nothing captured before survives.
    void clear()
    {
        for (Ticket &t : tickets) {
            stats.cleared += t.live;
            t = Ticket();
        }
    }
    // Under the family's gate, before swap_begin_gated promotes anything: queue[0..count) is the finalized queue from its head
    // (more: it is longer than the caller's array). A ticket whose request is no longer queued is dropped; each request seen for
    // the first time gets the ring's newest sequence, read at most once per call (read(&sequence) false: no answer, no ticket).
    // A ticket is never refreshed: it must not chase work submitted after its swap.
    template <class ReadSubmitted>
    void observe(const Seen *queue, unsigned count, bool more, uint64_t nowUs, ReadSubmitted read)
    {
        for (Ticket &t : tickets) {
            if (!t.live) continue;
            bool queued = false;
            for (unsigned i = 0; i < count && !queued; i++)
                queued = queue[i].request == t.request && queue[i].swapID == t.swapID;
            if (!queued) {
                stats.pruned++;
                t = Ticket();
            }
        }
        bool asked = false, answered = false;
        uint32_t sequence = 0;
        for (unsigned i = 0; i < count; i++) {
            const Seen &s = queue[i];
            if (!s.request || find(s.request, s.swapID)) continue;
            Ticket *free = nullptr;
            for (Ticket &t : tickets)
                if (!t.live && !free) free = &t;
            if (!free) {
                stats.overflow++;
                continue;
            }
            if (!asked) {
                asked = true;
                answered = read(&sequence);
            }
            if (!answered) {
                stats.failed++;
                continue;
            }
            *free = Ticket{s.request, s.swapID, sequence, nowUs, true};
            stats.captured++;
            ++*((s.ready & s.layers) == s.layers ? &stats.readySet : &stats.readyClear);
            ++*(s.layers == 1 ? &stats.mainOnly : &stats.otherLayers);
        }
        if (more) stats.overflow++;
    }
    // At PROGRAM (the swap is current and off the queue): the sequence its job waits for. answered/newest: the ring's newest
    // sequence read now, what PROGRAM uses without a ticket. The swap's ticket is consumed whatever the outcome.
    Selection select(const void *request, uint32_t swapID, uint64_t nowUs, bool use, bool answered, uint32_t newest)
    {
        Ticket *found = find(request, swapID);
        const Ticket ticket = found ? *found : Ticket();
        if (found) *found = Ticket();
        if (!answered) {
            stats.noAnswer++;
            return {false, 0, Source::NoAnswer};
        }
        if (!ticket.live) {
            stats.program++;
            return {true, newest, Source::Program};
        }
        if (!use) {
            stats.off++;
            return {true, newest, Source::Off};
        }
        if (nowUs - ticket.atUs > kMaxAgeUs) {
            stats.stale++;
            return {true, newest, Source::Stale};
        }
        if (static_cast<int32_t>(newest - ticket.fence) < 0) {
            stats.ahead++;
            return {true, newest, Source::Ahead};
        }
        stats.used++;
        stats.overlapped += nowUs != ticket.atUs;
        stats.early += newest != ticket.fence;
        stats.leadUs += nowUs - ticket.atUs;
        stats.excluded += newest - ticket.fence;
        return {true, ticket.fence, Source::Ticket};
    }
};

} // namespace gopticket
