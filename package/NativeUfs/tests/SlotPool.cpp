// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano 2026-11-29 (ufs-slots): the production slot pool of RootCommands.h with 32 slots (31 data slots and the panic's) and
// real threads: every data slot in use at once, no taker ever spins (a taker without a slot sleeps on the pool lock), the waiters
// served in arrival order, the live limit (lowering retires held slots when they come back, raising hands slots to the oldest
// waiters), the reserve that an opportunistic take (a split's extra lane) leaves for the others, with its negative control, and no
// starvation of a blocking taker by a stream of opportunistic ones.
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#include "../RootDiagnostics.h"
#include "../RootTransportLayout.h"
#include "../TransferPoll.h"

namespace {
using namespace std::chrono_literals;
[[noreturn]] void fail (const char *what) { printf ("FAIL SlotPool: %s\n", what); exit (1); }
#define CHECK(x) do { if (!(x)) fail (#x); } while (0)

// RootCommands.h's port: a mutex and a condition variable for the pool lock; no MMIO is reached by the pool's own calls.
using IOReturn = uint32_t;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = 1, kIOReturnBusy = 2, kIOReturnIOError = 3, kIOReturnTimeout = 4,
                   kIOReturnNotReady = 5, kIOReturnError = 6;
constexpr int THREAD_UNINT = 0;
constexpr unsigned kMicrosecondScale = 1;
using IOLock = std::mutex;
IOLock poolLock;
std::condition_variable_any poolChanged;
std::atomic<uint64_t> sleeps { 0 };
struct {
  uint8_t *virt;
  uint64_t phys;
  UfsAtomicField<bool, true> ready, poisoned;
  uintptr_t hc;
} gHost;
UfsRootDiagnostics gRootDiagnostic;
alignas (4096) uint8_t scratch[4096];
std::atomic<uint64_t> clockTicks { 0 };

void IOLockLock (IOLock *lock) { lock->lock (); }
void IOLockUnlock (IOLock *lock) { lock->unlock (); }
bool IOLockTryLock (IOLock *lock) { return lock->try_lock (); }
void IOLockSleep (IOLock *lock, void *, int)
{
  ++sleeps;
  if (poolChanged.wait_for (*lock, 20s) == std::cv_status::timeout) fail ("a taker slept 20 s: a lost wakeup");
}
void IOLockWakeup (IOLock *, void *, bool) { poolChanged.notify_all (); }
uint64_t mach_absolute_time () { return ++clockTicks; }
void clock_interval_to_deadline (uint32_t interval, unsigned scale, uint64_t *deadline) { *deadline = mach_absolute_time () + uint64_t (interval) * scale; }
void IODelay (unsigned) { fail ("IODelay: nothing in the pool's path may spin"); }
bool hostInterruptMode () { return false; }
bool hostIrqIssue (uint32_t) { return false; }
unsigned hostCompletionCount (unsigned) { return 0; }
void hostWaitCompletion (unsigned, unsigned, uint64_t, uint32_t, uint64_t *) {}
void hostWaitBegin () {}
void hostWaitEnd (uint32_t, uint64_t, uint64_t) {}
uint64_t hostPerfNow () { return 0; }
void hostPerfSpan (unsigned, uint64_t, uint64_t) {}
void hostPerfDepth (int) {}
IOReturn recordTransport (IOReturn result, uint32_t) { return result; }
uint64_t hostDmaAddress (const void *) { return 0; }
void cacheCivac (const void *, size_t) {}
void cacheInvalidate (const void *, size_t) {}
uint32_t read32 (uintptr_t, unsigned) { return 0; }
void hostWrite (unsigned, uint32_t) {}
// RootQueue.h owns this in the kernel and in the full-model harnesses; this pool-only harness has no aggregation (and
// hostIrqIssue is false, so RootCommands.h's I-bit rule never consults it).
bool gUfsIacrActive = false;
}  // namespace

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wunused-function"
#include "../RootCommands.h"
#pragma clang diagnostic pop

