// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano 2026-11-29 (ufs-slots): the real DirectAdmission at data-store-depth=31 with threads.
// 1. Ordering: 40 threads of small and large reads and writes (and a few exclusive writes) over shared pages: no two conflicting
//    requests active at once, and no request activated while an older conflicting one still waits; every one of the 31 stages in use
//    at once; none past the open count.
// 2. Fairness: 35 threads of large requests on their own pages keep every stage they may take busy while 4 threads of 4 KiB reads
//    run: with the small-request reserve (4 stages) a read never finds its stages all taken; the negative control without it does.
// 3. No starvation of large requests by many small ones, and the open count changed live (31, 8, 1, 16) under load.
// 4. The glue's choices (ConcurrentDirect.h): all stages while completions sleep on the interrupt, data-store-depth-poll while they are
//    polled (the fallback when the interrupt is not proven or lost), the live value, and the default reserve.
#include "../ConcurrentDirect.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using persist::kBlock;
[[noreturn]] void fail(const char *what) { printf("FAIL depth: %s\n", what); exit(1); }
#define CHECK(x) do { if (!(x)) fail(#x); } while (0)
constexpr uint64_t kPages = 4096 + 512;

struct Shared {
  std::mutex gate;
  std::condition_variable_any sleepers;
  DirectAdmission adm;
  // The checker, under the gate: the waiting requests in arrival order and what the active ones hold.
  struct Waiter { uint64_t ticket; const DirectAdmission::Request *request; };
  std::vector<Waiter> waiting;
  std::vector<unsigned> readers = std::vector<unsigned>(kPages, 0);
  std::vector<bool> writer = std::vector<bool>(kPages, false);
  unsigned active = 0, peak = 0, exclusive = 0;
  uint64_t tickets = 0, orderViolations = 0, rangeViolations = 0, openViolations = 0, smallMaxWaitUs = 0;
  struct Env {
    Shared &s;
    void lock() { s.gate.lock(); }
    void unlock() { s.gate.unlock(); }
    void wait() { if (s.sleepers.wait_for(s.gate, 20s) == std::cv_status::timeout) fail("a request slept 20 s: a lost wakeup"); }
    void wake() { s.sleepers.notify_all(); }
  };

  // One request through admission: take, check, hold, give.
  template<class Hold> void serve(uint64_t first, uint32_t pages, bool write, bool force, Hold hold) {
    DirectAdmission::Request request(first * kBlock, uint64_t(pages) * kBlock, write, force);
    request.small = pages * kBlock <= kDirectStagePages * kBlock;
    Env env{*this};
    const auto t0 = std::chrono::steady_clock::now();
    env.lock();
    const uint64_t ticket = ++tickets;
    waiting.push_back({ticket, &request});
    const int slot = adm.take(env, request);
    for (size_t i = 0; i < waiting.size(); ++i) if (waiting[i].request == &request) { waiting.erase(waiting.begin() + long(i)); break; }
    CHECK(slot >= 0);
    if (unsigned(slot) >= adm.open) ++openViolations;
    for (const auto &w : waiting) if (w.ticket < ticket && w.request->conflicts(request)) ++orderViolations;
    if (exclusive || (force && active)) ++rangeViolations;
    for (uint64_t p = first; p < first + pages; ++p) {
      if (writer[p] || (write && readers[p])) ++rangeViolations;
      if (write) writer[p] = true; else ++readers[p];
    }
    if (force) ++exclusive;
    if (++active > peak) peak = active;
    if (request.small) {
      const uint64_t us = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
      if (us > smallMaxWaitUs) smallMaxWaitUs = us;
    }
    env.unlock();
    hold();
    env.lock();
    for (uint64_t p = first; p < first + pages; ++p) { if (write) writer[p] = false; else --readers[p]; }
    if (force) --exclusive;
    --active;
    adm.give(env, unsigned(slot), false);
    env.unlock();
  }
};

