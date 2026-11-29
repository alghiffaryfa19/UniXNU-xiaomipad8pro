// SPDX-License-Identifier: BSD-2-Clause-Patent
// data-store-pipeline (PipelineDirect.h): cached writes that complete to their caller with their command in flight, with the real
// DirectAdmission, DirectBatch and DirectWriteState.
// 1. A single-threaded model with a device that has a medium, a write cache and commands in flight. After every step a power cut is
//    tried several times (each cached or in-flight page lands or not): a bit of the medium's bitmap must never name a page whose
//    data is not on the medium, and a write acknowledged before an acknowledged fence must be there. Reads must see every
//    completed write. Injected: no free transport slot, a refused command, a command that fails when it is reaped, a failed sync.
//    The gate must be held exactly where the code says, and nothing may sleep (one thread: a sleep would never end).
// 2. Two negative controls the checker must catch: a fence that syncs without collecting the pending writes, and the same with
//    the presence bits set at the doorbell.
// 3. Threads: writers of disjoint page ranges, readers and fences against a device whose completions take time.
#include "../PipelineDirect.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace {
using persist::kBlock;
constexpr uint64_t kPages = 512;
constexpr uint32_t kStagePages = 32;
[[noreturn]] void fail(const char *what) { printf("FAIL pipeline: %s\n", what); exit(1); }
#define CHECK(x) do { if (!(x)) fail(#x); } while (0)

struct Model {
  bool batchMode, skipDrain = false, earlyNote = false;
  std::mt19937 rng;
  // The device: page tokens on the medium (0: the stale bytes of a page never written), completed writes still in its cache,
  // commands in flight per slot, and the bitmap block on the medium.
  std::vector<uint32_t> medium = std::vector<uint32_t>(kPages, 0);
  std::map<uint64_t, uint32_t> cache;
  struct Flight { bool on = false; uint64_t first = 0; uint32_t pages = 0, token = 0; } flight[DirectAdmission::kMaxDepth];
  std::vector<uint8_t> mediumBits = std::vector<uint8_t>(kBlock, 0);
  bool deep = false;   // UniXNU-piano 2026-11-29 (ufs-slots): 31 stages, mostly 1-page writes, rare fences: up to 29 pending
  // The host.
  std::vector<uint8_t> live = std::vector<uint8_t>(kBlock, 0), dirty = std::vector<uint8_t>(8, 0), snapshot = std::vector<uint8_t>(kBlock, 0);
  persist::Overlay ov;
  DirectBatch batch;
  DirectWriteState state;
  DirectAdmission adm;
  DirectPipeline pipe;
  // Expectations per page: the last completed write, the last one an acknowledged fence covered, the write a published bit stands on.
  std::vector<uint32_t> acked = std::vector<uint32_t>(kPages, 0), durable = std::vector<uint32_t>(kPages, 0),
                        published = std::vector<uint32_t>(kPages, 0);
  uint32_t nextToken = 0, pendingToken = 0;
  unsigned failBegin = 0, failEnd = 0, failSync = 0;      // one in N (0: never)
  uint64_t piped = 0, fallback = 0, ordinary = 0, fences = 0, cuts = 0, violations = 0, reads = 0, bitsFrozenAt = UINT64_MAX;
  std::vector<uint8_t> frozenBits;
  bool gate = false;

  Model(bool batchOn, unsigned seed, unsigned limit, unsigned stages = DirectAdmission::kDepth, unsigned reserve = 0)
      : batchMode(batchOn), rng(seed) {
    ov.pages = kPages; ov.bitmap = live.data(); ov.active = true; ov.readOnly = false;
    if (batchOn) batch.configure(dirty.data(), 1, 0);
    adm.configure(stages, true);
    adm.setOpen(stages, reserve);
    pipe.room = stages - 2;   // as NativeRamBlock's refreshOpen: two stages never hold a pending write
    pipe.limit = limit;
    deep = stages > DirectAdmission::kDepth;
  }
  bool chance(unsigned n) { return n && rng() % n == 0; }
  uint32_t view(uint64_t page) const { auto it = cache.find(page); return it == cache.end() ? medium[page] : it->second; }

