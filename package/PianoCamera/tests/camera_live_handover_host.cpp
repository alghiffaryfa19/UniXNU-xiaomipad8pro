// SPDX-License-Identifier: GPL-2.0-or-later
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread -fsanitize=thread -fno-sanitize-recover=all camera_live_handover_host.cpp -o /tmp/camera_live_handover_host && /tmp/camera_live_handover_host
// ABI 2 Start taking the one live pipeline over from another connection (CameraLiveArbiter.h, PianoCamera.cpp startLive and
// LiveStop). The admission, the handover's wait and the Stop callers' leave are production code; the service lock, its
// sleeps and wakeups on the live status, the camera worker and the provider's two stream readers are modeled. First as
// scripted interleavings (each sleep lets the other parties run until one of them wakes the sleeper; none left is the
// deadline), then with threads under ThreadSanitizer.
#include "../CameraLiveArbiter.h"
#include "../PianoCameraABI.h"

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

namespace {
using namespace pianocamera;

constexpr uint32_t kRear = kPianoCameraRear, kFront = kPianoCameraFront;
enum class Rc { success, busy, notOpen, timeout };

// The kext's state under gServeLock that Start, Stop, Wait, clientClose and the worker touch.
struct Live {
  LiveRing ring{};
  bool liveStop = false, requestPending = false, serving = true, suspended = false, unsafe = false;
  uint64_t token = 0;
  uint32_t sensor = 0;
  PianoCameraLiveStatus status{};
};

struct Conn {
  bool closed = false;
  uint64_t token = 0;
};

// ------------------------------------------------------------------------------------------------ scripted interleavings
struct Script {
  std::vector<std::function<void()>> events;
  size_t next = 0;
  bool woken = false;
  unsigned sleeps = 0, deadlines = 0;
  void wake() { woken = true; }
  bool sleep()
  {
    ++sleeps;
    woken = false;
    while (!woken && next < events.size()) events[next++]();
    if (!woken) ++deadlines;
    return woken;
  }
};

struct Kext {
  Live k;
  Script s;
  bool legacyLeave = false;   // the pre-handover LiveStop: --stopWaiters without a wakeup

  void cancel()   // cancelLiveLocked
  {
    k.liveStop = true;
    s.wake();
  }

  bool refused(const Conn &c) const   // startLive's arbitration line
  {
    return c.closed || c.token || k.requestPending || k.ring.busy() || !k.serving || k.suspended || k.unsafe;
  }

  Rc start(Conn &c, uint32_t sensor, bool *handedOver = nullptr)
  {
    const uint64_t seen = k.token;
    const auto gate = [&] {
      return LiveGate{c.closed, c.token != 0, k.requestPending, k.serving, k.suspended, k.unsafe, k.token != seen};
    };
    if (admitLive(gate(), k.ring) == LiveAdmit::handover) {
      if (handedOver) *handedOver = true;
      if (k.ring.active) cancel();
      awaitLiveIdle(k.ring, [&] { return s.sleep(); }, gate);
    }
    if (refused(c)) return Rc::busy;
    c.token = ++k.token;   // the ring allocation between the two checks is not modeled
    k.sensor = sensor;
    k.status = {};
    k.status.version = kPianoCameraLiveVersion;
    k.status.sensor = sensor;
    k.status.state = kPianoCameraStarting;
    k.ring.resetSlots();
    k.liveStop = false;
    k.ring.active = true;
    return Rc::success;
  }

  void streaming() { k.status.state = kPianoCameraStreaming; }

  // serveLive's end: the status, the latch, the ring released, everyone on the live status woken.
  void workerEnd(bool clean)
  {
    k.status.cleanOff = clean;
    k.status.state = clean ? kPianoCameraStopped : kPianoCameraFailed;
    if (!clean) k.unsafe = true;
    k.ring.active = false;
    s.wake();
  }

