// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoAdsp's IPCC receive doorbell interrupt (SPI 229 / INTID 261, piano-adsp-irq=1 default; K11 rank 4,
// the private evidence notes AUDIT.md §3.A). PianoAdsp.cpp's wait loop itself runs on the kernel's
// assert_wait/thread_block, so this suite drives AdspIpcc.h as it is — the handler (adspipcc::service) against a fake
// IPCC RECV_ID/RECV_CLEAR register, the wait's slice (adspipcc::sliceMs) and the miss verdict (adspipcc::verdict)
// through PianoIrq.h's MissGuard, the same objects PianoAdsp.cpp's gIpccIrq/gIrqLine/gIpccPort and waitEvents use.
// Its cases:
//   a doorbell that lands while the wait sleeps is cleared and the waiter woken at once (the handler's wake, not the
//     slice: the bound with the line live is 1 s, the ladder's steady slice would have been 20 ms / 200 ms dark);
//   piano-adsp-irq=0 keeps the polled path: no attach, the ladder slices, the thread's own drain takes the doorbell;
//   a foreign client's doorbell is cleared (the line deasserts) but wakes nobody;
//   more pending ids than one entry's 32 drain across a re-fired entry, none lost;
//   an entry with nothing to deassert is a stray; the storm model (SpiLine's guard) disables the line and the ladder
//     returns;
//   3 waits that ran out with doorbells waiting behind them declare the line dead (the misses), a delivery or a kick
//     resets the run; a quiet bound expiry is neither;
//   the verdict's truth table and the RECV_ID -> event bits mapping.
//   c++ -std=c++20 -Wall -Wextra -Werror -I .. -I ../../common adsp_irq_host.cpp -o /tmp/adsp_irq_host && /tmp/adsp_irq_host
#include "AdspIpcc.h"
#include <PianoIrq.h>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {

// The IPCC register's RECV_ID semantics: reads return the pending ids one at a time (RECV_CLEAR removes them), none
// (0xffffffff) when the DSP's doorbells are all taken. The fake queues arrivals with a time, so a test can land a
// doorbell "while the wait sleeps".
struct FakeReg {
    std::vector<std::pair<uint64_t, uint32_t>> pending;   // (arrival ms, id), arrival order
    uint64_t now = 0;
    uint32_t recvId()
    {
        for (const auto &p : pending)
            if (p.first <= now) return p.second;
        return adspipcc::kNone;
    }
    void clear(uint32_t id)
    {
        for (unsigned i = 0; i < pending.size(); ++i)
            if (pending[i].second == id && pending[i].first <= now) { pending.erase(pending.begin() + i); return; }
    }
};

// The Port of PianoAdsp.cpp's gIpccPort, over the fake register, with SpiLine's storm guard modelled: `stormLimit`
// strays inside the window trip it (the real line's 2000 in 100 ms; small here), after which live() is false.
struct FakePort {
    FakeReg *reg;
    unsigned stormLimit = 3;
    unsigned strays = 0;
    bool tripped = false;
    unsigned clears = 0, wakes = 0;
    uint32_t wokenBits = 0;
    bool live() const { return !tripped; }
    uint32_t recvId() { return reg->recvId(); }
    void clear(uint32_t id) { reg->clear(id); ++clears; }
    bool stray()
    {
        ++strays;
        if (strays >= stormLimit) tripped = true;
        return tripped;
    }
    void wake(uint32_t bits) { ++wakes; wokenBits |= bits; }
};

// The thread side of PianoAdsp.cpp's waitEvents, on the fake's clock: one round is the loop's top (the pending exchange,
// the polled drain) plus the verdict and the slice the next sleep would use. `attach` plays piano-adsp-irq and the
// attach's result: 0 keeps everything off (the polled path), 1 arms the handler.
struct Sim {
    FakeReg reg;
    FakePort port{&reg};
    adspipcc::Core core{};
    pianoirq::MissGuard guard = pianoirq::missGuard(adspipcc::kMissLimit);
    uint32_t pendingBits = 0;   // gPending
    uint32_t ladderMs = 20;     // gSliceMs steady / the dark or reply ladder's answer
    bool handlerFires = false;  // the GIC delivers pending doorbells while the line is live
    bool timedOut = false, armed = false;
    uint64_t taken = 0;

