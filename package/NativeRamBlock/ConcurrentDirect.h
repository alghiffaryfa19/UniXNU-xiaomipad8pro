// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "DirectDisk.h"

// Adapted from RamBlock 525abe5's caller-thread servicing, stage pool, range exclusion and separate commit.
// Env supplies the disk gate and its sleep/wakeup, plus a separate bitmap publication mutex.
// UniXNU-piano 2026-11-29 (ufs-slots): up to kMaxDepth stages (data-store-depth=N; kDepth, 8, stays the default), of which `open`
// admit requests now (the glue lowers it while NativeUfs polls for completions, and machdep.piano_data_depth sets it live), and the
// top `reserve` of the open stages only take small requests (one stage at most), so a stream of large requests can never hold every
// stage while a 4 KiB read waits. Admission stays first come, first served among the requests that can run: a waiter runs when no
// older waiter that conflicts with it, or that has a free stage of its own class, is ahead of it. With reserve 0 that is the order
// of before. kMaxDepth is 31: the stage masks are 32-bit and the UFS pool has 31 data slots.
struct DirectAdmission {
  static constexpr unsigned kDepth = 8;
  static constexpr unsigned kMaxDepth = 31;
  enum : int { kOffline = -1, kSerial = -2, kNoStage = -3 };

  struct Request {
    uint64_t first, last;
    bool write, exclusive;
    bool small = false;   // fits one stage: may take a reserved stage
    Request *next = nullptr;
    Request(uint64_t offset, uint64_t length, bool out, bool force = false)
      : first(offset / persist::kBlock), last((offset + length - 1) / persist::kBlock), write(out), exclusive(force) {}
    bool conflicts(const Request &other) const {
      return exclusive || other.exclusive || ((write || other.write) && first <= other.last && other.first <= last);
    }
  };

  unsigned depth = 0, inflight = 0, peak = 0, waiting = 0, quarantined = 0;
  unsigned open = 0, reserve = 0;   // stages admitting now (<= depth); of those, the top ones kept for small requests
  unsigned queued = 0;
  uint64_t waits = 0;
  // small requests that slept in admission (each counted once: what the reserve is there to prevent); requests served by a reserved stage
  uint64_t smallWaits = 0, reservedTakes = 0;
  // Requests activated in concurrent mode and the sum of the in-flight count each one saw (itself included):
  // depthSum / admits over an interval is the mean Data depth of that workload.
  uint64_t admits = 0, depthSum = 0;
  bool online = false, parallel = false, held = false, fenced = false;

  void configure(unsigned count, bool startParallel) {
    depth = count;
    open = count;
    online = true;
    parallel = startParallel;
  }
  // With the gate. `n` stages admit (1..depth); a lower count leaves the requests already active on higher stages alone. The
  // reserve is kept below the open count, so at least one stage takes large requests.
  void setOpen(unsigned n, unsigned keep) {
    open = n < 1 ? 1 : n > depth ? depth : n;
    reserve = keep < open ? keep : open - 1;
  }
  unsigned openMask() const { return open >= 32 ? 0xffffffffU : (1U << open) - 1; }
  // The stages a request may take: every open stage for a small one, the open stages below the reserve for the others.
  unsigned largeMask() const {
    const unsigned all = openMask();
    return !reserve || open - reserve >= 32 ? all : all & ((1U << (open - reserve)) - 1);
  }
  unsigned reservedMask() const { return openMask() & ~largeMask(); }
  unsigned stagesFor(const Request &request) const { return request.small ? openMask() : largeMask(); }
  // A small request takes a free reserved stage first, so it leaves the others to the large ones.
  int pickSlot(const Request &request) const {
    if (request.small && reserve) {
      const int reserved = freeSlot(reservedMask());
      if (reserved >= 0) return reserved;
    }
    return freeSlot(stagesFor(request));
  }

  // Called with the gate. Stage waiters never hold a page range or an inflight slot.
  template<class Env> int take(Env &env, Request &request) {
    if (!online) return kOffline;
    if (!fenced && !held && !parallel) return kSerial;
    append(request);
    ++waiting;
    int slot;
    bool waited = false;
    for (;;) {
      if (!online) { slot = kOffline; break; }
      if (!fenced && !held) {
        if (!parallel) { slot = kSerial; break; }
        if ((quarantined & openMask()) == openMask()) { slot = kNoStage; break; }
        slot = pickSlot(request);
        if (slot >= 0 && mayRun(request, static_cast<unsigned>(slot))) {
          activate(request, static_cast<unsigned>(slot));
          if (reservedMask() & (1U << slot)) ++reservedTakes;
          break;
        }
      }
      // data-store-pipeline: a pending write may hold the stage or the range this request needs; collect one and look again.
      if (reapOne(env, 0)) continue;
      if (!waited) { ++waits; waited = true; if (request.small) ++smallWaits; }
      env.wait();
    }
    unlink(request);
    --waiting;
    if (waiting || !online) env.wake();
    return slot;
  }

