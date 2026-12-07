// SPDX-License-Identifier: BSD-2-Clause-Patent
// data-store-batch-publish (BatchPublish.h): the production policy, publisher and write state against a medium with a volatile
// write cache. A snapshot of the medium is taken at every step of every command (submission, each block reaching the medium, each
// block destaged by a cache sync, completion), and each snapshot is recovered as a power cut would leave it: with nothing of the
// cache, with all of it, and with random parts of it. Every recovery must satisfy the store's rule (a bit on the medium names a
// page whose own data is on the medium, never the stale bytes that were in the window before) and the provider's (everything a
// synchronize or a forced write acknowledged is there). Negative controls prove that the checker sees a broken order.
#include "../BatchPublish.h"

#include <array>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <set>
#include <shared_mutex>
#include <thread>
#include <vector>

namespace {
using persist::kBlock;
constexpr uint64_t kPerBitmap = 8ULL * kBlock;
constexpr uint64_t kPages = kPerBitmap + 96;          // two bitmap blocks
const uint64_t kBitmapBlocks = persist::bitmapBlocks(kPages);
constexpr uint32_t kStagePages = 32;
using Block = std::array<uint8_t, kBlock>;
using Image = std::map<uint64_t, std::shared_ptr<const Block>>;   // snapshots share the blocks
const uint8_t kDigest[32] = {0x42, 0x17};

// What the window's data area held before the store: a set bit must never lead here.
Block staleBlock() { Block b; b.fill(0xee); return b; }
Block pageBlock(uint64_t page, uint32_t version) {
  Block b;
  b.fill(static_cast<uint8_t>(0x30 + version % 61));
  persist::put64(b.data(), page);
  persist::put32(b.data() + 8, version);
  persist::put32(b.data() + kBlock - 4, version);
  return b;
}
bool isData(uint64_t block) { return block > kBitmapBlocks; }
std::shared_ptr<const Block> blockAt(const void *src, uint32_t i) {
  auto b = std::make_shared<Block>();
  memcpy(b->data(), static_cast<const uint8_t *>(src) + (uint64_t) i * kBlock, kBlock);
  return b;
}
Block lookup(const Image &image, uint64_t block) {
  const auto at = image.find(block);
  if (at != image.end()) return *at->second;
  if (isData(block)) return staleBlock();
  return Block{};
}

struct Seed {
  uint64_t bytes = kPages * kBlock;
  Block pattern;
  Seed() { pattern.fill(0x5e); }
  const uint8_t *find(uint64_t page) const { return page % 3 ? pattern.data() : nullptr; }
};

struct Medium {
  Image durable, cache;
  std::function<void(const char *)> onEvent;
  std::mt19937 rng{7};
  bool failSync = false, dropOnFailedSync = false;
  uint64_t failFuaBlock = UINT64_MAX;
  int failCachedCall = -1;
  unsigned cachedCalls = 0, fuaData = 0, fuaBitmap = 0, syncs = 0, cachedBlocks = 0;

