// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of the K11 #6 vsync client table against the review 2026-12-02 F3 fix: teardown against dispatch. The model
// (vblank_client_model.h) mirrors DpuFlip.cpp — KernelHw::handler's dispatch loop, vblankFunction's (dis)arm, the IRQ gate —
// and runs the racing threads the kernel runs: a handler thread dispatching into a client's source while another thread
// unregisters the client, removes the source from the work loop and releases it. Proved: no use-after-free (ASan poisons the
// freed source: any trigger into it would abort this binary) and no dispatch into a torn-down source (the lateDispatches
// counter stays zero with the gate; the pre-fix ungated shape makes the same race visible). With the review 2026-12-02
// P1 #4 fix also proved: an arm without a gate (the IOSimpleLockAlloc failed) is refused and publishes nothing, and the
// handler's dispatch has no ungated fallback left.
#include "vblank_client_model.h"
#include "../PianoDpuFlipClient.h"   // the real TOP INTR vsync bits (kPianoDpuVsyncIntf0, kPianoDpuVsyncIntf1)

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace vblankmodel;

static unsigned checks = 0;
static int failures = 0;
#define CHECK(x)                                                              \
  do {                                                                        \
    ++checks;                                                                 \
    if (!(x)) {                                                               \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                \
      ++failures;                                                             \
    }                                                                         \
  } while (0)