  struct Env {
    Model &m;
    void lock() { CHECK(!m.gate); m.gate = true; }
    void unlock() { CHECK(m.gate); m.gate = false; }
    void wait() { fail("a single thread would sleep for ever"); }
    void wake() { CHECK(m.gate); }
    void lockCommit() {}
    void unlockCommit() {}
    bool reap() { CHECK(m.gate); Store s{m}; return m.pipe.reap(*this, m.adm, s); }
  };
  struct Store {
    Model &m;
    bool broken() const { return m.state.failed(); }
    bool present(uint64_t page) const { return directPagePresent(m.ov, page); }
    bool batching() const { return m.batch.armed(); }
    int begin(unsigned slot, uint64_t first, uint32_t pages) {
      CHECK(!m.gate && !m.flight[slot].on);
      if (m.chance(m.failBegin)) return m.rng() & 1 ? 0 : -1;
      m.state.markCached();
      m.flight[slot] = {true, first, pages, m.pendingToken};
      if (m.earlyNote && m.batchMode) m.batch.note(m.ov, m.state, first, pages);
      return 1;
    }
    bool end(unsigned slot, bool *live) {
      CHECK(!m.gate && m.flight[slot].on);
      *live = false;
      const Flight f = m.flight[slot];
      m.flight[slot].on = false;
      if (m.chance(m.failEnd)) return false;
      for (uint64_t p = f.first; p < f.first + f.pages; ++p) m.cache[p] = f.token;
      return true;
    }
    void note(uint64_t first, uint32_t pages) { CHECK(!m.gate); m.batch.note(m.ov, m.state, first, pages); }
    void failed() { m.state.fail(); }
    // The fence's two steps.
    bool sync() {
      if (m.chance(m.failSync)) return false;
      for (auto &kv : m.cache) m.medium[kv.first] = kv.second;
      m.cache.clear();
      return true;
    }
    bool publish(uint64_t block, const uint8_t *data) {
      CHECK(block == 1);
      for (uint64_t p = 0; p < kPages; ++p)
        if ((data[p >> 3] >> (p & 7) & 1) && !(m.mediumBits[p >> 3] >> (p & 7) & 1)) m.published[p] = m.acked[p] ? m.acked[p] : UINT32_MAX;
      memcpy(m.mediumBits.data(), data, kBlock);
      return true;
    }
  };