  void event(const char *what) { if (onEvent) onEvent(what); }
  bool read(uint64_t block, uint32_t n, void *dst) const {
    for (uint32_t i = 0; i < n; ++i) {
      const auto pending = cache.find(block + i);
      const Block b = pending != cache.end() ? *pending->second : lookup(durable, block + i);
      memcpy(static_cast<uint8_t *>(dst) + (uint64_t) i * kBlock, b.data(), kBlock);
    }
    return true;
  }
  bool writeCached(uint64_t block, uint32_t n, const void *src) {
    event("cached-submit");
    const bool fail = static_cast<int>(cachedCalls++) == failCachedCall;
    const uint32_t taken = fail ? n / 2 : n;   // a failed command may have changed the cache
    assert(isData(block));   // the bitmap and the header never go through the cache
    for (uint32_t i = 0; i < taken; ++i) {
      cache[block + i] = blockAt(src, i);
      ++cachedBlocks;
    }
    event(fail ? "cached-failed" : "cached-done");
    return !fail;
  }
  bool writeFua(uint64_t block, uint32_t n, const void *src) {
    event("fua-submit");
    if (block == failFuaBlock) { event("fua-failed"); return false; }
    for (uint32_t i = 0; i < n; ++i) {
      durable[block + i] = blockAt(src, i);
      cache.erase(block + i);
      if (isData(block)) ++fuaData; else if (block) ++fuaBitmap;
      event("fua-block");
    }
    return true;
  }
  bool sync() {
    ++syncs;
    event("sync-submit");
    if (failSync) {
      // Part of the cache reaches the medium; the device may drop the rest.
      unsigned moved = 0;
      while (!cache.empty() && moved++ < 3) destageOne();
      if (dropOnFailedSync) cache.clear();
      event("sync-failed");
      return false;
    }
    while (!cache.empty()) destageOne();
    event("sync-done");
    return true;
  }
  void destageOne() {
    auto at = cache.begin();
    std::advance(at, static_cast<long>(rng() % cache.size()));
    durable[at->first] = at->second;
    cache.erase(at);
    event("destage");
  }
};

enum class Order { Batch, BitsWithoutSync, LegacyAfterBatch };

struct Disk {
  Medium medium;
  persist::Overlay ov;
  std::vector<uint8_t> bits = std::vector<uint8_t>(kBitmapBlocks * kBlock), dirty = std::vector<uint8_t>(DirectBatch::dirtyBytes(kBitmapBlocks));
  std::vector<uint8_t> stage = std::vector<uint8_t>(kStagePages * kBlock);
  Block snapshot{};
  DirectWriteState state;
  DirectBatch batch;
  Seed seed;
  Order order = Order::Batch;
  size_t bufferLimit = SIZE_MAX;

  struct Store {
    Disk &d;
    bool read(uint64_t b, uint32_t n, void *dst) { return d.medium.read(b, n, dst); }
    bool write(uint64_t b, uint32_t n, const void *src) {
      if (d.state.failed()) return false;
      if (d.medium.writeFua(b, n, src)) return true;
      d.state.fail();
      return false;
    }
    bool writeCached(uint64_t b, uint32_t n, const void *src) {
      if (d.state.failed()) return false;
      d.state.markCached();
      if (d.medium.writeCached(b, n, src)) return true;
      d.state.fail();
      return false;
    }
    bool sync() { return d.medium.sync(); }
    bool publish(uint64_t block, const uint8_t *snap) { return d.medium.writeFua(block, 1, snap); }
  } store{*this};

  // The oracle.
  std::map<uint64_t, std::set<uint32_t>> versions;   // every version ever submitted for a page
  std::map<uint64_t, uint32_t> latest, acked;        // completed writes; those a synchronize or forced write acknowledged
  uint32_t nextVersion = 1;
  struct Cut { Image durable, cache; std::map<uint64_t, uint32_t> acked; const char *event; };
  std::vector<Cut> cuts;

  explicit Disk(uint64_t limitPages = 0) {
    assert(ov.open(store, kPages, kDigest, false, bits.data()) == persist::Open::Fresh);
    batch.configure(dirty.data(), kBitmapBlocks, limitPages);
    medium.fuaBitmap = medium.fuaData = medium.syncs = 0;
    medium.onEvent = [this](const char *what) { cuts.push_back({medium.durable, medium.cache, acked, what}); };
  }

  struct Buffer {
    std::vector<uint8_t> data;
    size_t limit;
    uint64_t read(uint64_t at, void *p, uint64_t n) {
      if (at >= limit) return 0;
      if (n > limit - at) n = limit - at;
      memcpy(p, data.data() + at, n);
      return n;
    }
    uint64_t copy(uint64_t at, const void *p, uint64_t n) { memcpy(data.data() + at, p, n); return n; }
  };

