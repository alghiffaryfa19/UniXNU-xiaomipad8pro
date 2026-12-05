// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianorsc {

constexpr unsigned kActiveTcs = 3;
constexpr uint32_t kActiveMask = (1u << kActiveTcs) - 1;
enum class Handoff { ready, busy, unsafe };

// Called with the SPI masked and the DRV-2 owner lock held. The suspend
// producer only programs TCS 3..6 and leaves IRQ_ENABLE alone. Refuse any
// enabled non-active source, including the fast-path slot, without touching it.
template <class Io>
Handoff drain(Io &io)
{
  if (io.enable() & ~kActiveMask) return Handoff::unsafe;
  const Handoff reaped = io.reap();
  if (reaped != Handoff::ready) return reaped;

  // Every active requester holds the vote lock while waiting. After reap,
  // only idle, unprogrammed slots can have a stale completion to acknowledge.
  for (unsigned tcs = 0; tcs < kActiveTcs; ++tcs)
    if (!io.idle(tcs)) return Handoff::busy;
  const uint32_t pending = io.status() & kActiveMask;
  for (unsigned tcs = 0; tcs < kActiveTcs; ++tcs) {
    const uint32_t bit = 1u << tcs;
    if (pending & bit) io.ack(bit);
  }
  return (io.status() & kActiveMask) || !io.quiet() ? Handoff::unsafe : Handoff::ready;
}

template <class Io>
Handoff activate(Io &io)
{
  if (!io.tryTake()) return Handoff::busy;
  Handoff result = drain(io);
  if (result == Handoff::ready) {
    // Confirm unmasking with the vote lock still held. Park the SPI before
    // releasing it so a polling-only producer cannot consume the first arm.
    const bool enabled = io.inactive() && io.unmask();
    const bool parked = io.mask();
    if (!parked) io.quarantine();
    if (!enabled || !parked || !io.inactive() || !io.quiet() || !io.publish()) result = Handoff::unsafe;
  }
  io.release();
  return result;
}

template <class Io>
void verifyReclaim(Io &io, uint32_t completed)
{
  if ((io.status() & completed) || !io.quiet()) io.fallback();
}

template <class Io>
void deliver(Io &io, uint32_t expected)
{
  // One entry per arm. The waiter keeps the hardware completion and clears
  // it on reclaim. A foreign or unattributed level leaves the line masked.
  if (!io.mask()) {
    io.quarantine();
    io.fallback();
  } else if (expected && (io.status() & io.enable()) == expected) {
    io.delivered();
  } else {
    io.fallback();
  }
}

}  // namespace pianorsc
