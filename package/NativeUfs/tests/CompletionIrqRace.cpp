// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano: CompletionIrq.h's handler and wait policy with real threads: writers that issue commands on their own entries (the
// order of RootCommands.h's hostIssue: forget the announce, ring the doorbell, add the outstanding bit; then TransferPoll.h's poll
// with a wait between two polls), a device thread that completes them after a random delay, and an interrupt thread that runs the
// handler while (IS & IE) is not zero. A sleep ends only by the handler's announce or the timeout, as assert_wait + thread_block.
//   1. sound: with a line that always delivers, no waiter ever needs its timeout (the timeouts are longer than the 60 s
//      no-completion watchdog here, so a slow host's scheduler cannot turn a delivered interrupt into a timeout and a lost
//      wake-up still fails the watchdog) and every command completes;
//   2. negative control: the outstanding bit before the doorbell, the handler reading the doorbell first and waking an entry only
//      once per announce: commands not rung yet are announced and their real completion is not, and the test sees it as waiters
//      ending by their timeout (the first version of this change had the once-only wake and failed part 1);
//   3. the mode switched off and on (the live switch, a sleep) and a line that drops interrupts while commands run: every command
//      still completes.
// Built plain, with ASan/UBSan and with TSan (run-tests.sh).
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <random>
#include <thread>
#include <vector>
static constexpr uint32_t kUfsFatalStatus = 0x71880U;   // TransferPoll.h
#include "../CompletionIrq.h"