  bool flush() {
    return state.flush(store, [&] { return batch.publish(ov, store, snapshot.data()); });
  }
  // The provider's synchronize: a fence (nothing in flight here), then DirectWriteState::fence's rule.
  bool sync() {
    const bool ok = flush() && !state.failed();
    if (ok) { acked = latest; medium.event("sync-acked"); }
    return ok;
  }
  // executeDirect's policy choice with data-store-write-back=1 and data-store-batch-publish=1.
  bool write(uint64_t page, uint32_t count, bool forced = false) {
    Buffer buffer{std::vector<uint8_t>((uint64_t) count * kBlock), bufferLimit};
    std::vector<uint32_t> chosen(count);
    for (uint32_t i = 0; i < count; ++i) {
      chosen[i] = nextVersion++;
      versions[page + i].insert(chosen[i]);
      const Block b = pageBlock(page + i, chosen[i]);
      memcpy(buffer.data.data() + (uint64_t) i * kBlock, b.data(), kBlock);
    }
    if (state.failed()) return false;
    const uint64_t offset = page * kBlock, length = (uint64_t) count * kBlock;
    DirectAdmission::Request range(offset, length, true, forced);
    CachedOverwrite<Store> cached{ov, store};
    BatchFirstTouch<Store> touched{ov, batch, state, store};
    bool error = false;
    uint64_t done;
    if (cached.eligible(range)) {
      done = directDiskIOWithPolicy(seed, ov, store, stage.data(), kStagePages, true, offset, length, buffer, &error, cached);
    } else if (order == Order::LegacyAfterBatch && page >= kPerBitmap) {
      // Negative control: the write-through publisher copies the live bitmap, pending bits included.
      done = directDiskIO(seed, ov, store, stage.data(), kStagePages, true, offset, length, buffer, &error);
    } else {
      done = directDiskIOWithPolicy(seed, ov, store, stage.data(), kStagePages, true, offset, length, buffer, &error, touched);
      if (order == Order::BitsWithoutSync) (void) batch.publish(ov, store, snapshot.data());   // negative control
      if (forced && done == length && !flush()) done = 0;
    }
    if (done != length) { state.fail(); return false; }
    for (uint32_t i = 0; i < count; ++i) latest[page + i] = chosen[i];
    if (forced) { acked = latest; medium.event("forced-acked"); }
    if (batch.due()) flush();
    return true;
  }
  // 512-byte update inside one page: read, merge, write back through the same policy.
  bool patch(uint64_t page) {
    Buffer buffer{std::vector<uint8_t>(512, 0), SIZE_MAX};
    const uint64_t offset = page * kBlock + 1024;
    DirectAdmission::Request range(offset, 512, true);
    CachedOverwrite<Store> cached{ov, store};
    BatchFirstTouch<Store> touched{ov, batch, state, store};
    // The merged page as the oracle expects it: a new version of the page, built on the page's current image.
    const uint32_t version = nextVersion++;
    versions[page].insert(version);
    Block merged = pageBlock(page, version);
    memcpy(buffer.data.data(), merged.data() + 1024, 512);
    bool error = false;
    const uint64_t done = cached.eligible(range)
      ? directDiskIOWithPolicy(seed, ov, store, stage.data(), kStagePages, true, offset, 512, buffer, &error, cached)
      : directDiskIOWithPolicy(seed, ov, store, stage.data(), kStagePages, true, offset, 512, buffer, &error, touched);
    if (done != 512) { state.fail(); return false; }
    // The page is now a mix of its earlier image and the new sector (recover() checks sector by sector); a whole write follows
    // so the oracle's latest version is one image again.
    return write(page, 1);
  }
  // The live view: every completed write is readable at once, published or not.
  void checkLive() {
    for (const auto &[page, version] : latest) {
      Buffer buffer{std::vector<uint8_t>(kBlock), SIZE_MAX};
      bool error = false;
      CachedOverwrite<Store> view{ov, store};
      assert(directDiskIOWithPolicy(seed, ov, store, stage.data(), kStagePages, false, page * kBlock, kBlock, buffer, &error, view) == kBlock);
      assert(!error && !memcmp(buffer.data.data(), pageBlock(page, version).data(), kBlock));
    }
  }
};

// Each 512-byte sector of a page the bitmap names must be that page's own data in a version that was written, or (after a 512-byte
// merge onto a page the store did not hold) the seed's bytes. Never what the window held before.
bool sectorOk(const Disk &disk, uint64_t page, const Block &data, unsigned sector)
{
  const uint8_t *at = data.data() + sector * 512;
  const auto known = disk.versions.find(page);
  if (known == disk.versions.end()) return false;
  for (const uint32_t version : known->second)
    if (!memcmp(at, pageBlock(page, version).data() + sector * 512, 512)) return true;
  static const Block zero{};
  const uint8_t *seed = disk.seed.find(page);
  return !memcmp(at, (seed ? seed : zero.data()) + sector * 512, 512);
}

// One power cut. The bitmap is read the way a boot reads it (Overlay::open on the medium's bytes); the data area is then checked
// for every image the cut can leave: nothing of the cache, all of it, random parts. Returns the number of broken rules.
struct Tally { uint64_t cuts = 0, images = 0, broken = 0; };
void recover(const Disk &disk, const Disk::Cut &cut, std::mt19937 &rng, Tally &tally)
{
  struct Ops {
    const Image &image;
    bool read(uint64_t b, uint32_t n, void *dst) {
      for (uint32_t i = 0; i < n; ++i) memcpy(static_cast<uint8_t *>(dst) + (uint64_t) i * kBlock, lookup(image, b + i).data(), kBlock);
      return true;
    }
    bool write(uint64_t, uint32_t, const void *) { return false; }
    bool sync() { return false; }
  } ops{cut.durable};
  persist::Overlay ov;
  std::vector<uint8_t> bits(kBitmapBlocks * kBlock);
  ++tally.cuts;
  if (ov.open(ops, kPages, kDigest, true, bits.data()) != persist::Open::Resumed) { ++tally.broken; return; }
  std::vector<uint64_t> named;
  for (uint64_t byte = 0; byte < bits.size(); ++byte)
    for (unsigned bit = 0; bits[byte] >> bit; ++bit)
      if (bits[byte] >> bit & 1) named.push_back(byte * 8 + bit);
  for (unsigned variant = 0; variant < 5; ++variant) {
    if (variant && cut.cache.empty()) break;
    Image image = cut.durable;
    for (const auto &entry : cut.cache)
      if (variant == 1 || (variant > 1 && (rng() & 1))) image[entry.first] = entry.second;
    ++tally.images;
    for (const uint64_t page : named) {
      const Block data = lookup(image, persist::pageBlock(kPages, page));
      for (unsigned sector = 0; sector < kBlock / 512; ++sector)
        if (!sectorOk(disk, page, data, sector)) { ++tally.broken; break; }
    }
    for (const auto &[page, version] : cut.acked) {
      if (!ov.has(page)) { ++tally.broken; continue; }
      const Block data = lookup(image, persist::pageBlock(kPages, page));
      const uint32_t found = persist::get32(data.data() + 8);
      // Acknowledged versions are whole pages: that one, or a later write of the page that also reached the medium.
      if (found < version || !disk.versions.at(page).count(found)) ++tally.broken;
    }
  }
}

Tally checkCuts(const Disk &disk)
{
  Tally tally;
  std::mt19937 rng{11};
  for (const auto &cut : disk.cuts) recover(disk, cut, rng, tally);
  return tally;
}

Tally scripted()
{
  Disk disk;
  // First touches across the bitmap block boundary, in runs that do not line up with the stage.
  assert(disk.write(kPerBitmap - 40, 70));
  assert(disk.batch.pendingPages() == 70 && disk.state.unpublishedBits() && !disk.medium.fuaBitmap && !disk.medium.fuaData);
  disk.checkLive();
  assert(disk.write(3, 5) && disk.write(kPerBitmap + 60, 30));
  assert(disk.write(kPerBitmap - 10, 20));             // an overwrite of live, unpublished pages: cached, no new bits
  assert(disk.batch.pendingPages() == 105);
  assert(disk.patch(4) && disk.patch(200));            // 512-byte merges on an unpublished page and on a seed page
  disk.checkLive();
  assert(disk.sync());
  assert(!disk.batch.pendingPages() && !disk.state.dirty() && disk.batch.batches == 1 && disk.medium.fuaBitmap == 2);
  assert(!memcmp(lookup(disk.medium.durable, 1).data(), disk.bits.data(), kBlock));
  assert(!memcmp(lookup(disk.medium.durable, 2).data(), disk.bits.data() + kBlock, kBlock));
  assert(disk.sync() && disk.medium.fuaBitmap == 2);   // nothing pending: a sync, no bitmap write
  assert(disk.write(kPerBitmap - 40, 70));             // all present now: plain cached overwrites
  assert(!disk.state.unpublishedBits() && disk.state.dirty());
  // A forced write is on the medium, bits included, when it returns.
  assert(disk.write(500, 3, true) && !disk.state.dirty() && disk.medium.fuaBitmap == 3);
  assert(disk.write(500, 3, true) && disk.medium.fuaBitmap == 3);
  assert(disk.write(900, 40) && disk.write(1000, 1));
  disk.checkLive();
  assert(disk.sync() && !disk.medium.fuaData);
  const Tally tally = checkCuts(disk);
  assert(!tally.broken);
  return tally;
}

Tally threshold()
{
  Disk disk(64);
  for (unsigned k = 0; k < 6; ++k) assert(disk.write(2000 + 40 * k, 24));
  // 24, 48, 72 (publish), 24, 48, 72 (publish): the writer that reaches the limit publishes before it completes.
  assert(disk.batch.batches == 2 && !disk.batch.pendingPages() && disk.medium.syncs == 2 && disk.batch.publishedPages == 144);
  assert(disk.write(4000, 10) && disk.batch.pendingPages() == 10);
  const Tally tally = checkCuts(disk);
  assert(!tally.broken);
  return tally;
}

Tally randomised(unsigned seed)
{
  Disk disk(seed % 3 ? 0 : 96);
  std::mt19937 rng{seed};
  disk.medium.rng.seed(seed * 31 + 1);
  for (unsigned step = 0; step < 60; ++step) {
    const unsigned kind = rng() % 16;
    const uint64_t base = rng() % 2 ? kPerBitmap - 80 + rng() % 160 : rng() % 300;
    uint32_t count = 1 + rng() % 70;
    if (base + count > kPages) count = static_cast<uint32_t>(kPages - base);
    if (kind < 10) assert(disk.write(base, count));
    else if (kind < 12) assert(disk.write(base, 1 + count % 8, true));
    else if (kind < 14) assert(disk.patch(base));
    else assert(disk.sync());
    if (step % 9 == 0) disk.checkLive();
  }
  disk.checkLive();
  assert(disk.sync());
  for (uint64_t b = 0; b < kBitmapBlocks; ++b)
    assert(!memcmp(lookup(disk.medium.durable, 1 + b).data(), disk.bits.data() + b * kBlock, kBlock));
  const Tally tally = checkCuts(disk);
  assert(!tally.broken);
  return tally;
}

Tally failures()
{
  Tally total;
  auto add = [&](const Disk &disk) {
    const Tally tally = checkCuts(disk);
    assert(!tally.broken);
    total.cuts += tally.cuts;
    total.images += tally.images;
  };
  for (const bool drop : {false, true}) {
    // A failed cache sync: nothing is published then or later, even when a retry succeeds (the device may have dropped the data).
    Disk disk;
    assert(disk.write(10, 40) && disk.write(kPerBitmap - 5, 10));
    disk.medium.failSync = true;
    disk.medium.dropOnFailedSync = drop;
    assert(!disk.sync() && disk.state.failed() && !disk.medium.fuaBitmap);
    disk.medium.failSync = false;
    assert(!disk.write(10, 1) && !disk.write(700, 1));
    const unsigned syncs = disk.medium.syncs;
    assert(!disk.sync() && !disk.medium.fuaBitmap && disk.medium.syncs == syncs + 1);   // the cached data is still retried
    assert(!disk.sync() && disk.state.unpublishedBits() && disk.state.dirty());
    assert(!disk.sync() && disk.medium.syncs == syncs + 1);
    assert(lookup(disk.medium.durable, 1) == Block{} && lookup(disk.medium.durable, 2) == Block{});
    add(disk);
  }
  {
    // The second bitmap block of a publication fails: the first stays (it names flushed pages only), the store is failed.
    Disk disk;
    assert(disk.write(10, 40) && disk.write(kPerBitmap + 5, 10));
    disk.medium.failFuaBlock = 2;
    assert(!disk.sync() && disk.state.failed() && disk.medium.fuaBitmap == 1 && disk.batch.pendingPages() == 50);
    disk.medium.failFuaBlock = UINT64_MAX;
    assert(!disk.sync() && disk.medium.fuaBitmap == 1 && !disk.write(10, 1));
    add(disk);
  }
  {
    // A cached data command fails in the middle of a request: bits only for the run that completed.
    Disk disk;
    disk.medium.failCachedCall = 1;
    assert(!disk.write(100, 64) && disk.state.failed() && disk.batch.pendingPages() == 32);
    assert(directPagePresent(disk.ov, 131) && !directPagePresent(disk.ov, 132));
    assert(!disk.sync() && !disk.medium.fuaBitmap);
    add(disk);
  }
  {
    // The request buffer comes up short: the write fails, the completed run's pages stay unpublished.
    Disk disk;
    disk.bufferLimit = 40 * kBlock;
    assert(!disk.write(100, 64) && disk.state.failed() && disk.batch.pendingPages() == 32 && !disk.sync());
    add(disk);
  }
  {
    // A forced write whose publication fails is not acknowledged.
    Disk disk;
    disk.medium.failFuaBlock = 1;
    assert(!disk.write(100, 4, true) && disk.state.failed() && disk.acked.empty());
    add(disk);
  }
  return total;
}

// The checker must see a broken order: bits published without the cache sync, and the write-through publisher run next to a batch.
void negativeControls()
{
  {
    Disk disk;
    disk.order = Order::BitsWithoutSync;
    assert(disk.write(10, 40));
    assert(checkCuts(disk).broken);
  }
  {
    Disk disk;
    disk.order = Order::LegacyAfterBatch;
    assert(disk.write(kPerBitmap + 10, 4));   // write-through, alone: fine
    assert(!checkCuts(disk).broken);
    disk.order = Order::Batch;                // then a batch write in the same bitmap block...
    assert(disk.write(kPerBitmap + 40, 4));
    disk.order = Order::LegacyAfterBatch;
    assert(disk.write(kPerBitmap + 60, 4));   // ...and the write-through publisher copies its live bits to the medium
    assert(checkCuts(disk).broken);
  }
}

// Writers of disjoint page ranges share bitmap bytes and dirty marks; fences publish while none is admitted.
void concurrent()
{
  std::vector<uint8_t> bits(kBitmapBlocks * kBlock), dirty(DirectBatch::dirtyBytes(kBitmapBlocks)), onMedium(kBitmapBlocks * kBlock);
  persist::Overlay ov;
  ov.pages = kPages;
  ov.bitmap = bits.data();
  ov.active = true;
  ov.readOnly = false;
  DirectBatch batch;
  batch.configure(dirty.data(), kBitmapBlocks, 0);
  DirectWriteState state;
  std::shared_mutex admission;
  std::atomic<uint64_t> noted{0};
  struct Store {
    std::vector<uint8_t> &onMedium;
    bool sync() { return true; }
    bool publish(uint64_t block, const uint8_t *snap) { memcpy(onMedium.data() + (block - 1) * kBlock, snap, kBlock); return true; }
  } store{onMedium};
  constexpr unsigned kThreads = 6;
  std::vector<std::thread> threads;
  for (unsigned t = 0; t < kThreads; ++t)
    threads.emplace_back([&, t] {
      // Thread t owns the pages p with p % kThreads == t: neighbours in every bitmap byte belong to other threads.
      for (uint64_t page = kPerBitmap - 600 + t; page < kPerBitmap + 96; page += kThreads) {
        std::shared_lock<std::shared_mutex> admitted(admission);
        batch.note(ov, state, page, 1);
        noted.fetch_add(1);
      }
    });
  Block snapshot;
  unsigned fences = 0;
  for (; fences < 200; ++fences) {
    std::unique_lock<std::shared_mutex> fence(admission);
    assert(state.flush(store, [&] { return batch.publish(ov, store, snapshot.data()); }));
    assert(!batch.pendingPages() && bits == onMedium);
  }
  for (auto &thread : threads) thread.join();
  assert(state.flush(store, [&] { return batch.publish(ov, store, snapshot.data()); }));
  assert(bits == onMedium && !batch.pendingPages() && batch.publishedPages == noted.load() && ov.present == noted.load());
  uint64_t set = 0;
  for (const uint8_t byte : bits) set += static_cast<unsigned>(__builtin_popcount(byte));
  assert(set == noted.load() && noted.load() == 696);
}

// Commands per gigabyte of first touches in 128 KiB runs, and what they cost with the installed system's 2026-11-29 timings.
void model()
{
  Disk batchDisk(8192);   // 32 MiB limit here; the count per run is what matters
  batchDisk.medium.onEvent = nullptr;
  constexpr unsigned kRuns = 512;   // 64 MiB
  for (unsigned run = 0; run < kRuns; ++run) assert(batchDisk.write(100 + run * 32ULL, 32));
  assert(batchDisk.sync());
  const Medium &b = batchDisk.medium;
  assert(!b.fuaData && b.cachedBlocks == kRuns * 32 && b.fuaBitmap <= 2 * b.syncs);
  // Write-through: 2 FUA commands per run. Measured: 469-507 MB/s for the pair, 1212-1304 MB/s for a cached run at QD1.
  const double pairUs = 131072.0 / 488e6 * 1e6, cachedUs = 131072.0 / 1258e6 * 1e6, bitmapUs = 100;
  for (const double syncMs : {2.0, 40.0}) {
    const double runs = 256.0 * 1024 * 1024 / 131072;   // one 256 MiB batch
    const double us = runs * cachedUs + syncMs * 1000 + 2 * bitmapUs;
    printf("  model: 256 MiB batch, cache sync %.0f ms: %.0f MB/s at QD1 (write-through %.0f MB/s)\n", syncMs,
           256.0 * 1024 * 1024 / us, 131072.0 / pairUs);
  }
  printf("  commands for %u first-touch runs: write-through %u FUA; batch %u cached + %u syncs + %u bitmap FUA\n", kRuns, 2 * kRuns,
         kRuns, b.syncs, b.fuaBitmap);
}
}  // namespace

int main()
{
  Tally total = scripted();
  auto add = [&](const Tally &tally) { total.cuts += tally.cuts; total.images += tally.images; };
  add(threshold());
  for (unsigned seed = 1; seed <= 16; ++seed) add(randomised(seed));
  add(failures());
  negativeControls();
  concurrent();
  printf("OK batch publication: %llu power cuts, %llu recovered images, 0 with a bit over missing or stale data or a lost acknowledged "
         "write; failed sync, bitmap, data and buffer paths; 2 negative controls caught; concurrent bits\n",
         (unsigned long long) total.cuts, (unsigned long long) total.images);
  model();
}