  // LiveStop in two halves around its sleep: the entry (token check, cancel, one more waiter) and the leave.
  Rc stopEnter(const Conn &c)
  {
    if (c.closed || !c.token || c.token != k.token) return Rc::notOpen;
    cancel();
    ++k.ring.stopWaiters;
    return Rc::success;
  }
  Rc stopLeave(PianoCameraLiveStatus *out)
  {
    if (legacyLeave) --k.ring.stopWaiters;
    else if (k.ring.leaveStop()) s.wake();
    if (k.ring.active) return Rc::timeout;
    *out = k.status;
    return Rc::success;
  }

  Rc wait(const Conn &c) const   // LiveWait's answer once its loop condition is read
  {
    return !c.closed && k.ring.active && !k.liveStop && c.token == k.token ? Rc::success : Rc::notOpen;
  }
};

void expectLive(const Kext &m, const Conn &owner, uint32_t sensor)
{
  assert(m.k.ring.active && !m.k.liveStop && m.k.token == owner.token && m.k.sensor == sensor);
  assert(m.k.status.state == kPianoCameraStarting && m.k.status.sensor == sensor);
}

// Chrome's switch: open the other camera while the first one streams; the provider's reader of the old stream sees its Wait
// end and stops it (its Stop sleeps until the worker is done), the new Start takes the pipeline without a deadline.
void testOverlappedSwitch(bool legacy)
{
  Kext m;
  m.legacyLeave = legacy;
  Conn a, b;
  assert(m.start(a, kRear) == Rc::success);
  m.streaming();
  assert(m.wait(a) == Rc::success);
  PianoCameraLiveStatus old{};
  Rc oldStop = Rc::busy;
  m.s.events = {
    [&] { assert(m.wait(a) == Rc::notOpen); assert(m.stopEnter(a) == Rc::success); },   // the reader's failure path
    [&] { assert(m.k.liveStop); m.workerEnd(true); },
    [&] { oldStop = m.stopLeave(&old); },
  };
  bool handedOver = false;
  assert(m.start(b, kFront, &handedOver) == Rc::success && handedOver);
  expectLive(m, b, kFront);
  assert(oldStop == Rc::success && old.sensor == kRear && old.state == kPianoCameraStopped && old.cleanOff);
  assert(m.k.ring.stopWaiters == 0 && m.s.next == m.s.events.size());
  // The pre-handover leave decremented without a wakeup: the new Start would sleep to its 4.5 s deadline.
  assert(m.s.deadlines == (legacy ? 1u : 0u));
  // A late Stop or Wait of the old connection cannot touch the new session.
  assert(m.stopEnter(a) == Rc::notOpen && m.wait(a) == Rc::notOpen && m.wait(b) == Rc::success && !m.k.liveStop);
}

// The worker finishes before the old reader's Stop arrives: the Start goes on at once; that Stop answers NotOpen.
void testWorkerBeforeStop()
{
  Kext m;
  Conn a, b;
  assert(m.start(a, kFront) == Rc::success);
  m.streaming();
  m.s.events = {[&] { m.workerEnd(true); }};
  assert(m.start(b, kRear) == Rc::success && m.s.deadlines == 0 && m.s.sleeps == 1);
  expectLive(m, b, kRear);
  assert(m.stopEnter(a) == Rc::notOpen && !m.k.liveStop);
}

// Cancelled while the old session was still starting (sensor bring-up): the same cancellation, the same handover.
void testHandoverWhileStarting()
{
  Kext m;
  Conn a, b;
  assert(m.start(a, kFront) == Rc::success && m.k.status.state == kPianoCameraStarting);
  m.s.events = {[&] { m.workerEnd(true); }};
  assert(m.start(b, kRear) == Rc::success);
  expectLive(m, b, kRear);
}

// An unclean old teardown latches the hardware unsafe: the Start is refused as soon as it sees that, without a deadline.
void testUncleanTeardown()
{
  Kext m;
  Conn a, b;
  assert(m.start(a, kRear) == Rc::success);
  m.streaming();
  PianoCameraLiveStatus old{};
  m.s.events = {
    [&] { assert(m.stopEnter(a) == Rc::success); },
    [&] { m.workerEnd(false); },
    [&] { assert(m.stopLeave(&old) == Rc::success && !old.cleanOff); },
  };
  assert(m.start(b, kFront) == Rc::busy && m.s.deadlines == 0 && m.k.unsafe);
  assert(!m.k.ring.active && b.token == 0);
}

// The old worker never finishes: Busy at the deadline, the old session still cancelled, nothing started.
void testOldWorkerHangs()
{
  Kext m;
  Conn a, b;
  assert(m.start(a, kRear) == Rc::success);
  m.streaming();
  assert(m.start(b, kFront) == Rc::busy && m.s.deadlines == 1);
  assert(m.k.ring.active && m.k.liveStop && m.k.token == a.token && b.token == 0);
}

// What a Start never preempts. Each case leaves the running session untouched and sleeps nowhere.
void testRefusals()
{
  enum Case { owned, capture, suspended, notServing, closed, unsafe };
  for (int which = owned; which <= unsafe; ++which) {
    Kext m;
    Conn a, b;
    assert(m.start(a, kRear) == Rc::success);
    m.streaming();
    Conn &starter = which == owned ? a : b;
    if (which == capture) m.k.requestPending = true;
    if (which == suspended) m.k.suspended = true;
    if (which == notServing) m.k.serving = false;
    if (which == closed) b.closed = true;
    if (which == unsafe) m.k.unsafe = true;
    bool handedOver = false;
    assert(m.start(starter, kFront, &handedOver) == Rc::busy && !handedOver);
    assert(m.k.ring.active && !m.k.liveStop && m.k.token == a.token && m.s.sleeps == 0);
  }
  // An idle pipeline starts at once.
  Kext m;
  Conn a;
  bool handedOver = false;
  assert(m.start(a, kFront, &handedOver) == Rc::success && !handedOver && m.s.sleeps == 0);
  // Only Stop callers still leaving (the worker done): nothing to cancel, wait for the last leave.
  Kext w;
  Conn x, y;
  assert(w.start(x, kRear) == Rc::success && w.stopEnter(x) == Rc::success);
  w.workerEnd(true);
  PianoCameraLiveStatus old{};
  w.s.events = {[&] { assert(w.stopLeave(&old) == Rc::success && old.cleanOff); }};
  assert(w.start(y, kFront, &handedOver) == Rc::success && handedOver && !w.s.deadlines);
  expectLive(w, y, kFront);
}

// Conditions that turn up while the Start waits.
void testChangesWhileWaiting()
{
  {  // Another Start took the pipeline between the worker's end and this Start's return to the lock: refused at once, and
     // the session that superseded it is not cancelled.
    Kext m;
    Conn a, b, c;
    assert(m.start(a, kRear) == Rc::success);
    m.streaming();
    m.s.events = {[&] {
      m.workerEnd(true);
      assert(!m.refused(c));   // c's own Start, run while b sleeps: it finds the ring free and publishes
      c.token = ++m.k.token;
      m.k.sensor = kFront;
      m.k.status = {};
      m.k.status.state = kPianoCameraStarting;
      m.k.status.sensor = kFront;
      m.k.liveStop = false;
      m.k.ring.active = true;
    }};
    assert(m.start(b, kFront) == Rc::busy && m.s.deadlines == 0);
    expectLive(m, c, kFront);
  }
  {  // System sleep begins (the kext cancels the live session and wakes the live status).
    Kext m;
    Conn a, b;
    assert(m.start(a, kRear) == Rc::success);
    m.streaming();
    m.s.events = {[&] {
      m.k.suspended = true;
      m.cancel();
    }};
    assert(m.start(b, kFront) == Rc::busy && m.s.deadlines == 0 && b.token == 0);
  }
  {  // The waiting connection is closed (clientClose does not wake it; the worker's end does).
    Kext m;
    Conn a, b;
    assert(m.start(a, kRear) == Rc::success);
    m.streaming();
    m.s.events = {[&] { b.closed = true; }, [&] { m.workerEnd(true); }};
    assert(m.start(b, kFront) == Rc::busy && m.s.deadlines == 0 && !m.k.ring.active);
  }
}

// Many switches in a row, both directions: one session at a time, each handover clean and without a deadline.
void testAlternation()
{
  Kext m;
  Conn owner;
  uint32_t sensor = kRear;
  assert(m.start(owner, sensor) == Rc::success);
  for (unsigned round = 0; round < 256; ++round) {
    m.streaming();
    Conn next;
    const uint32_t other = sensor == kRear ? kFront : kRear;
    PianoCameraLiveStatus old{};
    const bool stopFirst = round % 3 != 0;   // the old reader's Stop before or after the worker's end
    m.s = {};
    if (stopFirst)
      m.s.events = {[&] { assert(m.stopEnter(owner) == Rc::success); }, [&] { m.workerEnd(true); },
                    [&] { assert(m.stopLeave(&old) == Rc::success && old.cleanOff && old.sensor == sensor); }};
    else
      m.s.events = {[&] { m.workerEnd(true); }};
    assert(m.start(next, other) == Rc::success && m.s.deadlines == 0);
    if (!stopFirst) assert(m.stopEnter(owner) == Rc::notOpen);
    expectLive(m, next, other);
    owner = next;
    sensor = other;
  }
  assert(m.k.token == 257);
}

// ------------------------------------------------------------------------------------------------ threads
using Clock = std::chrono::steady_clock;

struct ThreadedKext {
  std::mutex lock;                 // gServeLock
  std::condition_variable status;  // the wait channel &gLiveStatus
  std::condition_variable request; // &gRequestPending (the worker's)
  Live k;
  bool quit = false;
  std::atomic<unsigned> handovers{0};