  void freezeIfFailed() {
    if (state.failed() && bitsFrozenAt == UINT64_MAX) { bitsFrozenAt = fences; frozenBits = mediumBits; }
  }
  void write(uint64_t first, uint32_t pages) {
    Env env{*this};
    Store store{*this};
    DirectAdmission::Request request(first * kBlock, uint64_t(pages) * kBlock, true);
    request.small = pages <= kStagePages;
    pendingToken = ++nextToken;
    env.lock();
    const int slot = adm.take(env, request);
    CHECK(slot >= 0);
    DirectAdmission::Request *owner = &request;
    int result = 0;
    if (DirectPipeline::fits(first * kBlock, uint64_t(pages) * kBlock, kStagePages)) {
      result = pipe.submit(env, adm, store, static_cast<unsigned>(slot), request);
      if (result == 2) owner = &pipe.entry[slot].request;
    }
    if (result == 1) {
      ++piped;
      for (uint64_t p = first; p < first + pages; ++p) acked[p] = pendingToken;
      env.unlock();
      freezeIfFailed();
      return;
    }
    if (result == 2) ++fallback;
    // The ordinary synchronous path: a cached overwrite, a batch first touch, or write-through (data FUA, then bitmap FUA).
    CHECK(owner->first == first && owner->last == first + pages - 1);
    env.unlock();
    bool ok = !state.failed();
    if (ok) {
      bool present = true;
      for (uint64_t p = first; p < first + pages; ++p) present = present && directPagePresent(ov, p);
      if (present || batchMode) {
        state.markCached();
        for (uint64_t p = first; p < first + pages; ++p) cache[p] = pendingToken;
        if (!present) batch.note(ov, state, first, pages);
      } else {
        for (uint64_t p = first; p < first + pages; ++p) {
          cache.erase(p);
          medium[p] = pendingToken;
          live[p >> 3] |= uint8_t(1U << (p & 7));
          mediumBits[p >> 3] |= uint8_t(1U << (p & 7));
          if (!published[p]) published[p] = pendingToken;
        }
      }
      for (uint64_t p = first; p < first + pages; ++p) acked[p] = pendingToken;
      ++ordinary;
    }
    env.lock();
    adm.give(env, static_cast<unsigned>(slot), false);
    env.unlock();
    freezeIfFailed();
  }
  void read(uint64_t first, uint32_t pages) {
    Env env{*this};
    DirectAdmission::Request request(first * kBlock, uint64_t(pages) * kBlock, false);
    request.small = pages <= kStagePages;
    env.lock();
    const int slot = adm.take(env, request);
    CHECK(slot >= 0);
    env.unlock();
    for (uint64_t p = first; p < first + pages; ++p) {
      // A page without a live bit reads as the seed's: then no completed write may exist for it (unless the store failed).
      const uint32_t got = directPagePresent(ov, p) ? view(p) : 0;
      if (got != acked[p] && !state.failed()) fail("a read did not see a completed write");
    }
    ++reads;
    env.lock();
    adm.give(env, static_cast<unsigned>(slot), false);
    env.unlock();
    freezeIfFailed();
  }
  void fence() {
    Env env{*this};
    Store store{*this};
    env.lock();
    if (skipDrain) { CHECK(!adm.fenced); }       // the control: no drain, no collection
    else { CHECK(adm.beginFence(env)); CHECK(!pipe.count && !adm.inflight); }
    const bool ok = state.fence(false, [&] {
      return state.flush(store, [&] { return batch.armed() && batch.publish(ov, store, snapshot.data()); });
    });
    if (ok) durable = acked;
    if (!skipDrain) adm.endFence(env);
    env.unlock();
    ++fences;
    freezeIfFailed();
  }
  // Every way the power can go: each cached page and each page of a command in flight lands or not.
  void cut(unsigned trials) {
    for (unsigned t = 0; t < trials; ++t) {
      std::vector<uint32_t> m = medium;
      const unsigned mode = t % 4;   // none, all, random, random
      auto lands = [&] { return mode == 1 || (mode >= 2 && (rng() & 1)); };
      for (auto &kv : cache) if (lands()) m[kv.first] = kv.second;
      for (auto &f : flight) if (f.on) for (uint64_t p = f.first; p < f.first + f.pages; ++p) if (lands()) m[p] = f.token;
      for (uint64_t p = 0; p < kPages; ++p) {
        const bool bit = mediumBits[p >> 3] >> (p & 7) & 1;
        if (bit && (m[p] == 0 || (published[p] != UINT32_MAX && m[p] < published[p]))) ++violations;   // a bit over stale data
        if (durable[p] && (!bit || m[p] < durable[p])) ++violations;                                   // an acknowledged write lost
      }
      ++cuts;
    }
  }
  void run(unsigned steps, unsigned trials) {
    for (unsigned i = 0; i < steps; ++i) {
      const unsigned kind = rng() % 100;
      const uint64_t first = rng() % kPages;
      auto span = [&](uint32_t most) { uint32_t n = 1 + rng() % most; return uint32_t(n > kPages - first ? kPages - first : n); };
      if (deep) {
        if (kind < 80) write(first, 1);
        else if (kind < 85) write(first, span(kStagePages));
        else if (kind < 88) write(first, span(3 * kStagePages));
        else if (kind < 99) read(first, span(4));
        else fence();
      }
      else if (kind < 62) write(first, span(kind < 30 ? 1 : kStagePages));
      else if (kind < 70) write(first, span(3 * kStagePages));
      else if (kind < 92) read(first, span(2 * kStagePages));
      else fence();
      cut(trials);
      if (bitsFrozenAt != UINT64_MAX && frozenBits != mediumBits) fail("the bitmap was published after a failure");
    }
  }
};

