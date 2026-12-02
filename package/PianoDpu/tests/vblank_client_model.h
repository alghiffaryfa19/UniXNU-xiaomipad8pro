// SPDX-License-Identifier: GPL-2.0-or-later
// A host model of K11 #6's vsync client table and the review 2026-12-02 F3 gate, for the teardown-vs-dispatch tests
// (PianoDpu/tests/dpu_vblank_client_host.cpp, NativeGopDisplay/tests/gop_vblank_teardown_host.cpp). The table layout and the
// critical-section shapes are taken from DpuFlip.cpp: KernelHw::handler's dispatch loop over gVblankClients, vblankFunction's
// arm/disarm branches and the gate order (the handler holds the gate across the load of an entry and the trigger, the
// (dis)arm holds it across the table mutation, the owner's teardown — NativeGopDisplay's stop_hardware_gated sequence — runs
// after the disarm returns). IOKit stand-ins the host can run:
//   FakeSource — a provider-less IOInterruptEventSource (PianoIrq.h's workLoopSource): interruptOccurred() is the handler's
//     trigger, disable()/removeEventSource() the work-loop calls, release() is OSSafeReleaseNULL's delete, which ASan
//     poisons: a dispatch into a freed source is caught as a use-after-free;
//   Gate — the IOSimpleLock with interrupts off (PianoWifi80211.h's pattern): a short, never-slept-in section; the mutex
//     models the spin, the "interrupts" on the host are the dispatching threads.
#pragma once
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>

namespace vblankmodel {

// The invariants the tests assert: a trigger that lands after the owner disarmed the client, and an action the work loop ran
// after the source left it. With the gate both stay zero; without it (the pre-fix shape) they are the race made visible.
struct Stats {
  std::atomic<unsigned> lateDispatches{0};
  std::atomic<unsigned> lateActions{0};
};
inline Stats gStats;   // the tests keep their own CHECK counters; the model only counts the invariants here

// The provider-less source the client keeps alive: its action is the tick (NativeGopDisplay's vblankIrqFired / the leash).
struct FakeSource {
  std::atomic<unsigned> fired{0};     // the handler's interruptOccurred calls
  std::atomic<unsigned> actions{0};   // the work loop ran the action
  std::atomic<bool> onLoop{false};    // in the work loop (addEventSource)
  std::atomic<bool> disabled{false};  // IOEventSource::disable
  std::atomic<bool> tornDown{false};  // the owner disarmed it and took it off the loop
  std::atomic<bool> pending{false};   // signalWorkLoop's queue for the work-loop thread
  // The long-dispatch rendezvous (the drain test): interruptOccurred holds the gate and spins until `go` is given.
  std::atomic<bool> dispatching{false};
  bool spinInside = false;
  std::atomic<bool> go{false};

  void addEventSource() { onLoop = true; }
  void disable() { disabled = true; }
  void removeEventSource() { onLoop = false; }   // the loop never reaches this source again
  void release() { delete this; }                // OSSafeReleaseNULL: ASan poisons the freed object

  // IOInterruptEventSource::interruptOccurred, called from the primary handler with the gate held (or, pre-fix, ungated).
  void interruptOccurred()
  {
    dispatching = true;
    while (spinInside && !go) std::this_thread::yield();
    ++fired;
    if (tornDown) ++gStats.lateDispatches;
    if (onLoop && !disabled) pending = true;   // signalWorkLoop
    dispatching = false;
  }

  // The work-loop thread's iteration of a source still on the loop (checkForWork).
  bool checkForWork()
  {
    if (!onLoop) return false;   // removed: the loop does not check this source any more
    if (pending && !disabled) {
      pending = false;
      ++actions;
      if (tornDown) ++gStats.lateActions;
      return true;
    }
    return false;
  }
};

// The entry of DpuFlip.cpp's VblankClient: the source first (a bit enabled before it fires into nothing), the bits next.
struct Client {
  FakeSource *volatile source = nullptr;
  volatile uint32_t bits = 0;
};
constexpr unsigned kClients = 2;   // the panel's INTF1 and the DP head's INTF0 can be armed at once

// The gate: the F3 IOSimpleLock with the local interrupts off (a short section, never slept in).
struct Gate {
  std::mutex m;
};

uint32_t clientBits(Client *table)
{
  uint32_t m = 0;
  for (unsigned i = 0; i < kClients; ++i) m |= __atomic_load_n(&table[i].bits, __ATOMIC_ACQUIRE);
  return m;
}

// vblankFunction's arm branch: publish a whole entry, source then bits, under the gate. Fail-closed (Codex review
// 2026-12-02 P1 #4): gate == nullptr — the kernel's IOSimpleLockAlloc failed — refuses the arm and publishes nothing.
bool armEntry(Client *table, FakeSource *source, uint32_t bits, Gate *gate)
{
  if (!gate) return false;
  gate->m.lock();
  int slot = -1;
  for (unsigned i = 0; i < kClients && slot < 0; ++i)
    if (!table[i].source && !table[i].bits) slot = int(i);
  if (slot >= 0) {
    table[slot].source = source;
    __atomic_store_n(&table[slot].bits, bits, __ATOMIC_RELEASE);
  }
  gate->m.unlock();
  return slot >= 0;
}

// vblankFunction's disarm branch, the drain: it waits on the gate (the handler holds it across its trigger) before clearing
// the entry and marking the source torn down; by the time this returns the handler cannot reach `source` any more. Without
// a gate the kernel still runs the loop (fail-closed arms keep the table empty, so there is nothing to wait for).
void disarmEntry(Client *table, FakeSource *source, Gate *gate)
{
  if (gate) gate->m.lock();
  for (unsigned i = 0; i < kClients; ++i)
    if (!source || table[i].source == source) {
      FakeSource *c = table[i].source;   // the entry this call takes out: marked as the owner is tearing it down
      table[i].source = nullptr;
      __atomic_store_n(&table[i].bits, 0u, __ATOMIC_RELEASE);
      if (c) c->tornDown = true;         // under the gate: after any dispatch into it has finished
    }
  if (gate) gate->m.unlock();
}

// KernelHw::handler's dispatch under the gate: the load of an entry and the trigger of its source together, so no (dis)arm
// tears a source down under this and it returns before a disarm can proceed. gate == nullptr (the alloc failed): nothing is
// dispatched — the ungated fallback is gone with the fail-closed arm.
void fireClients(Client *table, uint32_t bits, Gate *gate)
{
  if (!gate) return;
  gate->m.lock();
  for (unsigned i = 0; i < kClients; ++i)
    if (FakeSource *s = __atomic_load_n(&table[i].source, __ATOMIC_ACQUIRE))
      if (__atomic_load_n(&table[i].bits, __ATOMIC_ACQUIRE) & bits) s->interruptOccurred();
  gate->m.unlock();
}

// The same loop without the gate: the pre-fix shape, a pointer load whose lifetime nothing guards.
void fireClientsUngated(Client *table, uint32_t bits)
{
  for (unsigned i = 0; i < kClients; ++i)
    if (FakeSource *s = __atomic_load_n(&table[i].source, __ATOMIC_ACQUIRE))
      if (__atomic_load_n(&table[i].bits, __ATOMIC_ACQUIRE) & bits) s->interruptOccurred();
}

}  // namespace vblankmodel