  // The caller has reserved a record and checked that admission is open. After acceptance,
  // workers dispatch these requests even while a fence or stop is draining the queue.
  template<class Env> void accept(Env &env, Request &request) {
    append(request);
    ++queued;
    env.wake();
  }

  template<class Env> int dispatch(Env &env, bool write, unsigned stages, Request *&request) {
    request = nullptr;
    const int slot = freeSlot(stages);
    if (slot < 0 && (stages & ~quarantined)) return kNoStage;
    request = eligible(write ? 1 : 0);
    if (!request) return kNoStage;
    if (slot >= 0) activate(*request, static_cast<unsigned>(slot));
    unlink(*request);
    --queued;
    env.wake();
    return slot;
  }

  template<class Env> void give(Env &env, unsigned slot, bool liveDMA) {
    if (liveDMA) quarantined |= 1U << slot;
    active[slot] = nullptr;
    --inflight;
    if (waiting || queued || fenced || !online) env.wake();
  }

  // Admission stays closed until the owner reopens it. Wait releases the gate so requests can finish.
  template<class Env> bool beginFence(Env &env) {
    while (online && fenced) env.wait();
    if (!online) return false;
    fenced = true;
    while (inflight || queued) { if (!reapOne(env, 0)) env.wait(); }
    if (online) return true;
    endFence(env);
    return false;
  }
  template<class Env> void endFence(Env &env) { fenced = false; env.wake(); }

  // A read failure can degrade the store without latching a write failure or losing a DMA stage.
  bool modeChangeAllowed(bool enable, bool degraded) const {
    return !quarantined && (!enable || parallel || !degraded);
  }

  template<class Env> void stop(Env &env) {
    online = false;
    env.wake();
    while (inflight || waiting || queued || fenced) { if (!reapOne(env, 0)) env.wait(); }
  }

  // data-store-pipeline (PipelineDirect.h): the active request of `slot` now lives in the pipeline's own record.
  void rebind(unsigned slot, Request &request) { active[slot] = &request; }

private:
  Request *head = nullptr, *tail = nullptr;
  Request *active[kMaxDepth] = {};

  // Env::reap() when the environment has one (the gate is released while it waits for a command): true when it collected a
  // pending write. Environments without it never have pending writes.
  template<class Env> static auto reapOne(Env &env, int) -> decltype(env.reap()) { return env.reap(); }
  template<class Env> static bool reapOne(Env &, long) { return false; }

  void append(Request &request) {
    request.next = nullptr;
    if (tail) tail->next = &request; else head = &request;
    tail = &request;
  }
  void unlink(Request &request) {
    Request *previous = nullptr;
    for (auto *it = head; it != &request; it = it->next) previous = it;
    if (previous) previous->next = request.next; else head = request.next;
    if (tail == &request) tail = previous;
  }
  void activate(Request &request, unsigned slot) {
    active[slot] = &request;
    if (++inflight > peak) peak = inflight;
    ++admits;
    depthSum += inflight;
  }
  int freeSlot(unsigned stages) const {
    for (unsigned k = 0; k < depth; ++k)
      if (!active[k] && (stages & ~quarantined & (1U << k))) return static_cast<int>(k);
    return kNoStage;
  }
  // `request` (waiting, with a free stage `slot` of its class) may run now: no active request and no older waiter conflicts with it,
  // and no older waiter that could run now could take that stage (first come, first served among the requests competing for the
  // same stages; a small request taking a reserved stage competes with no large one). With no reserve every class has the same
  // stages, and this is "the oldest waiter that can run", the order of before.
  bool mayRun(const Request &request, unsigned slot) const {
    for (auto *active : this->active)
      if (active && request.conflicts(*active)) return false;
    for (auto *older = head; older && older != &request; older = older->next) {
      if (older->conflicts(request)) return false;
      if (!(stagesFor(*older) & (1U << slot)) || freeSlot(stagesFor(*older)) < 0) continue;
      bool blocked = false;
      for (auto *active : this->active)
        if (active && older->conflicts(*active)) { blocked = true; break; }
      for (auto *first = head; !blocked && first != older; first = first->next)
        if (older->conflicts(*first)) blocked = true;
      if (!blocked) return false;   // an older waiter that can run now and could take this stage goes first
    }
    return true;
  }
  Request *eligible(int write = -1) const {
    for (auto *it = head; it; it = it->next) {
      if (write >= 0 && it->write != (write != 0)) continue;
      bool conflict = false;
      for (auto *request : active)
        if (request && it->conflicts(*request)) { conflict = true; break; }
      if (conflict) continue;
      // A later matching read must not overtake an earlier waiting writer.
      for (auto *older = head; older != it; older = older->next)
        if (it->conflicts(*older)) { conflict = true; break; }
      if (!conflict) return it;
    }
    return nullptr;
  }
};