namespace {
constexpr unsigned kEntries = 8;

struct World {
  // The controller.
  std::atomic<uint32_t> doorbell {0}, status {0}, enable {0};
  std::atomic<uint32_t> ocs[kEntries];
  // The driver.
  volatile uint32_t outstanding = 0;
  uint32_t gen[kEntries] = {};
  UfsIrqCore irq = {};
  std::mutex modeLock;
  // Sleep and wake-up.
  std::mutex waitLock;
  std::condition_variable waitCv;
  // The device's queue.
  std::mutex deviceLock;
  std::condition_variable deviceCv;
  std::vector<unsigned> rung;
  std::atomic<bool> stop {false};
  // Test knobs.
  bool oldOrder = false;
  uint32_t timeoutScale = 1;          // a sleep's timeout is this many times the policy's
  std::atomic<bool> dropLine {false}; // the line does not reach the handler
  std::atomic<uint64_t> strays {0};
};

uint64_t nowNs ()
{
  return uint64_t (std::chrono::duration_cast<std::chrono::nanoseconds> (std::chrono::steady_clock::now ().time_since_epoch ()).count ());
}

struct Port {
  World &w;
  uint32_t status () { return w.status.load (); }
  void ack (uint32_t bits) { w.status.fetch_and (~bits); }
  uint32_t doorbell () { return w.doorbell.load (); }
  void enable (uint32_t ie) { w.enable.store (ie); }
  uint64_t now () { return nowNs (); }
  void completed (unsigned entry)
  {
    { std::lock_guard<std::mutex> hold (w.waitLock); __atomic_add_fetch (&w.gen[entry], 1, __ATOMIC_RELEASE); }
    w.waitCv.notify_all ();
  }
  void uicDone () {}   // no UIC command runs here (k11-ufs-irq: the UCCS announce has no waiter in this test)
  void aggrReset () {}   // no aggregation register here (ufs-iacr: the handler's per-batch reset call has nothing to write)
  bool stray () { ++w.strays; return false; }
  bool canBlock () { return true; }
  uint64_t spinTicks () { return 0; }
  uint64_t micros (uint64_t ticks) { return ticks / 1000; }
  void spin () { std::this_thread::yield (); }
  bool finished (unsigned entry) { return !(w.doorbell.load () & (1U << entry)) && w.ocs[entry].load () != 15; }
  bool block (unsigned entry, uint32_t seen, uint32_t us)
  {
    std::unique_lock<std::mutex> hold (w.waitLock);
    return w.waitCv.wait_for (hold, std::chrono::microseconds (uint64_t (us) * w.timeoutScale),
                              [&] { return __atomic_load_n (&w.gen[entry], __ATOMIC_ACQUIRE) != seen; });
  }
  // auto's lead nap (ticks are ns here); ended early by the entry's announce.
  void nap (unsigned entry, uint32_t seen, uint64_t ticks)
  {
    std::unique_lock<std::mutex> hold (w.waitLock);
    w.waitCv.wait_for (hold, std::chrono::nanoseconds (ticks), [&] { return __atomic_load_n (&w.gen[entry], __ATOMIC_ACQUIRE) != seen; });
  }
};

// The old handler order for the negative control: the doorbell register before the outstanding mask.
void serviceOldOrder (World &w)
{
  Port port {w};
  if (!(w.status.load () & 1)) return;
  port.ack (1);
  const uint32_t db = port.doorbell ();
  std::this_thread::yield ();
  // ... and a wake only for an entry not announced before.
  uint32_t done = __atomic_load_n (&w.outstanding, __ATOMIC_ACQUIRE) & ~db;
  done &= ~__atomic_fetch_or (&w.irq.notified, done, __ATOMIC_ACQ_REL);
  for (; done; done &= done - 1) port.completed (unsigned (__builtin_ctz (done)));
}

void deviceThread (World &w, unsigned seed)
{
  std::mt19937 random (seed);
  for (;;) {
    unsigned entry;
    {
      std::unique_lock<std::mutex> hold (w.deviceLock);
      w.deviceCv.wait (hold, [&] { return w.stop.load () || !w.rung.empty (); });
      if (w.rung.empty ()) return;
      const size_t pick = random () % w.rung.size ();   // any order
      entry = w.rung[pick];
      w.rung.erase (w.rung.begin () + long (pick));
    }
    for (unsigned spin = random () % 64; spin; --spin) std::this_thread::yield ();
    w.ocs[entry].store (0);
    w.doorbell.fetch_and (~(1U << entry));
    w.status.fetch_or (1);   // every entry carries the I bit
  }
}

void interruptThread (World &w)
{
  Port port {w};
  while (!w.stop.load ()) {
    if ((w.status.load () & w.enable.load ()) && !w.dropLine.load ()) {
      if (w.oldOrder) serviceOldOrder (w);
      else ufsIrqService (port, w.irq, &w.outstanding);
    } else {
      std::this_thread::yield ();
    }
  }
}

void writerThread (World &w, unsigned entry, unsigned commands, std::atomic<uint64_t> &completed)
{
  Port port {w};
  const uint32_t bit = 1U << entry;
  for (unsigned n = 0; n < commands; ++n) {
    // hostIssue
    w.ocs[entry].store (15);
    ufsIrqBeforeDoorbell (w.irq, bit);
    if (!ufsIrqOn (w.irq)) w.status.fetch_and (~1U);   // the polling path acknowledges by itself
    if (w.oldOrder) {
      __atomic_or_fetch (&w.outstanding, bit, __ATOMIC_RELEASE);
      std::this_thread::yield ();
      w.doorbell.fetch_or (bit);
    } else {
      w.doorbell.fetch_or (bit);
      __atomic_or_fetch (&w.outstanding, bit, __ATOMIC_RELEASE);
    }
    { std::lock_guard<std::mutex> hold (w.deviceLock); w.rung.push_back (entry); }
    w.deviceCv.notify_one ();
    // hostAwait / pollUfsTransfer
    const uint64_t started = port.now ();
    for (;;) {
      const uint32_t seen = __atomic_load_n (&w.gen[entry], __ATOMIC_ACQUIRE);
      if (!(w.doorbell.load () & bit) && w.ocs[entry].load () != 15) break;
      assert (port.now () - started < 60ULL * 1000000000ULL && "a command never completed");
      ufsIrqWait (port, w.irq, entry, seen, started);
    }
    __atomic_and_fetch (&w.outstanding, ~bit, __ATOMIC_RELEASE);
    ++completed;
  }
}

struct Result { uint64_t completed, timeouts, misses, wokeIrq, sleeps, counted; };

Result run (bool oldOrder, uint32_t timeoutScale, unsigned commands, bool disturb)
{
  World w;
  for (auto &o : w.ocs) o.store (0);
  w.oldOrder = oldOrder;
  w.timeoutScale = timeoutScale;
  w.irq.armed = w.irq.wanted = true;
  Port port {w};
  assert (ufsIrqApply (port, w.irq));
  std::atomic<uint64_t> completed {0};
  std::vector<std::thread> threads;
  threads.emplace_back (interruptThread, std::ref (w));
  for (unsigned d = 0; d < 3; ++d) threads.emplace_back (deviceThread, std::ref (w), 1000 + d);
  std::vector<std::thread> writers;
  for (unsigned e = 0; e < kEntries; ++e) writers.emplace_back (writerThread, std::ref (w), e, commands, std::ref (completed));
  std::thread disturber;
  std::atomic<bool> writersDone {false};
  if (disturb) {
    disturber = std::thread ([&] {
      std::mt19937 random (7);
      while (!writersDone.load ()) {
        switch (random () % 4) {
        case 0: {   // the live switch
          std::lock_guard<std::mutex> hold (w.modeLock);
          __atomic_store_n (&w.irq.wanted, !__atomic_load_n (&w.irq.wanted, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
          if (__atomic_load_n (&w.irq.wanted, __ATOMIC_ACQUIRE)) __atomic_store_n (&w.irq.lost, false, __ATOMIC_RELEASE);
          ufsIrqApply (port, w.irq);
          break;
        }
        case 1: {   // a sleep
          std::lock_guard<std::mutex> hold (w.modeLock);
          __atomic_store_n (&w.irq.quiesced, !__atomic_load_n (&w.irq.quiesced, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
          ufsIrqApply (port, w.irq);
          break;
        }
        case 2: w.dropLine.store (!w.dropLine.load ()); break;
        default: break;
        }
        std::this_thread::sleep_for (std::chrono::microseconds (200 + random () % 800));
      }
    });
  }
  for (auto &t : writers) t.join ();
  writersDone.store (true);
  if (disturber.joinable ()) disturber.join ();
  w.stop.store (true);
  w.deviceCv.notify_all ();
  for (auto &t : threads) t.join ();
  assert (w.doorbell.load () == 0 && w.outstanding == 0);
  const UfsIrqStats &s = w.irq.stats;
  return { completed.load (), s.wokeTimeout, s.misses, s.wokeIrq, s.sleeps, s.completions };
}
}

int main ()
{
  const unsigned commands = 4000;
  // 1. Sound: the 1..8 ms policy timeouts become 120..960 s, beyond the per-command 60 s watchdog below. On a loaded
  // runner a 2..16 s sleep can expire merely because the interrupt thread has not had a CPU yet; that is not a lost wake-up.
  const Result sound = run (false, 120000, commands, false);
  assert (sound.completed == uint64_t (kEntries) * commands);
  assert (sound.timeouts == 0 && sound.misses == 0);
  assert (sound.counted <= sound.completed);                      // never counted twice for one command
  assert (sound.sleeps > 0 && sound.wokeIrq == sound.sleeps);
  printf ("PASS: %llu commands on %u entries, 3 device threads, one interrupt thread: %llu sleeps, all ended by the handler's "
          "announce, 0 timeouts, %llu counted by the handler\n", (unsigned long long) sound.completed, kEntries, (unsigned long long) sound.sleeps,
          (unsigned long long) sound.counted);
  // 2. Negative control (policy timeouts as they are, 1..8 ms): the old order loses wake-ups.
  uint64_t lost = 0;
  for (unsigned attempt = 0; attempt < 20 && !lost; ++attempt) lost = run (true, 1, 400, false).timeouts;
  assert (lost > 0 && "the negative control did not detect the old order");
  printf ("PASS: negative control: the outstanding bit before the doorbell with the handler reading the doorbell first loses "
          "wake-ups (%llu waiters ended by their timeout)\n", (unsigned long long) lost);
  // 3. The switch, a sleep and a dropped line while commands run.
  const Result disturbed = run (false, 1, commands, true);
  assert (disturbed.completed == uint64_t (kEntries) * commands);
  printf ("PASS: the live switch, a sleep's mask and a line that drops interrupts, toggled while %llu commands run: all complete "
          "(%llu sleeps, %llu by the handler, %llu by timeout)\n", (unsigned long long) disturbed.completed,
          (unsigned long long) disturbed.sleeps, (unsigned long long) disturbed.wokeIrq, (unsigned long long) disturbed.timeouts);
  return 0;
}
