// SPDX-License-Identifier: BSD-2-Clause-Patent
// data-store-split (SplitDirect.h): one request with several store commands in flight, against the serial loop of DirectDisk.h.
// The store model completes a command only when its lane is ended, takes its data from the stage at that moment (a stage reused
// while its command is in flight shows as wrong bytes), has a limited number of transport slots, and refuses a synchronous command
// while a lane of the request is in flight. Random requests must give the serial loop's result byte for byte; injected failures
// must end every lane, report no byte at or after the failure, and (batch mode) set no bit there. A model of the timings follows.
#include "../BatchPublish.h"
#include "../SplitDirect.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <map>
#include <random>
#include <vector>

namespace {
using persist::kBlock;
constexpr uint64_t kPages = 1200;
const uint64_t kBitmapBlocks = persist::bitmapBlocks(kPages);
using Block = std::array<uint8_t, kBlock>;

struct Seed {
  uint64_t bytes = kPages * kBlock;
  Block pattern;
  Seed() { pattern.fill(0x5e); }
  const uint8_t *find(uint64_t page) const { return page % 3 ? pattern.data() : nullptr; }
};

struct Buffer {
  std::vector<uint8_t> data;
  size_t limit = SIZE_MAX;
  uint64_t copies = 0;
  uint64_t read(uint64_t at, void *p, uint64_t n) {
    if (at >= limit) return 0;
    if (n > limit - at) n = limit - at;
    memcpy(p, data.data() + at, n);
    return n;
  }
  uint64_t copy(uint64_t at, const void *p, uint64_t n) {
    if (at >= limit) return 0;
    if (n > limit - at) n = limit - at;
    memcpy(data.data() + at, p, n);
    ++copies;
    return n;
  }
};

struct Store {
  std::map<uint64_t, Block> blocks;      // the window as reads see it (cache included)
  DirectWriteState state;
  unsigned slots = 8;                    // transport slots this request can get
  bool neverStart = false;
  int failBegin = -1, failEnd = -1;      // the n-th begin is refused, the n-th end fails
  int begins = 0, ends = 0;
  unsigned inflight = 0, peak = 0, synchronous = 0, started = 0;
  struct Op { bool active = false, write = false; uint64_t block = 0; uint32_t n = 0; void *buffer = nullptr; } op[DirectSplit::kMaxLanes];

