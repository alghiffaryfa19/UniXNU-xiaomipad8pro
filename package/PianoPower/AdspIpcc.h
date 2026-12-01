// SPDX-License-Identifier: BSD-2-Clause-Patent
// AdspIpcc.h: the IPCC LPASS doorbell as an interrupt for PianoAdsp (SPI 229 / INTID 261, piano-adsp-irq=1 default).
// Written for UniXNU-piano. Linux's qcom_ipcc ISR (drivers/mailbox/qcom-ipcc.c, the RECV_ID/RECV_CLEAR drain) and
// qcom_glink_smem's interrupt consumer (drivers/rpmsg/qcom_glink_smem.c) were read as the specification of the hardware's
// behaviour only; nothing is taken from their code. The facts (clients, signals, event bits, sm8750.dtsi's mailbox@406000)
// and the decisions (the wait's slice with the line live, the miss verdict) are here; the GIC side is PianoIrq.h's SpiLine
// (storm guard) and MissGuard, owned by PianoAdsp.cpp, which also keeps the polled drain and every console line.
//
// The receive line is level high and asserted while RECV_ID holds a pending doorbell: the handler clears every pending id
// (at most 32 per entry, as the polled drain) and the line deasserts (Linux qcom_ipcc_mbox_rx). An entry that finds RECV_ID
// empty has nothing to deassert and is a stray (SpiLine's storm guard's input). The handler runs in primary interrupt
// context: no lock, no log, no trace line -- the [sens-trace1] doorbell records and the observation's recv/clear counters
// carry the handler's work, the trace lines stay on the polled path.
//
// The pure parts (the handler, the slice, the miss verdict) take a Port, so the host tests run this file as it is:
//   handler side  uint32_t recvId(); void clear(uint32_t id);   the RECV_ID / RECV_CLEAR registers
//                 bool stray();      an entry with nothing to deassert; true once the line has been disabled
//                 void wake(uint32_t bits);   mark the event bits and wake the DSP thread (interrupt context)
//   waiter side   bool lineLive(const Core &); uint64_t taken(const Core &);
#pragma once
#include <stdint.h>
#include <stddef.h>

namespace adspipcc {

constexpr uint32_t kSpi = 229;   // the receive doorbell's GIC SPI (INTID 261)
constexpr uint32_t kNone = 0xffffffffu;
constexpr uint32_t kClientAop = 0, kClientLpass = 3, kSignalGlinkQmp = 0, kSignalSmp2p = 2;
constexpr uint32_t id(uint32_t client, uint32_t signal) { return client << 16 | (signal & 0xffff); }
// The event bits of PianoAdsp's wait loop behind one doorbell (0: a doorbell for nobody here; the id is still cleared).
enum : uint32_t { kEvSmp2p = 1, kEvGlink = 2, kEvAop = 4 };
constexpr uint32_t bitsFor(uint32_t recvId)
{
    if (recvId == id(kClientLpass, kSignalSmp2p)) return kEvSmp2p;
    if (recvId == id(kClientLpass, kSignalGlinkQmp)) return kEvGlink;
    if (recvId == id(kClientAop, kSignalGlinkQmp)) return kEvAop;
    return 0;
}

// With the line live the wait's slice is only the bound that caps a missed edge: the handler wakes the thread at once, so
// the steady slice stands down to 1 s (bring-up keeps its 2 ms slice: gSliceMs is judged by the caller). Without the line
// (piano-adsp-irq=0, the attach refused, a storm or the misses below) the lit/dark/reply ladder stands as it was.
constexpr uint32_t kFallbackMs = 1000;
constexpr uint32_t sliceMs(uint32_t ladderMs, bool lineLive) { return lineLive ? kFallbackMs : ladderMs; }
// This many waits that ran out with doorbells waiting behind them (the handler never ran) declare the line dead: the
// caller disables it at the GIC and every wait returns to the ladder (PianoIrq.h's MissGuard carries the run).
constexpr uint32_t kMissLimit = 3;

struct Core {
    bool on;                    // attached and in force (the boot argument and the attach's result)
    uint32_t missRun;           // misses in a row; a delivery or a kick resets it
    volatile uint64_t entries;  // every handler entry
    volatile uint64_t taken;    // entries that cleared at least one doorbell
};
inline bool lineLive(const Core &c) { return c.on; }
inline uint64_t entries(const Core &c) { return __atomic_load_n(&c.entries, __ATOMIC_RELAXED); }
inline uint64_t taken(const Core &c) { return __atomic_load_n(&c.taken, __ATOMIC_ACQUIRE); }

enum class Verdict : uint8_t { none, miss, delivered };
// One wait's outcome for the miss guard, from the waiter's facts: the line was live while it slept (`armed`), the wait ran
// out to its bound (`timedOut`), the handler never ran meanwhile (`handled` false) and the poll behind the wait found
// doorbells (`polled`). A wait that timed out while the source was armed and its status pending is a miss; anything else
// that found bits is a delivery (a kick proves the thread wakes too and resets the run); a quiet bound expiry is neither.
inline Verdict verdict(bool armed, bool timedOut, bool handled, bool polled)
{
    if (!armed) return Verdict::none;
    if (timedOut && !handled && polled) return Verdict::miss;
    return handled || polled ? Verdict::delivered : Verdict::none;
}

// The handler (primary interrupt context: no lock, no log). Returns the event bits it marked; `wake` runs only for
// doorbells of ours -- a foreign client's doorbell is cleared (so the line deasserts) and left to the next slice.
template <class Port>
uint32_t service(Port &port, Core &core)
{
    __atomic_add_fetch(&core.entries, 1, __ATOMIC_RELAXED);
    if (!core.on) {   // the attach follows the enables and irqOff disabled the line at the GIC: cannot fire; a stray all the same
        port.stray();
        return 0;
    }
    uint32_t bits = 0;
    bool saw = false;
    for (unsigned n = 0; n < 32; ++n) {
        const uint32_t bell = port.recvId();
        if (bell == kNone) break;
        saw = true;
        port.clear(bell);
        bits |= bitsFor(bell);
    }
    if (!saw) {   // nothing to deassert: the storm guard's entries
        port.stray();
        return 0;
    }
    __atomic_add_fetch(&core.taken, 1, __ATOMIC_RELEASE);
    if (bits) port.wake(bits);
    return bits;
}

}  // namespace adspipcc