static bool waitFor(const std::atomic<bool> &flag, bool value, unsigned ms)
{
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (flag.load() != value && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
  return flag.load() == value;
}

// The table's whole life without concurrency: arm publishes a whole entry, the dispatch triggers it, the disarm takes the
// client out and a later dispatch finds nothing to trigger.
static void testArmDispatchDisarm()
{
  Client table[kClients];
  Gate gate;
  FakeSource *panel = new FakeSource();
  FakeSource *dp = new FakeSource();
  CHECK(armEntry(table, panel, kPianoDpuVsyncIntf1, &gate) && clientBits(table) == kPianoDpuVsyncIntf1);
  CHECK(armEntry(table, dp, kPianoDpuVsyncIntf0, &gate) && clientBits(table) == (kPianoDpuVsyncIntf1 | kPianoDpuVsyncIntf0));
  FakeSource *extra = new FakeSource();
  CHECK(!armEntry(table, extra, 1, &gate));   // both slots hold: no resources, nothing published
  extra->release();
  fireClients(table, kPianoDpuVsyncIntf0, &gate);
  CHECK(dp->fired == 1 && panel->fired == 0);            // only the DP head's bit is in the interrupt's bits
  fireClients(table, kPianoDpuVsyncIntf1 | kPianoDpuVsyncIntf0, &gate);
  CHECK(panel->fired == 1 && dp->fired == 2);
  disarmEntry(table, panel, &gate);
  CHECK(clientBits(table) == kPianoDpuVsyncIntf0 && panel->tornDown);
  fireClients(table, kPianoDpuVsyncIntf1 | kPianoDpuVsyncIntf0, &gate);
  CHECK(panel->fired == 1);                              // the disarmed client is not triggered
  CHECK(gStats.lateDispatches == 0);
  disarmEntry(table, nullptr, &gate);                    // disarm all (PianoDpuVblank's null source)
  CHECK(clientBits(table) == 0 && dp->tornDown);
  fireClients(table, kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1, &gate);
  CHECK(dp->fired == 3);                                 // the still-armed DP head took the extra trigger; the disarmed one not
  panel->removeEventSource();
  dp->removeEventSource();
  panel->release();                                      // OSSafeReleaseNULL: ASan poisons it; no dispatch may follow
  dp->release();
}

// The drain, deterministically: the handler holds the gate and is inside interruptOccurred for the client's source; the
// unregister cannot clear the entry (and so cannot let the release proceed) until that trigger has finished.
static void testDrainDuringDispatch()
{
  Client table[kClients];
  Gate gate;
  FakeSource *source = new FakeSource();
  source->spinInside = true;
  CHECK(armEntry(table, source, kPianoDpuVsyncIntf1, &gate));

  std::atomic<bool> armedSpin{false}, disarmDone{false}, disarmStarted{false};
  std::atomic<unsigned> firedAfterDrain{0};   // read before the release: the freed source may not be read after it
  std::thread handler([&] {
    fireClients(table, kPianoDpuVsyncIntf1, &gate);   // holds the gate; spins inside the trigger
    armedSpin = true;
  });
  std::thread owner([&] {
    while (!source->dispatching) std::this_thread::yield();   // the rendezvous: the handler holds the gate inside the trigger
    disarmStarted = true;
    disarmEntry(table, source, &gate);                    // the drain: waits for the trigger to return
    disarmDone = true;
    firedAfterDrain = source->fired.load();
    source->disable();
    source->removeEventSource();
    source->release();                                    // after the drain: no dispatch is in flight
  });
  CHECK(waitFor(source->dispatching, true, 2000));        // the handler is inside the gate and the trigger
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(waitFor(disarmStarted, true, 2000));
  CHECK(!disarmDone);                                     // the disarm is blocked behind the gate
  source->go = true;                                      // let the trigger finish
  CHECK(waitFor(armedSpin, true, 2000) && waitFor(disarmDone, true, 2000));
  CHECK(firedAfterDrain == 1);                            // the in-flight trigger completed
  CHECK(clientBits(table) == 0);                          // and only then the entry went
  handler.join();
  owner.join();
  CHECK(gStats.lateDispatches == 0);                      // nothing was triggered into a torn-down source
}

// The pre-fix shape, made visible: the handler loaded the pointer with nothing guarding its lifetime, the unregister
// tore the source down while the trigger was still pending, and the trigger landed on the torn-down source. No gate, no
// delete while the load is outstanding (ASan would abort on the use-after-free the pre-fix code allowed).
static void testUngatedRace()
{
  Client table[kClients];
  Gate gate;   // unused here: this is the shape without the F3 gate
  FakeSource *source = new FakeSource();
  source->spinInside = true;
  CHECK(armEntry(table, source, kPianoDpuVsyncIntf1, &gate));   // published the same way; the race is the dispatch side

  std::atomic<bool> loaded{false}, done{false};
  std::thread handler([&] {
    FakeSource *s = __atomic_load_n(&table[0].source, __ATOMIC_ACQUIRE);   // the pre-fix load, ungated
    loaded = true;
    while (!source->go) std::this_thread::yield();                          // torn down while the trigger is pending
    s->interruptOccurred();                                                 // into the source the owner has torn down
    done = true;
  });
  CHECK(waitFor(loaded, true, 2000));
  table[0].source = nullptr;                                                // the pre-fix disarm: no gate to wait on
  __atomic_store_n(&table[0].bits, 0u, __ATOMIC_RELEASE);
  source->disable();
  source->removeEventSource();
  source->tornDown = true;                                                  // released here would be the use-after-free
  source->go = true;
  CHECK(waitFor(done, true, 2000) && source->fired == 1);
  CHECK(gStats.lateDispatches == 1);                    // the trigger landed after the teardown: the race, unfixed
  handler.join();
  source->release();                                    // safe only now the pending trigger has landed
  gStats.lateDispatches = 0;
  (void)gate;
}

// The stress: handler threads dispatching on both bits while an owner churns arm/disarm/remove/release cycles, ASan over
// every freed source. No use-after-free (the binary runs to the end) and no dispatch into a torn-down source.
static void testStress()
{
  Client table[kClients];
  Gate gate;
  std::atomic<bool> stop{false}, churnDone{false};
  std::atomic<unsigned> cycles{0};
  auto churner = [&] {
    for (unsigned cycle = 0; cycle < 4000 && !stop; ++cycle) {
      FakeSource *source = new FakeSource();
      source->addEventSource();
      if (armEntry(table, source, kPianoDpuVsyncIntf1, &gate)) {
        for (unsigned n = 0; n < 50; ++n) std::this_thread::yield();
        disarmEntry(table, source, &gate);
      } else {
        stop = true;   // the table is wedged: something is wrong
        break;
      }
      source->disable();
      source->removeEventSource();
      source->release();   // the drain above guarantees no handler is inside this source's trigger
      ++cycles;
    }
    churnDone = true;
  };
  std::thread owner(churner);   // one client at a time: an arm refused for a held slot is the table wedged
  auto dispatch = [&] {
    while (!stop)
      for (unsigned i = 0; i < 64; ++i) fireClients(table, kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1, &gate);
  };
  std::thread handlers[3] = {std::thread(dispatch), std::thread(dispatch), std::thread(dispatch)};
  CHECK(waitFor(churnDone, true, 60000));
  stop = true;
  for (auto &t : handlers) t.join();
  owner.join();
  CHECK(cycles == 4000);
  CHECK(gStats.lateDispatches == 0);
  CHECK(clientBits(table) == 0);   // every client went with its cycle
}

// The alloc failure, fail-closed (Codex review 2026-12-02 P1 #4): vblankFunction's IOSimpleLockAlloc returned nullptr, the
// arm is refused (kIOReturnNoResources in the kernel) and publishes nothing, so the handler — which lost its ungated
// fallback with the same fix — dispatches into nothing, and the owner's disarm and release cannot race any dispatch.
static void testAllocFailClosed()
{
  Client table[kClients];
  FakeSource *source = new FakeSource();
  source->addEventSource();
  CHECK(!armEntry(table, source, kPianoDpuVsyncIntf1, nullptr));   // no gate: the arm is refused
  CHECK(clientBits(table) == 0 && !table[0].source && !table[1].source);
  fireClients(table, kPianoDpuVsyncIntf1, nullptr);                // the handler's shape on this boot: no gate, no dispatch
  CHECK(source->fired == 0 && !source->pending);
  disarmEntry(table, source, nullptr);                             // the disarm still runs: the table is empty, nothing to drain
  CHECK(clientBits(table) == 0 && !source->tornDown);              // the never-published source was never in it
  source->disable();
  source->removeEventSource();
  source->release();                                               // no dispatch can follow: ASan would poison any trigger
  CHECK(gStats.lateDispatches == 0);
}

int main()
{
  testArmDispatchDisarm();
  testAllocFailClosed();
  testDrainDuringDispatch();
  testUngatedRace();
  testStress();
  if (failures) {
    std::printf("PianoDpu vblank client host tests: %u checks, %u failures\n", checks, failures);
    return 1;
  }
  std::printf("PianoDpu vblank client host tests: %u checks, 0 failures\n", checks);
  return 0;
}