  void cancelLocked()
  {
    k.liveStop = true;
    status.notify_all();
  }

  Rc start(Conn &c, uint32_t sensor, std::chrono::milliseconds budget)
  {
    std::unique_lock<std::mutex> g(lock);
    const uint64_t seen = k.token;
    const auto gate = [&] {
      return LiveGate{c.closed, c.token != 0, k.requestPending, k.serving, k.suspended, k.unsafe, k.token != seen};
    };
    if (admitLive(gate(), k.ring) == LiveAdmit::handover) {
      ++handovers;
      if (k.ring.active) cancelLocked();
      const auto deadline = Clock::now() + budget;
      awaitLiveIdle(k.ring, [&] { return status.wait_until(g, deadline) == std::cv_status::no_timeout; }, gate);
    }
    if (c.closed || c.token || k.requestPending || k.ring.busy() || !k.serving || k.suspended || k.unsafe) return Rc::busy;
    c.token = ++k.token;
    k.sensor = sensor;
    k.status = {};
    k.status.version = kPianoCameraLiveVersion;
    k.status.sensor = sensor;
    k.status.state = kPianoCameraStarting;
    k.ring.resetSlots();
    k.liveStop = false;
    k.ring.active = true;
    request.notify_all();
    return Rc::success;
  }

  Rc stop(const Conn &c, PianoCameraLiveStatus *out)
  {
    std::unique_lock<std::mutex> g(lock);
    if (c.closed || !c.token || c.token != k.token) return Rc::notOpen;
    cancelLocked();
    const auto deadline = Clock::now() + std::chrono::milliseconds(4000);
    ++k.ring.stopWaiters;
    while (k.ring.active)
      if (status.wait_until(g, deadline) == std::cv_status::timeout) break;
    if (k.ring.leaveStop()) status.notify_all();
    if (k.ring.active) return Rc::timeout;
    *out = k.status;
    return Rc::success;
  }

