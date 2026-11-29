// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "ConcurrentDirect.h"

// data-store-batch-publish=1 (with data-store-write-back=1): first-touch data without FUA and without a bitmap write per run.
//
// The store's rule is unchanged: the bitmap on the medium names a page only when that page's data is on the medium. What changes is
// when the two become durable. The write-through path makes them durable per run (data FUA, then bitmap FUA). Here a run's data goes
// through the device's write cache like an overwrite, and its presence bits are set only in memory (the live bitmap, overlay.bitmap,
// which every read and every eligibility check uses). The medium's bitmap gains those bits later, in one publication per batch:
//   1. admission is closed and every admitted request has finished (a fence, or a request that owns the whole disk);
//   2. SYNCHRONIZE CACHE for the whole LUN succeeds: every data write that completed before it is on the medium;
//   3. each bitmap block that holds live bits the medium lacks is written with FUA, from a private snapshot.
// Nothing sets a live bit between 2 and 3, so a block written in 3 names only pages made durable by 2. A power cut before or during 3
// leaves the medium's bitmap with a subset of those bits; a page whose bit was lost reads as the seed's page (or zero) again, which
// is what a write-cached disk may do with a write that no completed synchronize covered. A synchronize request is acknowledged only
// after 3, so an acknowledged one keeps both the data and the bits.
//
// A page that is live but unpublished is read from the store window this boot (the device serves its cache), can be overwritten
// through the cached path, and takes part in 512-byte merges, exactly like a published page.
//
// While this mode is armed no other code writes the bitmap at run time: the commit queue and Overlay::writeRun would copy live bits
// of unflushed pages to the medium.
struct DirectBatch {
  static constexpr uint64_t kPagesPerBitmap = 8ULL * persist::kBlock;

  uint8_t *dirty = nullptr;     // one bit per bitmap block that holds live bits the medium's block lacks (caller-owned)
  uint64_t blocks = 0;          // bitmap blocks of the store
  uint64_t limit = 0;           // pages: at or above it the next writer publishes (0: only fences publish)
  uint64_t pending = 0;         // live pages the medium's bitmap does not name yet
  uint64_t batches = 0, publishedPages = 0, publishedBlocks = 0;

  static uint64_t dirtyBytes(uint64_t bitmapBlocks) { return (bitmapBlocks + 7) / 8; }
  void configure(uint8_t *zeroed, uint64_t bitmapBlocks, uint64_t limitPages) {
    dirty = zeroed;
    blocks = bitmapBlocks;
    limit = limitPages;
  }
  bool armed() const { return dirty != nullptr; }
  uint64_t pendingPages() const { return __atomic_load_n(&pending, __ATOMIC_ACQUIRE); }
  bool due() const { return limit && pendingPages() >= limit; }

  // Called by the owner of the run's page range after the run's data command completed successfully. The order (the store's
  // unpublished mark, the block's dirty mark, then the live bit) means a live bit the medium lacks is always covered by both marks.
  void note(persist::Overlay &overlay, DirectWriteState &state, uint64_t first, uint32_t count) {
    uint64_t gained = 0;
    for (uint64_t page = first; page < first + count; ++page) {
      if (directPagePresent(overlay, page)) continue;
      if (!gained) state.markUnpublished();
      const uint64_t block = page / kPagesPerBitmap;
      __atomic_fetch_or(&dirty[block >> 3], static_cast<uint8_t>(1U << (block & 7)), __ATOMIC_ACQ_REL);
      __atomic_fetch_or(&overlay.bitmap[page >> 3], static_cast<uint8_t>(1U << (page & 7)), __ATOMIC_ACQ_REL);
      ++gained;
    }
    if (!gained) return;
    __atomic_fetch_add(&pending, gained, __ATOMIC_ACQ_REL);
    __atomic_fetch_add(&overlay.present, gained, __ATOMIC_ACQ_REL);
  }

  // Step 3. The caller guarantees steps 1 and 2 (DirectWriteState::flush calls this after its sync, on a store that never failed).
  // store.publish(block, snapshot) writes one bitmap block with FUA. On false the blocks already written stay published (each names
  // only durable pages), the rest stay dirty, and the caller latches the store's failure.
  template<class Store> bool publish(persist::Overlay &overlay, Store &store, uint8_t *snapshot) {
    for (uint64_t block = 0; block < blocks; ++block) {
      const uint8_t mask = static_cast<uint8_t>(1U << (block & 7));
      if (!(__atomic_load_n(&dirty[block >> 3], __ATOMIC_ACQUIRE) & mask)) continue;
      memcpy(snapshot, overlay.bitmap + block * persist::kBlock, persist::kBlock);
      if (!store.publish(1 + block, snapshot)) return false;
      __atomic_fetch_and(&dirty[block >> 3], static_cast<uint8_t>(~mask), __ATOMIC_ACQ_REL);
      ++publishedBlocks;
    }
    publishedPages += __atomic_exchange_n(&pending, 0, __ATOMIC_ACQ_REL);
    ++batches;
    return true;
  }
};

// The write policy of a request that touches a clear page (or asks for a forced write) while the batch mode is armed. Used only
// under exclusive ownership of the request's whole page range, like CachedOverwrite. begin/end are SplitDirect.h's two halves.
template<class Store> struct BatchFirstTouch {
  persist::Overlay &overlay;
  DirectBatch &batch;
  DirectWriteState &state;
  Store &store;

  bool has(uint64_t page) const { return directPagePresent(overlay, page); }
  bool write(uint64_t first, uint32_t count, const void *data) {
    if (!store.writeCached(persist::pageBlock(overlay.pages, first), count, data)) return false;
    batch.note(overlay, state, first, count);
    return true;
  }
  int begin(unsigned lane, uint64_t first, uint32_t count, const void *data) {
    return store.beginCached(lane, persist::pageBlock(overlay.pages, first), count, data);
  }
  // ufs-qos, data-store-zero-copy: straight from the request's pages (SplitDirect.h kDirect).
  int beginAt(unsigned lane, uint64_t first, uint32_t count, uint64_t at) {
    return store.beginCachedAt(lane, persist::pageBlock(overlay.pages, first), count, at);
  }
  bool end(unsigned lane, uint64_t first, uint32_t count, bool keep) {
    if (!store.endCached(lane)) return false;
    if (keep) batch.note(overlay, state, first, count);
    return true;
  }
};