  void fetch(uint64_t block, uint32_t n, void *dst) {
    for (uint32_t i = 0; i < n; ++i) {
      const auto at = blocks.find(block + i);
      if (at == blocks.end()) memset(static_cast<uint8_t *>(dst) + (uint64_t) i * kBlock, 0xee, kBlock);
      else memcpy(static_cast<uint8_t *>(dst) + (uint64_t) i * kBlock, at->second.data(), kBlock);
    }
  }
  void put(uint64_t block, uint32_t n, const void *src) {
    for (uint32_t i = 0; i < n; ++i) memcpy(blocks[block + i].data(), static_cast<const uint8_t *>(src) + (uint64_t) i * kBlock, kBlock);
  }
  bool read(uint64_t block, uint32_t n, void *dst) {
    assert(!inflight);                   // never a blocking command while this request holds slots
    ++synchronous;
    fetch(block, n, dst);
    return true;
  }
  bool write(uint64_t block, uint32_t n, const void *src) { assert(!inflight); put(block, n, src); return true; }
  bool writeCached(uint64_t block, uint32_t n, const void *src) {
    assert(!inflight);
    if (state.failed()) return false;
    ++synchronous;
    state.markCached();
    put(block, n, src);
    return true;
  }
  int begin(unsigned lane, uint64_t block, uint32_t n, void *buffer, bool write) {
    assert(lane < DirectSplit::kMaxLanes && !op[lane].active);
    if (neverStart || inflight >= slots) return 0;
    if (begins++ == failBegin) return -1;
    op[lane] = {true, write, block, n, buffer};
    if (!write) memset(buffer, 0xdd, (uint64_t) n * kBlock);   // not there until the command completes
    if (++inflight > peak) peak = inflight;
    ++started;
    return 1;
  }
  bool end(unsigned lane) {
    assert(op[lane].active);
    op[lane].active = false;
    --inflight;
    if (ends++ == failEnd) return false;
    if (op[lane].write) put(op[lane].block, op[lane].n, op[lane].buffer);
    else fetch(op[lane].block, op[lane].n, op[lane].buffer);
    return true;
  }
  int beginRead(unsigned lane, uint64_t block, uint32_t n, void *dst) { return begin(lane, block, n, dst, false); }
  bool endRead(unsigned lane) { return end(lane); }
  int beginCached(unsigned lane, uint64_t block, uint32_t n, const void *src) {
    if (state.failed()) return -1;
    state.markCached();
    const int r = begin(lane, block, n, const_cast<void *>(src), true);
    if (r < 0) state.fail();
    return r;
  }
  bool endCached(unsigned lane) {
    const bool ok = end(lane);
    if (!ok) state.fail();
    return ok;
  }
  // UniXNU-piano 2026-11-29 (ufs-qos, data-store-zero-copy): the command's data straight in or out of the request's buffer at `at`;
  // every lendEvery-th run is "not lendable" (2): it must go through its stage.
  Buffer *client = nullptr;
  unsigned lendEvery = 0, lendCalls = 0, direct = 0;
  int beginAt(unsigned lane, uint64_t block, uint32_t n, uint64_t at, bool write) {
    if (lendEvery && ++lendCalls % lendEvery == 0) return 2;
    if (at >= client->limit || (uint64_t) n * kBlock > client->limit - at) return 2;   // not whole reachable pages
    const int r = begin(lane, block, n, client->data.data() + at, write);
    if (r == 1) ++direct;
    return r;
  }
  int beginReadAt(unsigned lane, uint64_t block, uint32_t n, uint64_t at) { return beginAt(lane, block, n, at, false); }
  int beginCachedAt(unsigned lane, uint64_t block, uint32_t n, uint64_t at) {
    if (state.failed()) return -1;
    state.markCached();
    const int r = beginAt(lane, block, n, at, true);
    if (r < 0) state.fail();
    return r;
  }
};

struct Disk {
  persist::Overlay ov;
  std::vector<uint8_t> bits = std::vector<uint8_t>(kBitmapBlocks * kBlock), dirty = std::vector<uint8_t>(DirectBatch::dirtyBytes(kBitmapBlocks));
  DirectBatch batch;
  Store store;
  Seed seed;
  std::vector<std::vector<uint8_t>> stages;
  uint8_t *lanes[DirectSplit::kMaxLanes] = {};

