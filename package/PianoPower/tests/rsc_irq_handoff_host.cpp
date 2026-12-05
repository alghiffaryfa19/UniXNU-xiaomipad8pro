// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../../PianoA830/board/PianoRscHandoff.h"
#include <cassert>
#include <cstdio>
#include <vector>

namespace {
using pianorsc::Handoff;

struct Rsc {
  uint32_t enabled = 7, done = 0, programmed = 0, expected = 0, retained = 0;
  bool registered = false, unmasked = false, locked = false, active = false, latched = false, forceLevel = false;
  bool completeOnTake = false, failMask = false, failAck = false, lowPriority = false, trySubmitDuringDrain = false;
  unsigned state = 0, entries = 0, wakes = 0, fallbacks = 0, reaped = 0, concurrentSubmits = 0;
  std::vector<uint32_t> clears;

  bool pending() const { return (enabled & done) || forceLevel || latched; }
  void dispatch()
  {
    while (unmasked && !lowPriority && pending()) {
      assert(++entries <= 2);
      active = true;
      latched = false;
      pianorsc::deliver(*this, expected);
      active = false;
    }
  }
  bool registerMasked()
  {
    assert(!registered && !unmasked);
    if (failMask) return false;
    registered = true;
    return true;
  }
  bool tryTake()
  {
    if (locked) return false;
    locked = true;
    if (completeOnTake) done |= retained;
    return true;
  }
  void release() { locked = false; }
  bool unmask()
  {
    assert(registered && locked && !active);
    unmasked = true;
    dispatch();
    // Model a CPU already in the callback before ISENABLER reads back.
    return unmasked;
  }
  bool publish()
  {
    if (state) return false;
    state = 1;
    return true;
  }
  bool mask()
  {
    if (failMask) return false;
    unmasked = false;
    return true;
  }
  void quarantine() { lowPriority = true; }
  bool inactive() const { return !active; }
  bool quiet()
  {
    if (trySubmitDuringDrain && tryTake()) {
      ++concurrentSubmits;
      release();
    }
    latched = false;
    return !(enabled & ~pianorsc::kActiveMask) && !pending();
  }
  uint32_t enable() const { return enabled; }
  uint32_t status() const { return done; }
  bool idle(unsigned tcs) const { return !(programmed & (1u << tcs)); }
  void ack(uint32_t bit)
  {
    assert(locked && !unmasked && bit && !(bit & (bit - 1)));
    clears.push_back(bit);
    if (!failAck) done &= ~bit;
  }
  Handoff reap()
  {
    if (!retained) return Handoff::ready;
    if (!(done & retained)) return Handoff::busy;
    ++reaped;
    programmed &= ~retained;
    ack(retained);
    retained = 0;
    return Handoff::ready;
  }
  void delivered() { ++wakes; }
  void fallback()
  {
    if (state == 2) return;
    state = 2;
    ++fallbacks;
  }