// UniXNU-piano 2026-11-29 (ufs-slots): NativeRamBlock's choice of the open stages and of the small-request reserve. `live`
// (machdep.piano_data_depth, 0 = automatic) fixes the open count; otherwise every stage is open while NativeUfs's completion waits
// sleep on its interrupt, and only `pollStages` while they poll (a polled command keeps a core busy, so more requests in flight than
// cores only add spinning). The reserve is the configured one (data-store-small-reserve) or, by default, 4 while more than the old
// 8 stages are open and none otherwise (the admission of before).
static inline unsigned directOpenStages(unsigned stages, unsigned live, unsigned pollStages, bool completionSleeps)
{
  if (live) return live < stages ? live : stages;
  if (stages <= pollStages || completionSleeps) return stages;
  return pollStages;
}
static inline unsigned directSmallReserve(unsigned open, int configured)
{
  return configured >= 0 ? static_cast<unsigned>(configured) : open > DirectAdmission::kDepth ? 4U : 0U;
}

struct DirectWriteState {
  bool failed() const { return __atomic_load_n(&broken, __ATOMIC_ACQUIRE); }
  void fail() { __atomic_store_n(&broken, true, __ATOMIC_RELEASE); }
  // Cached data, or (data-store-batch-publish) live presence bits the medium's bitmap does not hold yet.
  bool dirty() const { return __atomic_load_n(&cached, __ATOMIC_ACQUIRE) || unpublishedBits(); }
  bool cachedData() const { return __atomic_load_n(&cached, __ATOMIC_ACQUIRE); }
  bool unpublishedBits() const { return __atomic_load_n(&unpublished, __ATOMIC_ACQUIRE); }
  // Mark before submission. An unsuccessful command might already have changed the cache.
  void markCached() { __atomic_store_n(&cached, true, __ATOMIC_RELEASE); }
  // Mark before the first live bit of a batch is set (BatchPublish.h).
  void markUnpublished() { __atomic_store_n(&unpublished, true, __ATOMIC_RELEASE); }

  // Called with admission closed and all earlier I/O drained.
  template<class Store> bool flush(Store &store) {
    return flush(store, [] { return true; });
  }

  // `publish` writes the bitmap blocks of the batch. It runs only after the cache sync that covers every
  // completed data write has succeeded, and only on a store that has never failed: after a failed write or
  // sync the device may have dropped cached data, so a degraded store gains no presence bits. Its
  // unpublished pages then read as the seed's after the next boot, like any write that was never synced.
  template<class Store, class Publish> bool flush(Store &store, Publish publish) {
    // Earlier successful overwrites may still be cached when a later I/O or
    // sync fails. Keep trying at subsequent fences without reopening writes.
    const bool clean = !failed();
    if (!clean && !__atomic_load_n(&cached, __ATOMIC_ACQUIRE)) return false;
    if (!store.sync()) { fail(); return false; }
    __atomic_store_n(&cached, false, __ATOMIC_RELEASE);
    if (!unpublishedBits()) return true;
    if (!clean) return false;
    if (!publish()) { fail(); return false; }
    __atomic_store_n(&unpublished, false, __ATOMIC_RELEASE);
    return true;
  }

  // A successful retry makes the data durable. The epoch still reports its
  // failure to callers of synchronize and refuses further writes.
  template<class Flush> bool fence(bool held, Flush flushCache) {
    const bool synced = held ? !dirty() : flushCache();
    return synced && !failed();
  }

  // A clean held store has already been flushed by the sleep fence. A
  // shutdown/stop must never submit a command on its suspended parent link.
  template<class Flush> bool finish(bool held, Flush flushCache) {
    if (!dirty()) return true;
    if (held) return false;
    return flushCache() || flushCache();
  }
private:
  bool broken = false, cached = false, unpublished = false;
};

static inline bool directPagePresent(const persist::Overlay &overlay, uint64_t page) {
  return __atomic_load_n(&overlay.bitmap[page >> 3], __ATOMIC_ACQUIRE) >> (page & 7) & 1;
}