  explicit Disk(uint32_t stagePages) {
    ov.pages = kPages;
    ov.bitmap = bits.data();
    ov.active = true;
    ov.readOnly = false;
    batch.configure(dirty.data(), kBitmapBlocks, 0);
    for (unsigned k = 0; k < DirectSplit::kMaxLanes; ++k) {
      stages.emplace_back((uint64_t) stagePages * kBlock, 0xaa);
      lanes[k] = stages.back().data();
    }
  }
  // Presence and contents as an earlier boot left them.
  void populate(std::mt19937 &rng) {
    for (uint64_t page = 0; page < kPages;) {
      const uint64_t run = 1 + rng() % 90;
      const bool present = rng() % 3 != 0;
      for (uint64_t i = 0; i < run && page < kPages; ++i, ++page) {
        if (!present) continue;
        bits[page >> 3] |= uint8_t(1 << (page & 7));
        store.blocks[persist::pageBlock(kPages, page)].fill(static_cast<uint8_t>(page * 7 + 3));
      }
    }
  }
  uint64_t io(bool split, unsigned laneCount, uint32_t stagePages, bool write, uint64_t offset, Buffer &buffer, bool *error,
              bool zeroCopy = false) {
    const uint64_t length = buffer.data.size();
    DirectAdmission::Request range(offset, length, true);
    CachedOverwrite<Store> cached{ov, store};
    BatchFirstTouch<Store> touched{ov, batch, store.state, store};
    const bool overwrite = write && cached.eligible(range);
    store.client = &buffer;
    if (zeroCopy && (!write || overwrite))
      return DirectSplit::run<true>(seed, ov, store, lanes, laneCount, stagePages, write, offset, length, buffer, error, cached);
    if (zeroCopy)
      return DirectSplit::run<true>(seed, ov, store, lanes, laneCount, stagePages, write, offset, length, buffer, error, touched);
    if (split && (!write || overwrite))
      return DirectSplit::run(seed, ov, store, lanes, laneCount, stagePages, write, offset, length, buffer, error, cached);
    if (split)
      return DirectSplit::run(seed, ov, store, lanes, laneCount, stagePages, write, offset, length, buffer, error, touched);
    if (!write || overwrite)
      return directDiskIOWithPolicy(seed, ov, store, lanes[0], stagePages, write, offset, length, buffer, error, cached);
    return directDiskIOWithPolicy(seed, ov, store, lanes[0], stagePages, write, offset, length, buffer, error, touched);
  }
};

void fillBuffer(Buffer &buffer, unsigned salt)
{
  for (size_t i = 0; i < buffer.data.size(); ++i) buffer.data[i] = static_cast<uint8_t>(salt + i / kBlock * 13 + i / 512 + i);
}

constexpr uint32_t kStageChoices[] = {4, 8, 32};
struct Counts { unsigned requests = 0, splitCommands = 0, fallbacks = 0, peak = 0, failures = 0; };

void equivalence(Counts &counts)
{
  std::mt19937 rng{5};
  for (unsigned round = 0; round < 1500; ++round) {
    const uint32_t stagePages = kStageChoices[rng() % 3];
    const unsigned laneCount = 2 + rng() % 7;
    Disk serial(stagePages), split(stagePages);
    std::mt19937 fill{round};
    serial.populate(fill);
    fill.seed(round);
    split.populate(fill);
    split.store.slots = 1 + rng() % 8;
    split.store.neverStart = rng() % 11 == 0;
    for (unsigned step = 0; step < 6; ++step) {
      const bool write = rng() % 2;
      const uint64_t pages = stagePages + 1 + rng() % (9 * stagePages);
      const uint64_t first = rng() % (kPages - pages);
      Buffer a{std::vector<uint8_t>(pages * kBlock, 0x11)}, b{std::vector<uint8_t>(pages * kBlock, 0x11)};
      if (write) { fillBuffer(a, round + step); b.data = a.data; }
      bool errorA = true, errorB = true;
      const uint64_t doneA = serial.io(false, 1, stagePages, write, first * kBlock, a, &errorA);
      const uint64_t doneB = split.io(true, laneCount, stagePages, write, first * kBlock, b, &errorB);
      assert(doneA == pages * kBlock && doneB == doneA && !errorA && !errorB);
      assert(a.data == b.data && serial.store.blocks == split.store.blocks && serial.bits == split.bits);
      assert(!split.store.inflight && split.batch.pendingPages() == serial.batch.pendingPages());
      assert(split.store.peak <= laneCount && split.store.peak <= split.store.slots);
      ++counts.requests;
    }
    counts.splitCommands += split.store.started;
    counts.fallbacks += split.store.synchronous;
    if (split.store.peak > counts.peak) counts.peak = split.store.peak;
    if (split.store.neverStart) assert(!split.store.started && split.store.synchronous);
  }
}

void failures(Counts &counts)
{
  std::mt19937 rng{9};
  for (unsigned round = 0; round < 1500; ++round) {
    const uint32_t stagePages = kStageChoices[rng() % 3];
    const unsigned laneCount = 2 + rng() % 7;
    Disk disk(stagePages);
    std::mt19937 fill{round + 77};
    disk.populate(fill);
    const std::vector<uint8_t> bitsBefore = disk.bits;
    const auto blocksBefore = disk.store.blocks;
    const bool write = rng() % 2;
    const uint64_t pages = 2 * stagePages + rng() % (8 * stagePages);
    const uint64_t first = rng() % (kPages - pages);
    Buffer buffer{std::vector<uint8_t>(pages * kBlock, 0x11)};
    if (write) fillBuffer(buffer, round);
    const std::vector<uint8_t> source = buffer.data;
    const unsigned kind = rng() % 3;
    if (kind == 0) disk.store.failBegin = static_cast<int>(rng() % 6);
    else if (kind == 1) disk.store.failEnd = static_cast<int>(rng() % 6);
    else buffer.limit = (rng() % pages) * kBlock + (write ? 0 : rng() % kBlock);
    bool error = false;
    const uint64_t done = disk.io(true, laneCount, stagePages, write, first * kBlock, buffer, &error);
    assert(!disk.store.inflight && done <= pages * kBlock);
    for (const auto &op : disk.store.op) assert(!op.active);   // every lane that was started was ended
    const bool injected = disk.store.begins > disk.store.failBegin && disk.store.failBegin >= 0;
    const bool ended = disk.store.ends > disk.store.failEnd && disk.store.failEnd >= 0;
    if (injected || ended) { assert(error && done < pages * kBlock); ++counts.failures; }
    if (kind == 2) { assert(done <= buffer.limit); if (buffer.limit < pages * kBlock) { assert(done < pages * kBlock); ++counts.failures; } }
    // The reported prefix is exactly what the serial loop would have produced for it.
    if (!write) {
      Disk twin(stagePages);
      fill.seed(round + 77);
      twin.populate(fill);
      Buffer expected{std::vector<uint8_t>(pages * kBlock, 0x11)};
      bool twinError = false;
      assert(twin.io(false, 1, stagePages, false, first * kBlock, expected, &twinError) == pages * kBlock);
      assert(!memcmp(expected.data.data(), buffer.data.data(), done));
      assert(disk.bits == bitsBefore && disk.store.blocks == blocksBefore);
    } else {
      for (uint64_t i = 0; i < done / kBlock; ++i)
        assert(!memcmp(disk.store.blocks.at(persist::pageBlock(kPages, first + i)).data(), source.data() + i * kBlock, kBlock));
      // A page at or after the failure gains no bit: its run was not kept.
      for (uint64_t page = 0; page < kPages; ++page) {
        const bool before = bitsBefore[page >> 3] >> (page & 7) & 1, now = disk.bits[page >> 3] >> (page & 7) & 1;
        assert(now == before || (now && page >= first && page < first + done / kBlock));
      }
      // A page the request reported is live.
      for (uint64_t i = 0; i < done / kBlock; ++i) assert(directPagePresent(disk.ov, first + i));
    }
  }
}

// data-store-zero-copy: the same requests with the runs straight in or out of the request's buffer (some refused as not lendable,
// some without a slot, some failing): byte-identical to the serial loop, the same failure prefix rules, fewer copies.
unsigned zeroCopy(Counts &counts)
{
  std::mt19937 rng{23};
  unsigned direct = 0;
  for (unsigned round = 0; round < 1500; ++round) {
    const uint32_t stagePages = kStageChoices[rng() % 3];
    const unsigned laneCount = 2 + rng() % 7;
    Disk serial(stagePages), split(stagePages);
    std::mt19937 fill{round + 900};
    serial.populate(fill);
    fill.seed(round + 900);
    split.populate(fill);
    split.store.slots = 1 + rng() % 8;
    split.store.lendEvery = rng() % 4;
    for (unsigned step = 0; step < 6; ++step) {
      const bool write = rng() % 2;
      const uint64_t pages = stagePages + 1 + rng() % (9 * stagePages);
      const uint64_t first = rng() % (kPages - pages);
      Buffer a{std::vector<uint8_t>(pages * kBlock, 0x11)}, b{std::vector<uint8_t>(pages * kBlock, 0x11)};
      if (write) { fillBuffer(a, round + step); b.data = a.data; }
      bool errorA = true, errorB = true;
      const uint64_t doneA = serial.io(false, 1, stagePages, write, first * kBlock, a, &errorA);
      const uint64_t doneB = split.io(true, laneCount, stagePages, write, first * kBlock, b, &errorB, true);
      assert(doneA == pages * kBlock && doneB == doneA && !errorA && !errorB);
      assert(a.data == b.data && serial.store.blocks == split.store.blocks && serial.bits == split.bits);
      assert(!split.store.inflight && split.batch.pendingPages() == serial.batch.pendingPages());
      ++counts.requests;
    }
    direct += split.store.direct;
    // A failing end of a direct run: the reported prefix ends before it, every lane ended.
    Disk bad(stagePages);
    fill.seed(round + 900);
    bad.populate(fill);
    bad.store.failEnd = static_cast<int>(rng() % 5);
    const uint64_t pages = 2 * stagePages + rng() % (6 * stagePages), first = rng() % (kPages - pages);
    Buffer c{std::vector<uint8_t>(pages * kBlock, 0x11)};
    bool error = false;
    const uint64_t done = bad.io(true, laneCount, stagePages, false, first * kBlock, c, &error, true);
    for (const auto &op : bad.store.op) assert(!op.active);
    if (bad.store.ends > bad.store.failEnd) { assert(error && done < pages * kBlock); ++counts.failures; }
  }
  assert(direct > 0);
  return direct;
}

// Requests the split leaves to the serial loop.
void eligibility()
{
  assert(!DirectSplit::worthwhile(0, 32 * kBlock, 32, 8));        // one run
  assert(DirectSplit::worthwhile(0, 33 * kBlock, 32, 8));
  assert(!DirectSplit::worthwhile(512, 64 * kBlock, 32, 8));      // not whole pages
  assert(!DirectSplit::worthwhile(0, 64 * kBlock + 512, 32, 8));
  assert(!DirectSplit::worthwhile(0, 64 * kBlock, 32, 1));        // no extra stage
  Disk disk(32);
  Buffer buffer{std::vector<uint8_t>(64 * kBlock + 512)};
  bool error = true;
  CachedOverwrite<Store> view{disk.ov, disk.store};
  assert(!DirectSplit::run(disk.seed, disk.ov, disk.store, disk.lanes, 8, 32, false, 0, buffer.data.size(), buffer, &error, view));
  assert(!disk.store.started && !buffer.copies);
}

// Virtual time. A command's data moves at the device's sustained rate through one pipe shared by the commands in flight, and no
// command completes sooner than the single-command latency; the caller copies each run to or from the request buffer.
// Calibration (installed system, 2026-11-29): QD1 128 KiB read 124 us and cached write 100 us per run including the copy;
// QD8 3350 MB/s read, 3000 MB/s write. The copy rate is an assumption (10 GB/s).
struct Timing {
  double now = 0, pipeFree = 0, rate, floorUs, copyRate = 10e9;
  double done[DirectSplit::kMaxLanes] = {};
  void begin(unsigned lane, uint64_t bytes) {
    const double start = pipeFree > now ? pipeFree : now;
    pipeFree = start + bytes / rate * 1e6;
    done[lane] = pipeFree > now + floorUs ? pipeFree : now + floorUs;
  }
  void end(unsigned lane) { if (done[lane] > now) now = done[lane]; }
  void copy(uint64_t bytes) { now += bytes / copyRate * 1e6; }
};
struct TimedStore {
  Timing &t;
  bool read(uint64_t, uint32_t n, void *) { t.begin(0, (uint64_t) n * kBlock); t.end(0); return true; }
  bool writeCached(uint64_t, uint32_t n, const void *) { t.begin(0, (uint64_t) n * kBlock); t.end(0); return true; }
  int beginRead(unsigned lane, uint64_t, uint32_t n, void *) { t.begin(lane, (uint64_t) n * kBlock); return 1; }
  bool endRead(unsigned lane) { t.end(lane); return true; }
  int beginCached(unsigned lane, uint64_t, uint32_t n, const void *) { t.begin(lane, (uint64_t) n * kBlock); return 1; }
  bool endCached(unsigned lane) { t.end(lane); return true; }
};
struct TimedBuffer {
  Timing &t;
  uint64_t read(uint64_t, void *, uint64_t n) { t.copy(n); return n; }
  uint64_t copy(uint64_t, const void *, uint64_t n) { t.copy(n); return n; }
};

double modelled(bool write, unsigned laneCount, uint32_t stagePages, uint64_t bytes)
{
  Timing timing;
  timing.rate = write ? 3000e6 : 3350e6;
  timing.floorUs = (write ? 100.0 : 124.0) - 131072 / timing.copyRate * 1e6;
  if (stagePages > 32) timing.floorUs += (stagePages - 32) * 4096.0 / timing.rate * 1e6 / 4;   // a longer command: unmeasured, a guess
  persist::Overlay ov;
  std::vector<uint8_t> bits((kBitmapBlocks + 1) * kBlock, 0xff);
  const uint64_t pages = bytes / kBlock;
  ov.pages = pages;
  ov.bitmap = bits.data();
  ov.active = true;
  ov.readOnly = false;
  struct Big { uint64_t bytes; const uint8_t *find(uint64_t) const { return nullptr; } } seed{bytes};
  TimedStore store{timing};
  TimedBuffer buffer{timing};
  CachedOverwrite<TimedStore> cached{ov, store};
  std::vector<std::vector<uint8_t>> stages(DirectSplit::kMaxLanes, std::vector<uint8_t>((uint64_t) stagePages * kBlock));
  uint8_t *lanes[DirectSplit::kMaxLanes];
  for (unsigned k = 0; k < DirectSplit::kMaxLanes; ++k) lanes[k] = stages[k].data();
  bool error = false;
  const uint64_t done = laneCount > 1
    ? DirectSplit::run(seed, ov, store, lanes, laneCount, stagePages, write, 0, bytes, buffer, &error, cached)
    : directDiskIOWithPolicy(seed, ov, store, lanes[0], stagePages, write, 0, bytes, buffer, &error, cached);
  assert(done == bytes && !error);
  return bytes / timing.now;   // bytes per microsecond = MB/s
}
}  // namespace

int main()
{
  Counts counts;
  equivalence(counts);
  failures(counts);
  const unsigned direct = zeroCopy(counts);
  eligibility();
  printf("OK split: %u requests byte-identical to the serial loop (%u split commands, peak %u in flight, %u synchronous fallbacks); "
         "%u injected failures: every lane ended, nothing reported or published at or after the failure\n",
         counts.requests, counts.splitCommands, counts.peak, counts.fallbacks, counts.failures);
  printf("  zero copy: %u runs straight in or out of the request's pages, byte-identical, not-lendable runs through their stage\n", direct);
  const uint64_t request = 4ULL << 20;
  printf("  model, one 4 MiB request (128 KiB runs), MB/s by commands in flight:\n");
  for (const bool write : {false, true}) {
    printf("    %s", write ? "cached write" : "read        ");
    for (const unsigned lanesInFlight : {1U, 2U, 4U, 8U}) printf("  %u: %4.0f", lanesInFlight, modelled(write, lanesInFlight, 32, request));
    printf("\n");
  }
  assert(modelled(false, 1, 32, request) > 1000 && modelled(false, 1, 32, request) < 1120);   // the calibration point
  assert(modelled(false, 8, 32, request) > 2 * modelled(false, 1, 32, request));
}