  Handoff attach()
  {
    if (!registered && !registerMasked()) {
      fallback();
      return Handoff::unsafe;
    }
    const auto result = pianorsc::activate(*this);
    if (result == Handoff::unsafe) fallback();
    return result;
  }
};

void assertedAttach()
{
  Rsc hw;
  hw.done = 5;
  hw.latched = true;
  hw.trySubmitDuringDrain = true;
  assert(hw.pending());
  assert(hw.attach() == Handoff::ready && hw.state == 1 && !hw.unmasked && !hw.pending());
  assert(hw.entries == 0 && hw.concurrentSubmits == 0 && !hw.locked);
  assert((hw.clears == std::vector<uint32_t>{1, 4}));
}

void lateRetained()
{
  Rsc hw;
  hw.retained = hw.programmed = 2;
  assert(hw.attach() == Handoff::busy && hw.registered && !hw.unmasked && !hw.locked && hw.clears.empty());
  hw.completeOnTake = true;
  assert(hw.attach() == Handoff::ready && hw.reaped == 1 && hw.entries == 0 && !hw.done && !hw.retained);
  assert((hw.clears == std::vector<uint32_t>{2}));
}

void concurrentOwner()
{
  Rsc hw;
  hw.locked = true;
  hw.done = 1;
  assert(hw.attach() == Handoff::busy && hw.registered && !hw.unmasked && !hw.entries && hw.done == 1);
  hw.release();
  assert(hw.attach() == Handoff::ready && !hw.unmasked && hw.done == 0);
}

void foreignSources()
{
  for (const uint32_t foreign : {8u, 32u, 128u, 1u << 31}) {
    Rsc hw;
    hw.done = foreign;
    hw.enabled |= foreign;
    assert(hw.attach() == Handoff::unsafe && hw.state == 2 && !hw.unmasked && hw.clears.empty() && hw.done == foreign);
  }
}

void failedReadbacks()
{
  Rsc maskFailure;
  maskFailure.failMask = true;
  assert(maskFailure.attach() == Handoff::unsafe && !maskFailure.registered && !maskFailure.entries);
  Rsc ackFailure;
  ackFailure.failAck = true;
  ackFailure.done = 4;
  assert(ackFailure.attach() == Handoff::unsafe && !ackFailure.unmasked && ackFailure.fallbacks == 1);
  assert((ackFailure.clears == std::vector<uint32_t>{4}));
  Rsc pendingFailure;
  pendingFailure.forceLevel = true;
  assert(pendingFailure.attach() == Handoff::unsafe && !pendingFailure.unmasked && pendingFailure.fallbacks == 1);
}

void pollingVoteAfterAttach()
{
  Rsc hw;
  assert(hw.attach() == Handoff::ready && hw.tryTake());
  hw.done = 1;  // Wi-Fi, Bluetooth and GPU votes can set a done bit while polling.
  hw.dispatch();
  assert(!hw.entries && hw.state == 1 && hw.done == 1);
  hw.ack(1);
  hw.release();
}

void oneDelivery()
{
  Rsc hw;
  assert(hw.attach() == Handoff::ready);
  assert(hw.tryTake());
  for (unsigned arm = 1; arm <= 2; ++arm) {
    hw.expected = 1;
    assert(hw.unmask());
    hw.done = 1;
    hw.dispatch();
    assert(!hw.unmasked && hw.done == 1 && hw.entries == arm && hw.wakes == arm);
    hw.ack(1);
    pianorsc::verifyReclaim(hw, 1);
    assert(hw.state == 1 && !hw.unmasked);
  }
  hw.release();
}

void reassertedLevel()
{
  Rsc hw;
  assert(hw.attach() == Handoff::ready && hw.tryTake());
  hw.expected = 2;
  assert(hw.unmask());
  hw.done = 2;
  hw.forceLevel = true;
  hw.dispatch();
  assert(!hw.unmasked && hw.entries == 1 && hw.wakes == 1 && hw.done == 2);
  hw.ack(2);
  pianorsc::verifyReclaim(hw, 2);
  assert(hw.state == 2 && hw.fallbacks == 1 && hw.pending());
  hw.dispatch();
  assert(hw.entries == 1);
  hw.release();
}

void foreignRuntimeLevel()
{
  Rsc hw;
  assert(hw.attach() == Handoff::ready && hw.tryTake());
  hw.expected = 1;
  assert(hw.unmask());
  hw.done = 2;
  hw.dispatch();
  assert(!hw.unmasked && hw.entries == 1 && !hw.wakes && hw.done == 2 && hw.fallbacks == 1 && hw.state == 2);
  hw.release();
}

void fallbackDuringUnmask()
{
  struct LateLevel : Rsc {
    bool unmask()
    {
      forceLevel = true;
      Rsc::unmask();
      return true;  // The worker got an enabled readback just before the callback.
    }
  } hw;
  assert(hw.registerMasked());
  assert(pianorsc::activate(hw) == Handoff::unsafe);
  assert(hw.state == 2 && hw.fallbacks == 1 && hw.entries == 1 && !hw.unmasked && !hw.locked);
}

void failedRuntimeMask()
{
  Rsc hw;
  assert(hw.attach() == Handoff::ready && hw.tryTake() && hw.unmask());
  hw.failMask = true;
  hw.forceLevel = true;
  hw.dispatch();
  assert(hw.entries == 1 && hw.lowPriority && hw.state == 2 && hw.fallbacks == 1);
}
}  // namespace

int main()
{
  assertedAttach();
  lateRetained();
  concurrentOwner();
  foreignSources();
  failedReadbacks();
  pollingVoteAfterAttach();
  oneDelivery();
  reassertedLevel();
  foreignRuntimeLevel();
  fallbackDuringUnmask();
  failedRuntimeMask();
  std::puts("PASS: 11 RSC handoff cases");
}