namespace {
void pool (unsigned slots, unsigned reserve)
{
  for (unsigned s = 0; s < kSlots; ++s) hostSlotGeometry (s, scratch, s, scratch, 0, scratch, 0);
  gSlotWaitHead = gSlotWaitTail = nullptr;
  gSlotsBusy = gSlotsPeak = 0;
  gSlotWaits = 0;
  gSlotTakeStats = UfsSlotTakeStats {};
  gHostHeld = false;
  hostSlotsInit (slots, &poolLock);
  gSlotReserve = reserve;
}
// Slots held, exactly: gSlotTaken (gSlotsBusy lags while a slot is handed to a waiter that has not resumed yet).
unsigned held () { std::lock_guard<std::mutex> hold (poolLock); return unsigned (__builtin_popcount (gSlotTaken)); }
// Slots held above the limit (retired, not yet back).
unsigned retiredHeld () { std::lock_guard<std::mutex> hold (poolLock); return unsigned (__builtin_popcount (gSlotTaken & ~gSlotEnabled)); }

// 1. 48 threads against 31 data slots: every one in use at once, never more than the limit, nobody lost, the panic slot untouched.
void everySlot ()
{
  pool (kSlots, 4);
  CHECK (gSlotLimit == 31 && __builtin_popcount (gSlotPool) == 31 && !(gSlotPool & (1U << 31)));
  std::atomic<unsigned> inUse { 0 }, most { 0 };
  std::atomic<uint32_t> owners { 0 };
  std::vector<std::thread> threads;
  for (unsigned id = 0; id < 48; ++id)
    threads.emplace_back ([&, id] {
      std::mt19937 rng (id);
      for (unsigned k = 0; k < 1500; ++k) {
        bool pooled = false;
        const UfsSlot slot = hostSlotTake (&pooled);
        CHECK (pooled && slot.index < 31);
        CHECK (!(owners.fetch_or (1U << slot.index) & (1U << slot.index)));   // nobody else holds it
        const unsigned now = ++inUse;
        unsigned seen = most.load ();
        while (now > seen && !most.compare_exchange_weak (seen, now)) {}
        CHECK (now <= 31);
        if (rng () % 2 == 0) std::this_thread::sleep_for (std::chrono::microseconds (20 + rng () % 80));
        else std::this_thread::yield ();
        --inUse;
        owners.fetch_and (~(1U << slot.index));
        hostSlotGive (slot, pooled);
      }
    });
  for (auto &t : threads) t.join ();
  // gSlotsPeak is the pool's own count; `most` (a taker's view after its take returned) only bounds it from below.
  if (!(most <= 31 && gSlotsPeak == 31)) printf ("  most %u peak %u waits %llu\n", most.load (), gSlotsPeak, (unsigned long long) gSlotWaits);
  CHECK (most <= 31 && gSlotsPeak == 31 && !gSlotsBusy && !gSlotTaken && gSlotFree == gSlotPool && !gSlotWaitHead);
  CHECK (gSlotTakeStats.takes == 48 * 1500 && gSlotWaits > 0 && gSlotTakeStats.inflight[9] > 0);
  uint64_t sum = 0;
  for (uint64_t n : gSlotTakeStats.inflight) sum += n;
  CHECK (sum == gSlotTakeStats.takes);
  printf ("  31 data slots: %u held at most by 48 threads, %llu takes, %llu slept for a slot (never a spin), %llu takes at 29-31 held\n",
          most.load (), (unsigned long long) gSlotTakeStats.takes, (unsigned long long) gSlotWaits,
          (unsigned long long) gSlotTakeStats.inflight[9]);
}

// 2. Arrival order and the limit, single-threaded with hand-made waiters (as RootCommands.cpp does): the oldest waiter gets the next
// slot; a lowered limit retires a held slot when it comes back; a raised one hands the slots let in to the oldest waiters.
void orderAndLimit ()
{
  pool (kSlots, 0);
  std::vector<UfsSlot> mine;
  for (unsigned k = 0; k < 31; ++k) { bool pooled; mine.push_back (hostSlotTake (&pooled)); CHECK (pooled); }
  CHECK (!gSlotFree && gSlotsBusy == 31);
  UfsSlotWaiter third { nullptr, -1, false, false }, second { &third, -1, false, false }, first { &second, -1, false, false };
  gSlotWaitHead = &first; gSlotWaitTail = &third;
  hostSlotGive (mine[30], true);
  CHECK (first.slot == 30 && second.slot < 0 && third.slot < 0 && gSlotWaitHead == &second);
  ++gSlotsBusy;                                     // the first waiter resumed in hostSlotTake
  // Lower the limit to 8: slots 8..29 are held; they are retired as they come back, not handed to the waiters.
  CHECK (hostSlotLimitSet (8) == 8 && gSlotEnabled == 0xffU && !gSlotFree);
  hostSlotGive (mine[20], true);
  CHECK (second.slot < 0 && !(gSlotTaken & (1U << 20)) && !(gSlotFree & (1U << 20)));
  hostSlotGive (mine[3], true);
  CHECK (second.slot == 3 && third.slot < 0);      // an enabled slot goes to the oldest waiter
  ++gSlotsBusy;
  // Raise it to 31 again: the free slot 20 (retired, not held) goes straight to the last waiter.
  CHECK (hostSlotLimitSet (31) == 31 && third.slot == 20 && !gSlotWaitHead && !gSlotWaitTail);
  ++gSlotsBusy;
  CHECK (hostSlotLimitSet (0) == 1 && hostSlotLimitSet (99) == 31);   // clamped to 1..the pool
  // Give everything back: the pool is whole.
  for (unsigned k = 0; k < 31; ++k) if (k != 3 && k != 20) hostSlotGive (mine[k], true);
  hostSlotGive (ufsSlot (3), true);
  hostSlotGive (ufsSlot (20), true);
  CHECK (!gSlotsBusy && !gSlotTaken && gSlotFree == gSlotPool);
  printf ("  arrival order: the oldest waiter first; limit 31 -> 8: held slots retired on return; 8 -> 31: handed to the waiters\n");
}

// 3. The live limit under load: after lowering it, the slots held fall to it once the retired ones are back, and stay there.
void liveLimit ()
{
  pool (kSlots, 4);
  std::atomic<bool> stop { false };
  std::atomic<unsigned> limitNow { 31 }, over { 0 };
  std::atomic<uint64_t> epoch { 0 };   // odd while the controller changes the limit and waits for the retired slots
  std::vector<std::thread> threads;
  for (unsigned id = 0; id < 40; ++id)
    threads.emplace_back ([&, id] {
      std::mt19937 rng (id + 100);
      while (!stop) {
        bool pooled;
        const UfsSlot slot = hostSlotTake (&pooled);
        const uint64_t e1 = epoch;
        uint32_t taken, enabled;
        unsigned lim;
        { std::lock_guard<std::mutex> hold (poolLock); taken = gSlotTaken; enabled = gSlotEnabled; lim = gSlotLimit; }
        const unsigned now = unsigned (__builtin_popcount (taken)), limit = limitNow;
        if (!(e1 & 1) && e1 == epoch && now > limit) {
          if (++over < 4) printf ("  over: held %u limit %u (pool %u) taken %08x enabled %08x\n", now, limit, lim, taken, enabled);
        }
        if (rng () % 3 == 0) std::this_thread::sleep_for (std::chrono::microseconds (rng () % 30)); else std::this_thread::yield ();
        hostSlotGive (slot, pooled);
      }
    });
  for (unsigned round = 0; round < 40; ++round) {
    const unsigned limits[5] = { 31, 8, 1, 16, 24 };
    const unsigned limit = limits[round % 5];
    ++epoch;
    limitNow = limit;
    hostSlotLimitSet (limit);
    const auto deadline = std::chrono::steady_clock::now () + 5s;
    // Settled once every slot above the new limit is back (a lower count alone is not: the limit's own slots may still fill up).
    while (retiredHeld ()) { CHECK (std::chrono::steady_clock::now () < deadline); std::this_thread::sleep_for (50us); }
    ++epoch;
    std::this_thread::sleep_for (3ms);
  }
  stop = true;
  for (auto &t : threads) t.join ();
  hostSlotLimitSet (31);
  if (!(!over && !gSlotsBusy && !gSlotTaken && gSlotFree == gSlotPool))
    printf ("  over %u busy %u taken %08x free %08x pool %08x\n", over.load (), gSlotsBusy, gSlotTaken, gSlotFree, gSlotPool);
  CHECK (!over && !gSlotsBusy && !gSlotTaken && gSlotFree == gSlotPool);
  printf ("  live limit 31/8/1/16/24 under 40 threads: never above the limit once the slots above it were back\n");
}

// 4. The reserve: a request's extra lanes (opportunistic takes) stop while at most `reserve` slots are free, so four 4 KiB reads find
// a slot at once; the negative control (reserve 0) lets the lanes take all 31 and a read must sleep.
void reserve ()
{
  for (const unsigned keep : { 4U, 0U }) {
    pool (kSlots, keep);
    std::vector<UfsSlot> lanes;
    UfsSlot slot;
    while (hostSlotTryTake (&slot, true)) lanes.push_back (slot);
    CHECK (lanes.size () == 31 - keep && gSlotTakeStats.spareRefused == (keep ? 1U : 0U));
    auto waitsNow = [] { std::lock_guard<std::mutex> hold (poolLock); return gSlotWaits; };
    const uint64_t waitsBefore = waitsNow ();
    std::atomic<unsigned> served { 0 };
    std::vector<std::thread> reads;
    for (unsigned k = 0; k < 4; ++k)
      reads.emplace_back ([&] { bool pooled; const UfsSlot s = hostSlotTake (&pooled); ++served; std::this_thread::sleep_for (2ms); hostSlotGive (s, pooled); });
    std::this_thread::sleep_for (20ms);
    if (keep) CHECK (served == 4 && waitsNow () == waitsBefore);          // nobody slept for a slot
    else CHECK (served == 0 && waitsNow () == waitsBefore + 4);           // all four asleep behind the lanes
    for (auto &l : lanes) hostSlotGive (l, true);
    for (auto &t : reads) t.join ();
    CHECK (served == 4 && !gSlotsBusy && gSlotFree == gSlotPool);
    // An ordinary take ignores the reserve; an opportunistic one never passes a queued waiter.
    if (keep) {
      std::vector<UfsSlot> all;
      for (unsigned k = 0; k < 31; ++k) { bool pooled; all.push_back (hostSlotTake (&pooled)); }
      CHECK (!gSlotFree && !hostSlotTryTake (&slot, false));
      for (auto &s : all) hostSlotGive (s, true);
    }
  }
  printf ("  reserve 4: 27 lanes, four 4 KiB reads served at once; reserve 0 (control): 31 lanes, the reads slept until lanes ended\n");
}

// 5. No starvation: a thread starting and ending opportunistic commands as fast as it can never keeps blocking takers waiting: a
// try-take never passes a queued waiter.
void starvation ()
{
  pool (kSlots, 0);
  std::vector<UfsSlot> held31;
  for (unsigned k = 0; k < 24; ++k) { bool pooled; held31.push_back (hostSlotTake (&pooled)); }   // a busy pool: 7 slots left
  std::atomic<bool> stop { false };
  std::atomic<uint64_t> spares { 0 };
  std::thread greedy ([&] {
    std::vector<UfsSlot> mine;
    while (!stop) {
      UfsSlot s;
      while (hostSlotTryTake (&s, true)) { mine.push_back (s); ++spares; }
      if (!mine.empty ()) { hostSlotGive (mine.back (), true); mine.pop_back (); }
    }
    for (auto &s : mine) hostSlotGive (s, true);
  });
  std::vector<std::thread> takers;
  std::atomic<unsigned> done { 0 };
  for (unsigned id = 0; id < 8; ++id)
    takers.emplace_back ([&] {
      for (unsigned k = 0; k < 500; ++k) { bool pooled; const UfsSlot s = hostSlotTake (&pooled); std::this_thread::yield (); hostSlotGive (s, pooled); }
      ++done;
    });
  const auto deadline = std::chrono::steady_clock::now () + 30s;
  while (done < 8) { CHECK (std::chrono::steady_clock::now () < deadline); std::this_thread::sleep_for (1ms); }
  stop = true;
  greedy.join ();
  for (auto &t : takers) t.join ();
  for (auto &s : held31) hostSlotGive (s, true);
  CHECK (!gSlotsBusy && gSlotFree == gSlotPool && spares > 0);
  printf ("  no starvation: 8 x 500 blocking takes completed against %llu opportunistic takes on a busy pool\n",
          (unsigned long long) spares.load ());
}
}  // namespace

int main ()
{
  everySlot ();
  orderAndLimit ();
  liveLimit ();
  reserve ();
  starvation ();
  printf ("SlotPool: 31 data slots, sleeping takers in arrival order, live limit, lane reserve and its control, no starvation: ok\n");
  return 0;
}