void ordering()
{
  Shared s;
  s.adm.configure(DirectAdmission::kMaxDepth, true);
  s.adm.setOpen(31, 4);
  std::vector<std::thread> threads;
  for (unsigned id = 0; id < 40; ++id)
    threads.emplace_back([&, id] {
      std::mt19937 rng(id * 7919 + 1);
      for (unsigned k = 0; k < 2500; ++k) {
        const unsigned kind = rng() % 100;
        const uint32_t pages = kind < 70 ? 1 : 2 + rng() % 63;
        const uint64_t first = rng() % (4096 - pages);
        const bool write = rng() % 3 == 0, force = kind == 99 && k % 50 == 0;
        s.serve(first, pages, write || force, force, [&] {
          if (rng() % 3 == 0) std::this_thread::sleep_for(std::chrono::microseconds(rng() % 60)); else std::this_thread::yield();
        });
      }
    });
  for (auto &t : threads) t.join();
  CHECK(!s.orderViolations && !s.rangeViolations && !s.openViolations);
  CHECK(!s.adm.inflight && !s.adm.waiting && s.adm.admits == 40 * 2500);
  const unsigned busyPeak = s.peak;
  // Every stage in use: 40 threads of requests that rarely conflict, each held 300 us.
  s.peak = 0;
  threads.clear();
  for (unsigned id = 0; id < 40; ++id)
    threads.emplace_back([&, id] {
      std::mt19937 rng(id + 4000);
      for (unsigned k = 0; k < 150; ++k) {
        const uint32_t pages = rng() % 10 ? 1 : 33;
        s.serve(rng() % (4096 - pages), pages, rng() % 4 == 0, false, [] { std::this_thread::sleep_for(300us); });
      }
    });
  for (auto &t : threads) t.join();
  if (s.peak != 31) printf("peak %u adm.peak %u\n", s.peak, s.adm.peak);
  CHECK(s.peak == 31 && s.adm.peak == 31 && !s.adm.inflight && !s.adm.waiting);
  CHECK(!s.orderViolations && !s.rangeViolations && !s.openViolations);
  printf("ordering: 100000 requests by 40 threads at 31 stages (4 kept for small ones), conflict-heavy (peak %u): no conflicting pair "
         "active together, none passed an older conflicting waiter; every stage in use at once (peak 31); ", busyPeak);
}

uint64_t fairness(unsigned keep, uint64_t *smallMaxUs, uint64_t *smallRequests)
{
  Shared s;
  s.adm.configure(DirectAdmission::kMaxDepth, true);
  s.adm.setOpen(31, keep);
  std::atomic<bool> stop{false};
  std::vector<std::thread> large;
  for (unsigned id = 0; id < 35; ++id)
    large.emplace_back([&, id] {
      while (!stop) s.serve(id * 64, 64, id % 2 == 0, false, [] { std::this_thread::sleep_for(200us); });
    });
  std::this_thread::sleep_for(20ms);
  std::vector<std::thread> small;
  for (unsigned id = 0; id < 4; ++id)
    small.emplace_back([&, id] {
      std::mt19937 rng(id);
      for (unsigned k = 0; k < 1500; ++k) s.serve(4096 + rng() % 512, 1, false, false, [] { std::this_thread::sleep_for(5us); });
    });
  for (auto &t : small) t.join();
  stop = true;
  for (auto &t : large) t.join();
  CHECK(!s.orderViolations && !s.rangeViolations);
  *smallMaxUs = s.smallMaxWaitUs;
  *smallRequests = 4 * 1500;
  if (keep) CHECK(s.adm.reservedTakes > 0);
  return s.adm.smallWaits;
}

