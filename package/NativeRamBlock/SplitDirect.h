// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "DirectDisk.h"

// data-store-split=N: one large request served with up to N store commands in flight instead of a serial chain.
//
// directDiskIOWithPolicy issues one run, waits for it, copies, and only then issues the next, so a single 4 MiB request is 32
// consecutive 128 KiB commands however many transport slots are free. Here the request is cut into the same runs, but each run has
// its own stage (a lane) and its command is started without waiting for the previous one. Runs are retired in the order they were
// started. A read copies its stage into the request buffer when it retires; a write copies from the buffer before it starts.
//
// Only whole-page requests take this path, and only writes whose policy has no per-run durability step (cached overwrites and the
// batch mode's first touches): the write-through path (data FUA, then bitmap FUA) keeps its serial order.
//
//   Store:  int beginRead(lane, block, count, dst)   1 the command is in flight; 0 not started (no free transport slot, or the
//                                                    stage cannot be lent to the controller): nothing happened; -1 failed
//           bool endRead(lane)                       waits for the lane's command; false: failed
//           bool read(block, count, dst)             the synchronous command (used only with no lane in flight)
//   Policy: bool has(page); bool write(first, count, data)   as DirectDisk.h
//           int begin(lane, first, count, data); bool end(lane, first, count, keep)   a write run's two halves; `keep` false after
//                                                    an earlier run failed: wait for the command, publish nothing
//
// A lane that was started is always ended before this returns, whatever failed: its stage may be the controller's until then.
// Returns the bytes completed from the start of the request without a gap; a run after the first failure is never reported.
struct DirectSplit {
  // UniXNU-piano 2026-11-29 (ufs-slots): was 8. A lane past the first takes a UFS slot only while more than native-ufs-slot-reserve
  // are free (the store passes it as a spare command), so many lanes never crowd out the other requests' commands.
  static constexpr unsigned kMaxLanes = 31;

  // Whole pages and at least two runs: anything else has nothing to overlap.
  static bool worthwhile(uint64_t offset, uint64_t length, uint32_t stagePages, unsigned lanes) {
    return lanes > 1 && stagePages && !(offset & 4095) && !(length & 4095) && length > (uint64_t) stagePages * 4096;
  }

  // UniXNU-piano 2026-11-29 (ufs-qos, data-store-zero-copy): kDirect tries each run straight in or out of the request's own pages
  // first: Store::beginReadAt(lane, block, count, at) / Policy::beginAt(lane, first, count, at) with `at` the run's byte offset in the
  // request: 1 in flight (nothing to copy), 0 no free slot, 2 not lendable (this run goes through its stage as before), -1 failed.
  // The lane's stage is then unused; its end is the same call. Without kDirect nothing changes.
  template<bool kDirect = false, class Seed, class Store, class Buf, class Policy>
  static uint64_t run(const Seed &seed, persist::Overlay &ov, Store &store, uint8_t *const *stage, unsigned lanes, uint32_t stagePages,
                      bool write, uint64_t offset, uint64_t length, Buf &buf, bool *storeError, Policy &policy)
  {
    static const uint8_t zero[4096] = {};
    *storeError = false;
    if (!worthwhile(offset, length, stagePages, lanes) || lanes > kMaxLanes) return 0;
    if (offset > seed.bytes || length > seed.bytes - offset) return 0;
    if (!ov.active || (write && ov.readOnly)) return 0;
    const uint64_t lastIndex = (offset + length - 1) / 4096;
    if (lastIndex >= ov.pages) return 0;

    struct Flight { uint64_t at, index; uint32_t pages; unsigned lane; bool direct; } flight[kMaxLanes];
    unsigned head = 0, count = 0, freeLanes = (1U << lanes) - 1;
    uint64_t good = length;   // the request is complete up to here unless something fails earlier
    auto fail = [&](uint64_t at, bool store) {
      if (at < good) good = at;
      if (store) *storeError = true;
    };
    auto retire = [&] {
      const Flight f = flight[head];
      head = (head + 1) % kMaxLanes;
      --count;
      freeLanes |= 1U << f.lane;
      const uint64_t bytes = (uint64_t) f.pages * 4096;
      if (write) {
        if (!policy.end(f.lane, f.index, f.pages, good > f.at)) fail(f.at, true);
        return;
      }
      if (!store.endRead(f.lane)) { fail(f.at, true); return; }
      if (good <= f.at || f.direct) return;
      const uint64_t got = buf.copy(f.at, stage[f.lane], bytes);
      if (got != bytes) fail(f.at + got, false);
    };

    uint64_t done = 0;
    while (done < length && good == length) {
      const uint64_t index = (offset + done) / 4096;
      if (!write && !policy.has(index)) {
        // A page the store does not hold: the seed's (or zero), copied at once. It needs no lane and no order.
        const uint8_t *page = ov.selfContained ? nullptr : seed.find(index);
        const uint64_t got = buf.copy(done, page ? page : zero, 4096);
        if (got != 4096) { fail(done + got, false); break; }
        done += 4096;
        continue;
      }
      uint32_t n = 1;
      if (write) while (n < stagePages && (uint64_t) (n + 1) * 4096 <= length - done) ++n;
      else while (n < stagePages && index + n <= lastIndex && policy.has(index + n)) ++n;
      const uint64_t bytes = (uint64_t) n * 4096;
      if (!freeLanes) { retire(); continue; }
      const unsigned lane = static_cast<unsigned>(__builtin_ctz(freeLanes));
      int started = 2;
      bool direct = false, staged = false;
      if constexpr (kDirect) {
        started = write ? policy.beginAt(lane, index, n, done) : store.beginReadAt(lane, persist::pageBlock(ov.pages, index), n, done);
        direct = started == 1;
      }
      if (started == 2) {
        if (write && buf.read(done, stage[lane], bytes) != bytes) { fail(done, false); break; }
        staged = true;
        started = write ? policy.begin(lane, index, n, stage[lane])
                        : store.beginRead(lane, persist::pageBlock(ov.pages, index), n, stage[lane]);
      }
      if (started < 0) { fail(done, true); break; }
      if (started > 0) {
        freeLanes &= ~(1U << lane);
        flight[(head + count) % kMaxLanes] = {done, index, n, lane, direct};
        ++count;
        done += bytes;
        continue;
      }
      // Not started. With commands of this request in flight, wait for the oldest and try again: its transport slot becomes free,
      // and this thread never sleeps for a slot while it holds others. With none in flight, run this one synchronously.
      if (count) { retire(); continue; }
      if (write) {
        if (!staged && buf.read(done, stage[lane], bytes) != bytes) { fail(done, false); break; }
        if (!policy.write(index, n, stage[lane])) { fail(done, true); break; }
      } else {
        if (!store.read(persist::pageBlock(ov.pages, index), n, stage[lane])) { fail(done, true); break; }
        const uint64_t got = buf.copy(done, stage[lane], bytes);
        if (got != bytes) { fail(done + got, false); break; }
      }
      done += bytes;
    }
    while (count) retire();
    return good < done ? good : done;
  }
};