void models()
{
  uint64_t piped = 0, fallback = 0, cuts = 0, reads = 0, fences = 0;
  unsigned peak = 0;
  for (unsigned batchOn = 0; batchOn < 2; ++batchOn)
    for (unsigned limit = 1; limit <= 6; ++limit)
      for (unsigned seed = 0; seed < 6; ++seed) {
        Model m(batchOn, 1000 * limit + seed + 77 * batchOn, limit);
        if (seed == 1) m.failBegin = 9;
        if (seed == 2) m.failEnd = 400;
        if (seed == 3) m.failSync = 40;
        if (seed == 4) { m.failBegin = 20; m.failEnd = 900; m.failSync = 90; }
        m.run(6000, 4);
        if (m.violations) fail("a power cut left a bit over stale data or lost an acknowledged write");
        if (!m.state.failed()) {
          m.fence();
          for (uint64_t p = 0; p < kPages; ++p) CHECK(m.medium[p] == m.acked[p] && (!m.acked[p] || (m.mediumBits[p >> 3] >> (p & 7) & 1)));
          CHECK(!m.batch.pendingPages());
        }
        CHECK(m.pipe.issued == m.piped && (m.state.failed() || m.pipe.issued == m.pipe.reaped + m.pipe.count));
        CHECK(m.pipe.peak <= limit);
        if (m.pipe.peak > peak) peak = m.pipe.peak;
        piped += m.piped; fallback += m.fallback; cuts += m.cuts; reads += m.reads; fences += m.fences;
      }
  // UniXNU-piano 2026-11-29 (ufs-slots): data-store-depth=31 with the small-request reserve: up to 29 pending writes and their
  // commands in flight, the same power cuts after every step.
  unsigned deepPeak = 0;
  for (unsigned batchOn = 0; batchOn < 2; ++batchOn)
    for (const unsigned limit : {8U, 16U, 29U})
      for (unsigned seed = 0; seed < 5; ++seed) {
        Model m(batchOn, 9000 + 100 * limit + seed + 7 * batchOn, limit, DirectAdmission::kMaxDepth, 4);
        if (seed == 1) m.failBegin = 9;
        if (seed == 2) m.failEnd = 400;
        if (seed == 3) m.failSync = 40;
        m.run(4000, 4);
        if (m.violations) fail("deep: a power cut left a bit over stale data or lost an acknowledged write");
        if (!m.state.failed()) {
          m.fence();
          for (uint64_t p = 0; p < kPages; ++p) CHECK(m.medium[p] == m.acked[p] && (!m.acked[p] || (m.mediumBits[p >> 3] >> (p & 7) & 1)));
        }
        CHECK(m.pipe.peak <= limit && m.pipe.peak <= DirectAdmission::kMaxDepth - 2);
        if (m.pipe.peak > deepPeak) deepPeak = m.pipe.peak;
        piped += m.piped; cuts += m.cuts; reads += m.reads; fences += m.fences;
      }
  CHECK(deepPeak >= 24);
  printf("31 stages: peak %u pending; ", deepPeak);
  // The pipeline off: nothing is ever pending.
  { Model m(true, 5, 0); m.run(3000, 2); CHECK(!m.piped && !m.violations && !m.pipe.issued); }
  // Negative controls.
  unsigned caught = 0;
  for (unsigned batchOn = 0; batchOn < 2; ++batchOn)
    for (unsigned early = 0; early < 2; ++early) {
      uint64_t violations = 0;
      for (unsigned seed = 0; seed < 4 && !violations; ++seed) {
        Model m(batchOn, 31 + seed, 4);
        m.skipDrain = true; m.earlyNote = early;
        // Without the drain a read may also see stale data; only writes and fences here, the cuts are what is under test.
        for (unsigned i = 0; i < 4000 && !m.violations; ++i) {
          const uint64_t first = m.rng() % (kPages - kStagePages);
          if (m.rng() % 10 < 8) {
            // The control collects nothing, so a conflicting or stage-less write is skipped instead of waiting.
            bool busy = m.pipe.count >= 4;
            for (auto &e : m.pipe.entry) if (e.pending && e.request.first <= first + 7 && first <= e.request.last) busy = true;
            if (busy) { Model::Env env{m}; Model::Store s{m}; env.lock(); while (m.pipe.reap(env, m.adm, s)) {} env.unlock(); }
            m.write(first, 1 + m.rng() % 8);
          } else m.fence();
          m.cut(4);
        }
        violations = m.violations;
      }
      if (violations) ++caught;
    }
  if (caught != 4) fail("a negative control was not detected");
  printf("%llu pipelined writes (%llu fell back, peak %u pending), %llu reads, %llu fences, %llu power cuts, 0 violations; "
         "4 negative controls detected; ", (unsigned long long) piped, (unsigned long long) fallback, peak,
         (unsigned long long) reads, (unsigned long long) fences, (unsigned long long) cuts);
}