    void attach()
    {
        core.on = true;
        handlerFires = true;
    }
    void irqOff()
    {
        core.on = false;
        handlerFires = false;
    }
    void land(uint64_t atMs, uint32_t id) { reg.pending.push_back({atMs, id}); }
    // The handler entry (primary interrupt context): everything pending drains, the bits land in gPending (the Port's
    // wake is the fetch-or plus the wakeup; here the return value takes its place).
    void interrupt()
    {
        pendingBits |= adspipcc::service(port, core);
    }
    // One loop-top round of waitEvents at the virtual now. Returns the bits found (0 none).
    uint32_t round(bool sleepRanOut)
    {
        uint32_t bits = pendingBits;
        pendingBits = 0;
        const uint32_t polled = polledDrain();
        if (polled) bits |= polled;
        if (core.on && !port.live()) irqOff();   // the storm check
        if (core.on) {
            const bool handled = adspipcc::taken(core) != taken;
            switch (adspipcc::verdict(armed, timedOut = sleepRanOut, handled, polled != 0)) {
            case adspipcc::Verdict::miss:
                if (guard.miss()) irqOff();
                break;
            case adspipcc::Verdict::delivered: guard.delivered(); break;
            case adspipcc::Verdict::none: break;
            }
        }
        return bits;
    }
    // The thread's own drain (pollHardware), over the fake register.
    uint32_t polledDrain()
    {
        uint32_t bits = 0;
        for (unsigned n = 0; n < 32; ++n) {
            const uint32_t id = reg.recvId();
            if (id == adspipcc::kNone) break;
            reg.clear(id);
            bits |= adspipcc::bitsFor(id);
        }
        return bits;
    }
    // The slice the next sleep arms (the ladder answer passed in, as waitEvents computes it; `steady` is its
    // gSliceMs == kSteadySliceMs gate, so bring-up never switches).
    uint32_t nextSlice(uint32_t ladder, bool steady) const
    {
        const bool irq = core.on && port.live() && steady;
        return adspipcc::sliceMs(ladder, irq);
    }
    // Arms the sleep: a wake ends it at `wakeAtMs` (the handler fired there), else it runs out at the slice.
    // Returns the bits the round after the sleep finds and the ms the wait took.
    std::pair<uint32_t, uint64_t> sleep(uint32_t slice, uint64_t wakeAtMs)
    {
        armed = core.on && port.live();
        taken = adspipcc::taken(core);
        const uint64_t end = wakeAtMs < slice ? wakeAtMs : slice;
        reg.now += end;
        timedOut = wakeAtMs >= slice;
        if (!timedOut && handlerFires && reg.now >= wakeAtMs) interrupt();   // the GIC fires the line while we slept
        const uint32_t bits = round(timedOut);
        return {bits, end};
    }
};

constexpr uint32_t kGlink = adspipcc::id(adspipcc::kClientLpass, adspipcc::kSignalGlinkQmp);
constexpr uint32_t kSmp2p = adspipcc::id(adspipcc::kClientLpass, adspipcc::kSignalSmp2p);
constexpr uint32_t kAop = adspipcc::id(adspipcc::kClientAop, adspipcc::kSignalGlinkQmp);
constexpr uint32_t kForeign = adspipcc::id(1, 0);   // another client's doorbell (e.g. the modem's)

}  // namespace

