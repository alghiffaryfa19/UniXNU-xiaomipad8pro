// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of the NativeGopDisplay vsync teardown against the review 2026-12-02 F3 fix: the stop_hardware_gated sequence
// (disarm at PianoDpu, disable, remove from the work loop) and the release in stop(), raced by the DPU's primary handler
// still dispatching the client. The model (PianoDpu/tests/vblank_client_model.h) runs the kernel's shape: the handler thread
// holds the gate across the load of the client entry and the trigger; the (dis)arm's drain is disarmEntry; the work-loop
// thread is the family's command gate, running the teardown the way NativeGopDisplay.cpp does. Proved: the action never runs
// after the source leaves the work loop, no dispatch lands on a torn-down source, and the release has no trigger in flight
// (ASan: a dispatch into the freed source would abort this binary).
#include "../../PianoDpu/tests/vblank_client_model.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"

#include <atomic>
#include <chrono>
#include <cstdio>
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

// The stop_hardware_gated sequence, on the work loop, as NativeGopDisplay.cpp does it: the disarm (the drain through the
// gate), the disable, the removal — then the release in stop() once the loop cannot reach the source any more.
static void teardownSequence(Client *table, FakeSource *source, Gate *gate)
{
  disarmEntry(table, source, gate);   // vblankArm(false): PianoDpu's gate, waits for any dispatch in flight
  source->disable();                  // fVblankIrq->disable(): an already signalled source gets no action
  source->removeEventSource();        // getWorkLoop()->removeEventSource()
}

// The race, one deterministic pass: the handler is inside the gate triggering this source while the work loop stops the
// hardware; the disarm cannot return until the trigger has finished, the removal freezes the tick, and the release follows.
static void testStopDuringDispatch()
{
  Client table[kClients];
  Gate gate;
  FakeSource *source = new FakeSource();
  source->spinInside = true;
  source->addEventSource();
  CHECK(armEntry(table, source, kPianoDpuVsyncIntf1, &gate));

  std::atomic<bool> stop{false}, tornFreezeObserved{false};
  std::atomic<unsigned> actionsAtRemoval{0}, actionsAfter{0};   // read before the release: the freed source may not be read after
  std::thread handler([&] {
    while (!stop) fireClients(table, kPianoDpuVsyncIntf1, &gate);   // SPI 83 keeps firing through the stop
  });
  std::thread workLoop([&] {   // the family's command gate on the display's work loop
    // drain the queue for a while (ticks run), then stop the hardware as stop_hardware_gated does
    for (unsigned n = 0; n < 32; ++n) source->checkForWork();
    while (!source->dispatching) std::this_thread::yield();   // the rendezvous: the handler holds the gate inside the trigger
    teardownSequence(table, source, &gate);   // the disarm waits behind the handler's gate section
    actionsAtRemoval = source->actions.load();
    // the loop keeps turning: the removed source is never checked again
    for (unsigned n = 0; n < 32; ++n) CHECK(!source->checkForWork());
    actionsAfter = source->actions.load();
    tornFreezeObserved = true;
    source->release();   // stop()'s OSSafeReleaseNULL: no trigger in flight after the drain
  });
  CHECK(waitFor(source->dispatching, true, 2000));
  source->go = true;                                    // let the in-flight trigger complete
  CHECK(waitFor(tornFreezeObserved, true, 5000));       // the drain went, the removal froze the tick, the release followed
  CHECK(actionsAfter == actionsAtRemoval);              // no tick after the source left the work loop
  CHECK(gStats.lateActions == 0 && gStats.lateDispatches == 0);
  stop = true;
  workLoop.join();
  handler.join();   // the handler keeps dispatching on the now-empty table until the stop
}

// The stress: the handler hammers the dispatch while the work loop churns start/stop cycles with a fresh source each time,
// ASan over every released source.
static void testStress()
{
  Client table[kClients];
  Gate gate;
  std::atomic<bool> stop{false}, churnDone{false};
  std::atomic<unsigned> cycles{0};
  std::thread handler([&] {
    while (!stop)
      for (unsigned i = 0; i < 64; ++i) fireClients(table, kPianoDpuVsyncIntf0 | kPianoDpuVsyncIntf1, &gate);
  });
  std::thread workLoop([&] {
    for (unsigned cycle = 0; cycle < 1500 && !stop; ++cycle) {
      FakeSource *source = new FakeSource();
      source->addEventSource();
      if (!armEntry(table, source, kPianoDpuVsyncIntf1, &gate)) {
        stop = true;   // the table is wedged: something is wrong
        break;
      }
      for (unsigned n = 0; n < 20; ++n) source->checkForWork();
      const unsigned beforeRemoval = source->actions;
      teardownSequence(table, source, &gate);
      for (unsigned n = 0; n < 8; ++n) {
        CHECK(!source->checkForWork());   // removed: the loop does not reach it
        CHECK(source->actions == beforeRemoval);
      }
      source->release();   // stop()'s release, after the disarm drained any in-flight dispatch
      ++cycles;
    }
    churnDone = true;
  });
  CHECK(waitFor(churnDone, true, 60000));
  stop = true;
  handler.join();
  workLoop.join();
  CHECK(cycles == 1500);
  CHECK(gStats.lateDispatches == 0 && gStats.lateActions == 0);
  CHECK(clientBits(table) == 0);
}

int main()
{
  testStopDuringDispatch();
  testStress();
  if (failures) {
    std::printf("NativeGopDisplay vblank teardown host tests: %u checks, %u failures\n", checks, failures);
    return 1;
  }
  std::printf("NativeGopDisplay vblank teardown host tests: %u checks, 0 failures\n", checks);
  return 0;
}