// ---- threads -------------------------------------------------------------------------------------------------------------
struct Shared {
  std::mutex gate;
  std::condition_variable_any sleepers;
  std::mutex device;
  std::vector<uint32_t> disk = std::vector<uint32_t>(kPages, 0);
  struct Flight { bool on = false; uint64_t first = 0; uint32_t pages = 0, token = 0; } flight[DirectAdmission::kDepth];
  std::vector<uint8_t> live = std::vector<uint8_t>(kBlock, 0), dirty = std::vector<uint8_t>(8, 0), snapshot = std::vector<uint8_t>(kBlock, 0);
  persist::Overlay ov;
  DirectBatch batch;
  DirectWriteState state;
  DirectAdmission adm;
  DirectPipeline pipe;
  std::atomic<uint64_t> piped{0}, synced{0};
  struct Env {
    Shared &s;
    void lock() { s.gate.lock(); }
    void unlock() { s.gate.unlock(); }
    void wait() { s.sleepers.wait(s.gate); }
    void wake() { s.sleepers.notify_all(); }
    bool reap() { Store store{s, 0}; return s.pipe.reap(*this, s.adm, store); }
  };
  struct Store {
    Shared &s;
    uint32_t token;
    bool broken() const { return s.state.failed(); }
    bool present(uint64_t page) const { return directPagePresent(s.ov, page); }
    bool batching() const { return true; }
    int begin(unsigned slot, uint64_t first, uint32_t pages) {
      if (token % 13 == 0) return 0;
      std::lock_guard<std::mutex> hold(s.device);
      if (s.flight[slot].on) fail("a stage was reused with its command in flight");
      s.state.markCached();
      s.flight[slot] = {true, first, pages, token};
      return 1;
    }
    bool end(unsigned slot, bool *live) {
      *live = false;
      if (slot % 2) std::this_thread::yield();
      std::lock_guard<std::mutex> hold(s.device);
      if (!s.flight[slot].on) fail("a command was collected twice");
      const Flight f = s.flight[slot];
      s.flight[slot].on = false;
      for (uint64_t p = f.first; p < f.first + f.pages; ++p) s.disk[p] = f.token;
      return true;
    }
    void note(uint64_t first, uint32_t pages) { s.batch.note(s.ov, s.state, first, pages); }
    void failed() { s.state.fail(); }
  };
};