// Used only under exclusive ownership of the request's whole page range. Mixed requests
// keep FUA even for the runs that happen to contain only previously present pages.
template<class Store> struct CachedOverwrite {
  const persist::Overlay &overlay;
  Store &store;

  bool eligible(const DirectAdmission::Request &range) const {
    if (!range.write || range.exclusive) return false;
    for (uint64_t page = range.first; page <= range.last; ++page)
      if (!directPagePresent(overlay, page)) return false;
    return true;
  }
  bool has(uint64_t page) const { return directPagePresent(overlay, page); }
  bool write(uint64_t first, uint32_t count, const void *data) {
    return store.writeCached(persist::pageBlock(overlay.pages, first), count, data);
  }
  // SplitDirect.h's two halves of one cached run (data-store-split).
  int begin(unsigned lane, uint64_t first, uint32_t count, const void *data) {
    return store.beginCached(lane, persist::pageBlock(overlay.pages, first), count, data);
  }
  // ... straight from the request's pages (data-store-zero-copy; SplitDirect.h kDirect).
  int beginAt(unsigned lane, uint64_t first, uint32_t count, uint64_t at) {
    return store.beginCachedAt(lane, persist::pageBlock(overlay.pages, first), count, at);
  }
  bool end(unsigned lane, uint64_t, uint32_t, bool) { return store.endCached(lane); }
};

struct DirectCommitQueue {
  unsigned pending = 0;   // guarded by the admission gate

  template<class Env, class Store>
  bool commit(Env &env, persist::Overlay &overlay, Store &store, uint8_t *scratch, uint64_t first, uint32_t count,
              bool serial) {
    Run run{first, first + count - 1};
    // Serial admission holds the gate and excludes parallel publishers.
    if (serial) {
      publish(overlay, store, scratch, &run);
      return run.ok;
    }
    env.lock();
    if (tail) tail->next = &run; else head = &run;
    tail = &run;
    ++pending;
    env.unlock();

    env.lockCommit();
    if (!run.done) {
      env.lock();
      auto *ready = head;
      head = tail = nullptr;
      pending = 0;
      env.unlock();
      // Only combine data runs already durable and waiting for the mutex. The leader's data
      // stage is now free to hold the snapshot, and stays private until the bitmap FUA returns.
      publish(overlay, store, scratch, ready);
    }
    env.unlockCommit();
    return run.ok;
  }

private:
  static constexpr uint64_t kPagesPerBitmap = 8ULL * persist::kBlock;
  struct Run {
    uint64_t first, last;
    Run *next = nullptr;
    bool done = false, ok = true;
  };
  Run *head = nullptr, *tail = nullptr;

  template<class Store>
  static void publish(persist::Overlay &overlay, Store &store, uint8_t *scratch, Run *runs) {
    while (true) {
      uint64_t block = UINT64_MAX;
      for (auto *run = runs; run; run = run->next)
        if (!run->done && run->first / kPagesPerBitmap < block) block = run->first / kPagesPerBitmap;
      if (block == UINT64_MAX) return;
      const uint64_t base = block * kPagesPerBitmap, limit = base + kPagesPerBitmap;
      auto *bits = overlay.bitmap + block * persist::kBlock;
      // All other accesses during the copy are reads. The commit mutex excludes every bitmap writer.
      memcpy(scratch, bits, persist::kBlock);
      uint64_t gained = 0;
      for (auto *run = runs; run; run = run->next) {
        if (run->done || run->first >= limit) continue;
        for (uint64_t page = run->first - base; page < kPagesPerBitmap && page <= run->last - base; ++page) {
          const auto mask = static_cast<uint8_t>(1U << (page & 7));
          auto &byte = scratch[page >> 3];
          if (!(byte & mask)) { byte |= mask; ++gained; }
        }
      }
      const bool ok = !gained || store.write(1 + block, 1, scratch);
      if (ok && gained) {
        for (unsigned i = 0; i < persist::kBlock; ++i)
          if (scratch[i] != bits[i]) __atomic_store_n(&bits[i], scratch[i], __ATOMIC_RELEASE);
        overlay.present += gained;
        store.published(overlay.present);
      }
      for (auto *run = runs; run; run = run->next) {
        if (run->done) continue;
        if (!ok) { run->ok = false; run->done = true; }
        else if (run->first < limit) {
          if (run->last < limit) run->done = true;
          else run->first = limit;
        }
      }
    }
  }
};

template<class Env, class Store> struct ConcurrentDirect {
  persist::Overlay &overlay;
  DirectCommitQueue &commits;
  Env &env;
  Store &store;
  uint8_t *scratch;
  bool serial = false;

  bool has(uint64_t page) const {
    return directPagePresent(overlay, page);
  }
  bool write(uint64_t first, uint32_t count, const void *data) {
    if (!store.write(persist::pageBlock(overlay.pages, first), count, data)) return false;
    for (uint64_t page = first; page < first + count; ++page)
      if (!has(page)) return commits.commit(env, overlay, store, scratch, first, count, serial);
    return true;
  }
};
