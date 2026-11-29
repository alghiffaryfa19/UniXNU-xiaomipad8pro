// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "BatchPublish.h"

// data-store-pipeline=N: a small cached write returns to its caller once its one store command is in flight.
//
// The Data disk serves every request in its caller's thread and completes it before doAsyncReadWrite returns. The layers above
// issue their "asynchronous" I/O (write-behind pushes, the buffered path of small F_NOCACHE writes) through that call, so a stream
// of writes from one thread, or from many threads behind one file lock, reaches the device one command at a time however many
// transport slots are free. Here a write of whole pages that fits one stage, and whose policy has no per-run durability step
// (a cached overwrite, or a batch-mode first touch), is copied into its stage, started, and completed to the caller at once.
// Its admission entry stays active: the request keeps its page range and its stage until the command is collected (reaped).
//
// What keeps the store's rules:
//   - range exclusion: a later request that touches one of the pages cannot be admitted before the entry is reaped, so no read
//     sees the page between the doorbell and the completion and no second write overtakes the first;
//   - fences: a fence (synchronize, sleep, mode switch, publication, stop) waits for every active entry and reaps the pending
//     ones itself, so the cache sync that follows covers their data, and a batch's bitmap publication comes after that sync;
//   - live bits: a batch-mode first touch sets its presence bits when it is reaped, after its data command completed
//     successfully, never at the doorbell;
//   - failures: a command that fails when it is reaped fails the store (the caller was already told success, as with any write
//     a write cache has acknowledged): no further writes, no publication, every synchronize reports the failure.
// Nothing reaps on a timer. A pending command that nobody waits for stays uncollected until the next request needs its stage or
// its range, or the next fence: it holds one of the stages and one transport slot, nothing else.
//
//   Env:   lock/unlock/wait/wake of the admission gate (ConcurrentDirect.h), and bool reap(): collect one pending entry
//          (DirectAdmission calls it before it would sleep)
//   Store: bool broken()                         the store has failed: no new writes
//          bool present(page); bool batching()   the live bitmap; whether the batch mode takes first touches
//          int begin(slot, first, pages)         copy the request's data into the slot's stage and start its cached write:
//                                                1 in flight, 0 not started (nothing happened), -1 refused or failed
//          bool end(slot, bool *live)            waits for the slot's command; *live: the stage may still be the controller's
//          void note(first, pages)               the batch's live bits of a first touch (BatchPublish.h), after a successful end
//          void failed()                         latch the store's failure
struct DirectPipeline {
  struct Entry {
    DirectAdmission::Request request{0, 1, true};
    uint64_t first = 0, order = 0;
    uint32_t pages = 0;
    bool batch = false, pending = false, collecting = false;
  };
  Entry entry[DirectAdmission::kMaxDepth];
  unsigned limit = 0, count = 0, peak = 0;      // guarded by the admission gate; count: pending or being started
  // UniXNU-piano 2026-11-29 (ufs-slots): the pending writes the open stages allow (the glue keeps it at open - 2, so two open
  // stages never hold a pending write); the effective limit is the smaller of the two.
  unsigned room = DirectAdmission::kMaxDepth;
  uint64_t order = 0, issued = 0, reaped = 0, failures = 0;

  bool armed() const { return limit != 0; }
  // Whole pages in one stage: one command, nothing to merge.
  static bool fits(uint64_t offset, uint64_t bytes, uint32_t stagePages) {
    return bytes && !(offset & 4095) && !(bytes & 4095) && bytes <= (uint64_t) stagePages * 4096;
  }

  // With the gate, after admission gave `slot` to `request`: the entry takes the request's place among the active ones, so the
  // caller's own record may go out of scope. The command is started by the caller without the gate; then started() or the
  // ordinary synchronous path with entry[slot].request.
  Entry &adopt(DirectAdmission &admission, unsigned slot, const DirectAdmission::Request &request, bool batchTouch) {
    Entry &e = entry[slot];
    e.request = request;
    e.request.next = nullptr;
    e.first = request.first;
    e.pages = static_cast<uint32_t>(request.last - request.first + 1);
    e.batch = batchTouch;
    e.pending = e.collecting = false;
    admission.rebind(slot, e.request);
    return e;
  }
  // With the gate: the slot's command is in flight.
  void launched(unsigned slot) {
    Entry &e = entry[slot];
    e.pending = true;
    e.order = ++order;
    ++issued;
  }

  // Entered and left with the gate (released for the copy and the doorbell); `request` is active on `slot`, a non-forced write
  // that fits(). 1: its command is in flight and the request is complete for the caller; the entry stays active until it is
  // reaped. 0: not taken, nothing changed. 2: the pipeline's record replaced `request` among the active ones but no command was
  // started: the caller serves entry[slot].request through the ordinary synchronous path.
  template<class Env, class Store>
  int submit(Env &env, DirectAdmission &admission, Store &store, unsigned slot, const DirectAdmission::Request &request) {
    const unsigned cap = limit < room ? limit : room;
    if (!cap) return 0;
    if (count >= cap) reap(env, admission, store);
    if (count >= cap || store.broken()) return 0;
    bool present = true;
    for (uint64_t page = request.first; page <= request.last && present; ++page) present = store.present(page);
    // A first touch without the batch mode keeps the write-through order (data FUA, then bitmap FUA).
    if (!present && !store.batching()) return 0;
    const Entry &e = adopt(admission, slot, request, !present);
    // Counted before the gate is released, so writers that start together cannot pass the limit.
    if (++count > peak) peak = count;
    env.unlock();
    const int started = store.begin(slot, e.first, e.pages);
    env.lock();
    if (started <= 0) { --count; return 2; }
    launched(slot);
    // A fence or a request that found nothing to collect while this command was being started sleeps on the gate.
    env.wake();
    return 1;
  }

  // With the gate (released while the command is awaited): collect the oldest pending entry nobody is collecting yet.
  // false: there is none (others may be in collection: their collectors wake the gate's sleepers).
  template<class Env, class Store> bool reap(Env &env, DirectAdmission &admission, Store &store) {
    int slot = -1;
    for (unsigned k = 0; k < DirectAdmission::kMaxDepth; ++k)
      if (entry[k].pending && !entry[k].collecting && (slot < 0 || entry[k].order < entry[slot].order)) slot = static_cast<int>(k);
    if (slot < 0) return false;
    Entry &e = entry[slot];
    e.collecting = true;
    env.unlock();
    bool live = false;
    const bool ok = store.end(static_cast<unsigned>(slot), &live);
    if (ok && e.batch) store.note(e.first, e.pages);
    if (!ok) store.failed();
    env.lock();
    e.pending = e.collecting = false;
    --count;
    ++reaped;
    if (!ok) ++failures;
    admission.give(env, static_cast<unsigned>(slot), live);
    env.wake();
    return true;
  }
};