  Rc wait(const Conn &c)
  {
    std::unique_lock<std::mutex> g(lock);
    const auto deadline = Clock::now() + std::chrono::milliseconds(250);
    while (!c.closed && k.ring.active && !k.liveStop && c.token == k.token) {
      if (k.status.produced) {   // a frame: the lease and release are not modeled
        k.status.produced = 0;
        return Rc::success;
      }
      if (status.wait_until(g, deadline) == std::cv_status::timeout) return Rc::timeout;
    }
    return Rc::notOpen;
  }

  void worker()
  {
    std::unique_lock<std::mutex> g(lock);
    for (;;) {
      request.wait(g, [&] { return quit || k.ring.active; });
      if (quit) return;
      // Bring-up, frames until cancelled, the ordered stop and power-down; the lock is dropped as in the kext.
      while (!k.liveStop) {
        g.unlock();
        std::this_thread::sleep_for(std::chrono::microseconds(300));
        g.lock();
        if (k.liveStop) break;
        k.status.state = kPianoCameraStreaming;
        ++k.status.produced;
        status.notify_all();
      }
      g.unlock();
      std::this_thread::sleep_for(std::chrono::microseconds(800));
      g.lock();
      k.status.cleanOff = true;
      k.status.state = kPianoCameraStopped;
      k.ring.active = false;
      status.notify_all();
    }
  }
};

// The provider's reader of one stream: Wait until it ends, then its own Stop (readLive's failure path).
void reader(ThreadedKext &kx, const Conn &c, Rc &stopRc, PianoCameraLiveStatus &old)
{
  for (;;) {
    const Rc rc = kx.wait(c);
    if (rc == Rc::notOpen) break;
  }
  stopRc = kx.stop(c, &old);
}

void testThreadedSwitches()
{
  ThreadedKext kx;
  std::thread worker([&] { kx.worker(); });
  Conn owner;
  uint32_t sensor = kRear;
  assert(kx.start(owner, sensor, std::chrono::milliseconds(4500)) == Rc::success);
  Rc stopRc = Rc::busy;
  PianoCameraLiveStatus old{};
  std::thread read([&, c = owner] { reader(kx, c, stopRc, old); });
  unsigned cleanStops = 0, staleStops = 0;
  auto slowest = Clock::duration::zero();
  for (unsigned round = 0; round < 200; ++round) {
    std::this_thread::sleep_for(std::chrono::microseconds(round % 7 * 200));   // the old stream runs a little
    Conn next;
    const uint32_t other = sensor == kRear ? kFront : kRear;
    const auto began = Clock::now();
    assert(kx.start(next, other, std::chrono::milliseconds(4500)) == Rc::success);
    slowest = std::max(slowest, Clock::now() - began);
    read.join();
    if (stopRc == Rc::success) {
      assert(old.sensor == sensor && old.cleanOff && old.state == kPianoCameraStopped);
      ++cleanStops;
    } else {
      assert(stopRc == Rc::notOpen);
      ++staleStops;
    }
    {
      std::lock_guard<std::mutex> g(kx.lock);
      assert(kx.k.ring.active && kx.k.token == next.token && kx.k.sensor == other && kx.k.ring.stopWaiters == 0);
    }
    owner = next;
    sensor = other;
    stopRc = Rc::busy;
    read = std::thread([&, c = owner] { reader(kx, c, stopRc, old); });
  }
  {  // The last session ends as a CMIO stop or a sleep ends it: cancelled, its reader's own Stop collects the status.
    std::lock_guard<std::mutex> g(kx.lock);
    kx.cancelLocked();
  }
  read.join();
  assert(stopRc == Rc::success && old.cleanOff);
  {
    std::lock_guard<std::mutex> g(kx.lock);
    kx.quit = true;
    kx.request.notify_all();
  }
  worker.join();
  assert(kx.handovers == 200 && cleanStops + staleStops == 200);
  // A lost wakeup shows as a Start that slept to its deadline.
  assert(slowest < std::chrono::milliseconds(1000));
  std::printf("threaded: 200 handovers, %u old Stops clean, %u stale (NotOpen), slowest Start %lld us\n", cleanStops,
              staleStops, (long long)std::chrono::duration_cast<std::chrono::microseconds>(slowest).count());
}
}  // namespace

int main()
{
  testOverlappedSwitch(false);
  testOverlappedSwitch(true);
  testWorkerBeforeStop();
  testHandoverWhileStarting();
  testUncleanTeardown();
  testOldWorkerHangs();
  testRefusals();
  testChangesWhileWaiting();
  testAlternation();
  testThreadedSwitches();
  std::printf("camera live handover: all passed\n");
  return 0;
}
