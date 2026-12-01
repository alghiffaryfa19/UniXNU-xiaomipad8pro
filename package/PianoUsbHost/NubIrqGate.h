// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang. The nub's interrupt gate: enabled / in-flight / quiescing, free of kernel types so a host test runs it.
//
// Two different drains, deliberately:
//   - unregisterDrain(): what IOKit's unregisterInterrupt needs. Apple's family registers, unregisters and registers interrupt source 0
//     again during AppleUSBXHCI::start() and recovery. Mask the line and keep
//     the source disabled until a new handler is published.
//   - teardownDrain(): appleDown()'s one-way latch, cleared by reopen().
#pragma once
#include <stdint.h>

namespace pianousbhost {

enum class AppleDownResult : uint8_t { stopped, drainUnconfirmed, terminationUnconfirmed };

// Terminate waits for the subtree to finalize. The independent interrupt poll can still
// deliver command completions during that wait in v2. If termination is still
// pending, keep servicing it with the controller and DMA pinned.
template <class Drain, class Terminate>
AppleDownResult appleDownOrder(bool v2, Drain drain, Terminate terminate)
{
  if (!v2 && !drain()) return AppleDownResult::drainUnconfirmed;
  if (!terminate(v2 ? 2000u : 5000u)) return AppleDownResult::terminationUnconfirmed;
  if (v2 && !drain()) return AppleDownResult::drainUnconfirmed;
  return AppleDownResult::stopped;
}

struct NubIrqGate {
  uint32_t inFlight = 0;
  bool enabled() const { return (__atomic_load_n(&state_, __ATOMIC_SEQ_CST) & kMode) == kEnabled; }
  bool quiescing() const { return (__atomic_load_n(&state_, __ATOMIC_SEQ_CST) & kTeardown) != 0; }

  // The caller's handler call is bracketed by enter()/leave(); it runs only when enter() returns true.
  bool enter()
  {
    __atomic_add_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST);
    return enabled();
  }
  void leave() { __atomic_sub_fetch(&inFlight, 1u, __ATOMIC_SEQ_CST); }

  // true = enabled; false = refused (a teardown is in progress). The enable counter is the caller's.
  template <class Unmask> bool enable(Unmask unmask)
  {
    uint32_t state = __atomic_load_n(&state_, __ATOMIC_SEQ_CST);
    if (state & (kUnregistered | kTeardown)) return false;
    if (!__atomic_compare_exchange_n(&state_, &state, state | kEnabled, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) return false;
    if (enabled()) unmask();
    return true;
  }
  template <class Mask> void disable(Mask mask)
  {
    __atomic_fetch_and(&state_, ~kEnabled, __ATOMIC_SEQ_CST);
    mask();
  }

  // Block work-loop re-enable while waiting for in-flight calls and
  // until the next registration. A timeout also leaves the source blocked.
  template <class Mask, class Now, class Sleep> bool unregisterDrain(Mask mask, Now nowMs, Sleep sleepMs, uint64_t timeoutMs = 1000)
  {
    __atomic_fetch_or(&state_, kUnregistered, __ATOMIC_SEQ_CST);
    return drain(mask, nowMs, sleepMs, timeoutMs);
  }
  void registered()
  {
    // Advance the generation so an old enable cannot succeed across registration.
    __atomic_fetch_add(&state_, kNextRegistration, __ATOMIC_SEQ_CST);
    __atomic_fetch_and(&state_, ~(kUnregistered | kEnabled), __ATOMIC_SEQ_CST);
  }
  // appleDown(): latch, then drain.
  template <class Mask, class Now, class Sleep> bool teardownDrain(Mask mask, Now nowMs, Sleep sleepMs, uint64_t timeoutMs = 1000)
  {
    __atomic_fetch_or(&state_, kTeardown, __ATOMIC_SEQ_CST);
    return drain(mask, nowMs, sleepMs, timeoutMs);
  }
  void reopen() { __atomic_fetch_and(&state_, ~kTeardown, __ATOMIC_SEQ_CST); }

 private:
  static constexpr uint32_t kEnabled = 1, kUnregistered = 2, kTeardown = 4, kMode = 7, kNextRegistration = 8;
  uint32_t state_ = 0;

  template <class Mask, class Now, class Sleep> bool drain(Mask mask, Now nowMs, Sleep sleepMs, uint64_t timeoutMs)
  {
    disable(mask);
    const uint64_t end = nowMs() + timeoutMs;
    while (__atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) && nowMs() < end) sleepMs();
    return __atomic_load_n(&inFlight, __ATOMIC_SEQ_CST) == 0;
  }
};

}  // namespace pianousbhost