void starvationAndLiveOpen()
{
  Shared s;
  s.adm.configure(DirectAdmission::kMaxDepth, true);
  s.adm.setOpen(31, 4);
  std::atomic<bool> stop{false};
  std::atomic<unsigned> largeDone{0};
  std::vector<std::thread> threads;
  for (unsigned id = 0; id < 31; ++id)
    threads.emplace_back([&, id] {
      std::mt19937 rng(id + 50);
      while (!stop) s.serve(4096 + rng() % 512, 1, rng() % 4 == 0, false, [] { std::this_thread::sleep_for(20us); });
    });
  for (unsigned id = 0; id < 3; ++id)
    threads.emplace_back([&, id] {
      for (unsigned k = 0; k < 300; ++k) s.serve(id * 128, 33 + id, true, false, [] { std::this_thread::sleep_for(50us); });
      ++largeDone;
    });
  const unsigned opens[4] = {31, 8, 1, 16};
  const auto deadline = std::chrono::steady_clock::now() + 60s;
  for (unsigned round = 0; largeDone < 3; ++round) {
    CHECK(std::chrono::steady_clock::now() < deadline);
    { Shared::Env env{s}; env.lock(); const bool wider = opens[round % 4] > s.adm.open; s.adm.setOpen(opens[round % 4], 4); if (wider) env.wake(); env.unlock(); }
    std::this_thread::sleep_for(2ms);
  }
  { Shared::Env env{s}; env.lock(); s.adm.setOpen(31, 4); env.wake(); env.unlock(); }
  stop = true;
  for (auto &t : threads) t.join();
  CHECK(!s.orderViolations && !s.rangeViolations && !s.openViolations && !s.adm.inflight);
  // setOpen keeps one stage for large requests at any count.
  s.adm.setOpen(1, 4); CHECK(s.adm.open == 1 && s.adm.reserve == 0 && s.adm.largeMask() == 1);
  s.adm.setOpen(5, 4); CHECK(s.adm.reserve == 4 && s.adm.largeMask() == 1 && s.adm.reservedMask() == 0x1e);
  s.adm.setOpen(40, 0); CHECK(s.adm.open == 31 && s.adm.reserve == 0 && s.adm.largeMask() == 0x7fffffffU);
  printf("3 large writers finished 900 requests against 31 small-request threads while the open count went 31/8/1/16; ");
}

// data-store-async-large's shape: the caller takes admission (range and stage) and hands the request to a worker, which serves it,
// gives the stage back and completes it; the caller returns at once. One caller thread then has several requests in flight (what
// XNU's read-ahead and write-behind need), ordering stays the admission's, and a fence waits for the handed-off requests.
void handoff()
{
  Shared s;
  s.adm.configure(DirectAdmission::kMaxDepth, true);
  s.adm.setOpen(31, 4);
  struct Job { DirectAdmission::Request request{0, 1, false}; int slot; uint64_t first; uint32_t pages; bool write; };
  std::mutex jobsLock;
  std::condition_variable jobsReady;
  std::vector<Job *> jobs;
  std::atomic<bool> stop{false};
  std::atomic<unsigned> outstanding{0}, fenceViolations{0};
  std::atomic<uint64_t> fences{0};
  std::vector<std::thread> workers;
  for (unsigned w = 0; w < 4; ++w)
    workers.emplace_back([&] {
      for (;;) {
        Job *job;
        {
          std::unique_lock<std::mutex> hold(jobsLock);
          jobsReady.wait(hold, [&] { return stop || !jobs.empty(); });
          if (jobs.empty()) return;
          job = jobs.front();
          jobs.erase(jobs.begin());
        }
        std::this_thread::sleep_for(200us);   // the device
        Shared::Env env{s};
        env.lock();
        for (uint64_t p = job->first; p < job->first + job->pages; ++p) { if (job->write) s.writer[p] = false; else --s.readers[p]; }
        --s.active;
        s.adm.give(env, unsigned(job->slot), false);
        env.unlock();
        delete job;
        --outstanding;
      }
    });
  std::thread fencer([&] {
    while (!stop) {
      Shared::Env env{s};
      env.lock();
      CHECK(s.adm.beginFence(env));
      if (s.adm.inflight || s.active) ++fenceViolations;   // a handed-off request still active inside a fence
      ++fences;
      s.adm.endFence(env);
      env.unlock();
      std::this_thread::sleep_for(3ms);
    }
  });
  // One caller: a sequential stream of 256 KiB requests (two stages: large), reads and writes, as read-ahead and write-behind.
  std::mt19937 rng(11);
  for (unsigned k = 0; k < 3000; ++k) {
    const uint32_t pages = 64;
    const uint64_t first = (k * pages) % (4096 - pages);
    const bool write = rng() % 2;
    auto *job = new Job;
    job->request = DirectAdmission::Request(first * kBlock, uint64_t(pages) * kBlock, write);
    job->first = first; job->pages = pages; job->write = write;
    Shared::Env env{s};
    env.lock();
    const uint64_t ticket = ++s.tickets;
    s.waiting.push_back({ticket, &job->request});
    const int slot = s.adm.take(env, job->request);
    for (size_t i = 0; i < s.waiting.size(); ++i) if (s.waiting[i].request == &job->request) { s.waiting.erase(s.waiting.begin() + long(i)); break; }
    CHECK(slot >= 0);
    for (const auto &w : s.waiting) if (w.ticket < ticket && w.request->conflicts(job->request)) ++s.orderViolations;
    for (uint64_t p = first; p < first + pages; ++p) {
      if (s.writer[p] || (write && s.readers[p])) ++s.rangeViolations;
      if (write) s.writer[p] = true; else ++s.readers[p];
    }
    if (++s.active > s.peak) s.peak = s.active;
    job->slot = slot;
    s.adm.rebind(unsigned(slot), job->request);   // the job's record is the active request now, as production's LargeJob
    env.unlock();
    ++outstanding;
    { std::lock_guard<std::mutex> hold(jobsLock); jobs.push_back(job); }
    jobsReady.notify_one();
  }
  while (outstanding) std::this_thread::sleep_for(1ms);
  stop = true;
  jobsReady.notify_all();
  for (auto &t : workers) t.join();
  fencer.join();
  CHECK(!s.orderViolations && !s.rangeViolations && !fenceViolations && !s.adm.inflight && fences > 0);
  CHECK(s.peak >= 4);
  printf("hand-off: one caller thread kept up to %u large requests in flight through 4 workers, %llu fences waited for them, "
         "ordering kept; ", s.peak, (unsigned long long) fences.load());
}