void threads()
{
  Shared s;
  s.ov.pages = kPages; s.ov.bitmap = s.live.data(); s.ov.active = true; s.ov.readOnly = false;
  s.batch.configure(s.dirty.data(), 1, 0);
  s.adm.configure(DirectAdmission::kDepth, true);
  s.pipe.limit = 5;
  constexpr unsigned kWriters = 6, kRegion = 64, kOps = 4000;
  std::atomic<bool> done{false};
  std::vector<std::vector<uint32_t>> expect(kWriters, std::vector<uint32_t>(kRegion, 0));
  auto writer = [&](unsigned id) {
    std::mt19937 rng(id * 7919 + 1);
    uint32_t token = id + 1;
    for (unsigned i = 0; i < kOps; ++i) {
      const uint64_t at = rng() % kRegion;
      const uint32_t pages = 1 + rng() % (kRegion - at > 40 ? 40 : kRegion - at);
      const uint64_t first = id * kRegion + at;
      const bool write = rng() % 4 != 0;
      Shared::Env env{s};
      DirectAdmission::Request request(first * kBlock, uint64_t(pages) * kBlock, write);
      env.lock();
      const int slot = s.adm.take(env, request);
      CHECK(slot >= 0);
      if (write) {
        token += kWriters;
        Shared::Store store{s, token};
        int result = DirectPipeline::fits(first * kBlock, uint64_t(pages) * kBlock, kStagePages)
                       ? s.pipe.submit(env, s.adm, store, static_cast<unsigned>(slot), request) : 0;
        for (uint32_t p = 0; p < pages; ++p) expect[id][at + p] = token;
        if (result == 1) { ++s.piped; env.unlock(); continue; }
        env.unlock();
        { std::lock_guard<std::mutex> hold(s.device); for (uint64_t p = first; p < first + pages; ++p) s.disk[p] = token; }
        s.batch.note(s.ov, s.state, first, pages);
      } else {
        env.unlock();
        std::lock_guard<std::mutex> hold(s.device);
        for (uint32_t p = 0; p < pages; ++p) {
          const uint32_t got = directPagePresent(s.ov, first + p) ? s.disk[first + p] : 0;
          if (got != expect[id][at + p]) fail("threads: a read did not see its thread's last write");
        }
      }
      env.lock();
      s.adm.give(env, static_cast<unsigned>(slot), false);
      env.unlock();
    }
  };
  auto fencer = [&] {
    while (!done) {
      Shared::Env env{s};
      env.lock();
      CHECK(s.adm.beginFence(env));
      CHECK(!s.pipe.count && !s.adm.inflight);
      { std::lock_guard<std::mutex> hold(s.device); for (auto &f : s.flight) CHECK(!f.on); }
      ++s.synced;
      s.adm.endFence(env);
      env.unlock();
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
  };
  std::thread watchdog([&] {
    for (unsigned i = 0; i < 600 && !done; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!done) fail("threads: stuck for 60 s");
  });
  std::vector<std::thread> pool;
  for (unsigned id = 0; id < kWriters; ++id) pool.emplace_back(writer, id);
  std::thread f(fencer);
  for (auto &t : pool) t.join();
  done = true;
  f.join();
  watchdog.join();
  { Shared::Env env{s}; env.lock(); CHECK(s.adm.beginFence(env)); s.adm.endFence(env); env.unlock(); }
  for (unsigned id = 0; id < kWriters; ++id)
    for (unsigned p = 0; p < kRegion; ++p) CHECK(s.disk[id * kRegion + p] == expect[id][p]);
  CHECK(s.pipe.issued == s.pipe.reaped && !s.pipe.count && s.pipe.peak <= 5 && s.piped == s.pipe.issued);
  printf("threads: %llu pipelined writes of %u requests, %llu fences, peak %u pending, every page as last written\n",
         (unsigned long long) s.piped.load(), kWriters * kOps, (unsigned long long) s.synced.load(), s.pipe.peak);
}
}  // namespace

int main()
{
  models();
  threads();
  return 0;
}