int main()
{
    // The mapping: every client/signal pair, none for an unknown id and for the empty register.
    CHECK(adspipcc::bitsFor(kGlink) == adspipcc::kEvGlink);
    CHECK(adspipcc::bitsFor(kSmp2p) == adspipcc::kEvSmp2p);
    CHECK(adspipcc::bitsFor(kAop) == adspipcc::kEvAop);
    CHECK(adspipcc::bitsFor(kForeign) == 0 && adspipcc::bitsFor(adspipcc::kNone) == 0);
    CHECK(adspipcc::kSpi == pianoirq::kSpiIpcc && pianoirq::intid(adspipcc::kSpi) == 261);
    CHECK(adspipcc::kMissLimit == 3);

    // The verdict's truth table: the miss needs armed, a run-out wait, a silent handler and doorbells behind it;
    // everything else that found bits (a handler wake, a kick's reset) is a delivery; a quiet expiry is neither.
    using V = adspipcc::Verdict;
    CHECK(adspipcc::verdict(false, true, false, true) == V::none);     // not armed: the bring-up slice, nothing judged
    CHECK(adspipcc::verdict(true, true, false, true) == V::miss);      // the missed edge with the doorbell behind it
    CHECK(adspipcc::verdict(true, true, true, true) == V::delivered);  // the handler ran; the poll raced it
    CHECK(adspipcc::verdict(true, true, false, false) == V::none);     // a quiet bound expiry
    CHECK(adspipcc::verdict(true, true, true, false) == V::delivered); // woken late by the handler, poll found none
    CHECK(adspipcc::verdict(true, false, true, false) == V::delivered);  // the wake ended the wait
    CHECK(adspipcc::verdict(true, false, false, false) == V::none);    // a kick (kEvSend), nothing about the line

    // 1. A doorbell lands while the wait sleeps: the handler wakes the waiter at once (the bound is 1 s; the steady
    //    ladder slice would have been 20 ms) and the register is left empty.
    {
        Sim s;
        s.attach();
        CHECK(s.nextSlice(20, true) == adspipcc::kFallbackMs && s.nextSlice(200, true) == adspipcc::kFallbackMs);
        s.land(5, kGlink);   // the DSP's GLINK doorbell, 5 ms into the sleep
        const auto [bits, took] = s.sleep(s.nextSlice(20, true), 5);
        CHECK(bits == adspipcc::kEvGlink && took == 5);   // woken by the handler at 5, not by the 1000 ms bound
        CHECK(s.port.wakes == 1 && s.port.wokenBits == adspipcc::kEvGlink);
        CHECK(s.port.clears == 1 && s.reg.pending.empty());
        CHECK(adspipcc::taken(s.core) == 1 && adspipcc::entries(s.core) == 1);
        CHECK(!s.guard.dead);
    }
    // 2. piano-adsp-irq=0 (or a refused attach): no handler, the ladder stands, the thread's own drain takes the
    //    doorbell at the next slice.
    {
        Sim s;   // not attached
        CHECK(s.nextSlice(20, true) == 20 && s.nextSlice(200, true) == 200);   // the ladders, as without the switch
        s.land(5, kSmp2p);
        const auto [bits, took] = s.sleep(20, UINT64_MAX);   // nobody wakes the thread: the slice runs out
        CHECK(bits == adspipcc::kEvSmp2p && took == 20);     // the polled latency, exactly the old slice
        CHECK(s.port.wakes == 0 && adspipcc::taken(s.core) == 0 && adspipcc::entries(s.core) == 0);
        CHECK(s.port.strays == 0);
    }
    // 3. A foreign client's doorbell is cleared so the line deasserts, but wakes nobody and is no stray.
    {
        Sim s;
        s.attach();
        s.land(0, kForeign);
        s.interrupt();
        CHECK(s.reg.pending.empty() && s.port.wakes == 0 && s.port.wokenBits == 0);
        CHECK(adspipcc::taken(s.core) == 1 && s.port.strays == 0);   // real work: the line was deasserted
    }
    // 4. More pending doorbells than one entry's 32: the entry drains 32, the line is still asserted and re-fires, and
    //    the second entry takes the rest; none lost, one wake with all the bits.
    {
        Sim s;
        s.attach();
        for (unsigned i = 0; i < 40; ++i) s.land(0, i % 2 ? kGlink : kSmp2p);
        s.interrupt();
        CHECK(s.port.clears == 32 && !s.reg.pending.empty());   // the bound of one entry
        s.interrupt();                                          // the GIC's re-fire
        CHECK(s.port.clears == 40 && s.reg.pending.empty());
        CHECK(s.port.wakes >= 1 && (s.port.wokenBits & adspipcc::kEvGlink) && (s.port.wokenBits & adspipcc::kEvSmp2p));
        CHECK(adspipcc::taken(s.core) == 2 && s.port.strays == 0);
    }
    // 5. A storm of empty entries (nothing to deassert): the guard disables the line, the thread's loop-top storm check
    //    ends the interrupt and the ladder returns.
    {
        Sim s;
        s.attach();
        for (unsigned i = 0; i < 3; ++i) s.interrupt();   // every entry finds RECV_ID empty
        CHECK(s.port.tripped && s.port.strays == 3);      // the model's SpiLine disabled the line at the distributor
        CHECK(s.nextSlice(20, true) == 20);               // live() false: the ladder again
        s.round(false);                                   // the loop-top check
        CHECK(!s.core.on && !s.handlerFires);             // the interrupt is over, polled from now on
        CHECK(s.guard.total == 0);                        // a storm is not a miss
    }
    // 6. The misses: three waits that ran out with doorbells waiting behind them (the edge never came) declare the line
    //    dead; a delivery in between resets the run; a quiet expiry counts nothing.
    {
        Sim s;
        s.attach();
        s.land(1, kGlink);   // lands behind the sleep; no handler entry (the miss)
        const auto [bits1, took1] = s.sleep(s.nextSlice(20, true), UINT64_MAX);
        CHECK(bits1 == adspipcc::kEvGlink && took1 == adspipcc::kFallbackMs && s.guard.total == 1 && !s.guard.dead);
        s.land(1, kGlink);
        s.sleep(s.nextSlice(20, true), UINT64_MAX);
        CHECK(s.guard.total == 2 && !s.guard.dead);
        // A delivery resets: the handler fires for the next doorbell.
        s.land(1, kGlink);
        const auto [bits3, took3] = s.sleep(s.nextSlice(20, true), 2);
        CHECK(bits3 == adspipcc::kEvGlink && took3 == 2 && s.guard.run == 0);
        // Three more misses: the third in the new run ends it.
        s.land(1, kGlink);
        s.sleep(s.nextSlice(20, true), UINT64_MAX);
        s.land(1, kGlink);
        s.sleep(s.nextSlice(20, true), UINT64_MAX);
        s.land(1, kGlink);
        s.sleep(s.nextSlice(20, true), UINT64_MAX);
        CHECK(s.guard.dead);
        CHECK(!s.core.on && !s.handlerFires);   // irqOff: polled from now on, the doorbell the old way
        CHECK(s.nextSlice(20, true) == 20);
        s.land(1, kGlink);
        const auto [bitsEnd, tookEnd] = s.sleep(20, UINT64_MAX);
        CHECK(bitsEnd == adspipcc::kEvGlink && tookEnd == 20);
        // A kick found after a run-out wait (nothing behind it, no handler entry) is neither a miss nor a delivery.
        CHECK(s.guard.total == 5);
        s.pendingBits = adspipcc::kEvSmp2p;
        CHECK(s.round(true) == adspipcc::kEvSmp2p);
        CHECK(s.guard.total == 5);
    }
    // 7. bring-up never switches: waitEvents only lets the line bound a steady wait (its gSliceMs == kSteadySliceMs
    //    gate), so the bring-up slice (2 ms) stands whatever the line does.
    {
        Sim s;
        s.attach();
        CHECK(s.nextSlice(2, false) == 2);   // the bring-up wait, the line attached but not steady yet
        CHECK(s.nextSlice(2, true) == adspipcc::kFallbackMs);
        CHECK(adspipcc::sliceMs(2, true) == adspipcc::kFallbackMs && adspipcc::sliceMs(2, false) == 2);
    }

    if (failures) std::printf("adsp_irq_host (PianoAdsp IPCC SPI 229): %d check(s) FAILED\n", failures);
    else std::printf("adsp_irq_host (PianoAdsp IPCC SPI 229): all checks passed\n");
    return failures ? 1 : 0;
}