void policy()
{
  CHECK(directOpenStages(31, 0, 8, true) == 31);     // completions sleep on the interrupt: every stage
  CHECK(directOpenStages(31, 0, 8, false) == 8);     // polled (not proven, lost, storm): the polling depth
  CHECK(directOpenStages(8, 0, 8, false) == 8);      // the old depth: unchanged by the mode
  CHECK(directOpenStages(31, 12, 8, false) == 12 && directOpenStages(31, 40, 8, true) == 31);   // machdep.piano_data_depth
  CHECK(directOpenStages(31, 0, 31, false) == 31);   // data-store-depth-poll=31: the operator's choice
  CHECK(directSmallReserve(31, -1) == 4 && directSmallReserve(8, -1) == 0 && directSmallReserve(31, 0) == 0 &&
        directSmallReserve(16, 6) == 6);
  printf("the open stages follow the completion mode (31 with the interrupt, 8 polled) and the live value\n");
}
}  // namespace

int main()
{
  ordering();
  uint64_t withMaxUs = 0, withoutMaxUs = 0, smalls = 0;
  const uint64_t with = fairness(4, &withMaxUs, &smalls), without = fairness(0, &withoutMaxUs, &smalls);
  // With the reserve a 4 KiB read sleeps in admission only behind another read (rare); without it nearly every one waits for a
  // large request to give its stage back.
  if (!(with * 20 < smalls && without * 2 > smalls))
    printf("slept: with %llu without %llu of %llu (longest %llu / %llu us)\n", (unsigned long long) with, (unsigned long long) without,
           (unsigned long long) smalls, (unsigned long long) withMaxUs, (unsigned long long) withoutMaxUs);
  CHECK(with * 20 < smalls && without * 2 > smalls);
  printf("fairness: of %llu 4 KiB reads beside 35 large streams %llu slept in admission with the reserve (longest wait %llu us), "
         "%llu without it (control, longest %llu us); ", (unsigned long long) smalls, (unsigned long long) with,
         (unsigned long long) withMaxUs, (unsigned long long) without, (unsigned long long) withoutMaxUs);
  starvationAndLiveOpen();
  handoff();
  policy();
  return 0;
}
