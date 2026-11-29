// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the Data overlay and real UFS command code with separate CPU, DMA and durable views.
#include "UfsModel.h"
#include "../../NativeRamBlock/BatchPublish.h"
#include "../../NativeRamBlock/SplitDirect.h"
#include "../StoreWindow.h"
#include <map>

namespace {
using persist::kBlock;
constexpr uint32_t kLargeBytes = kDirectLargeStagePages * kBlock;
constexpr uint32_t kBitmapPages = 8 * kBlock;
constexpr uint64_t kPages = kBitmapPages + 1024 + 1;
const uint64_t kBlocks = persist::windowBlocks (kPages);
const uint64_t kFirst = UINT32_MAX - kBlocks + 1;
const uint8_t kDigest[32] = {0x65};
using Block = std::array<uint8_t, kBlock>;
static_assert (kLargeBytes == kXferMax && kDirectStagePages * kBlock == kDataMax);
constexpr uintptr_t kStageOffset = 512 * 1024;
static_assert (kStageOffset + kLargeBytes + 1 < sizeof (memory));
uint8_t *const stage = memory + kStageOffset;
unsigned dmaRunPages = 0, unreachablePage = UINT32_MAX;

uint64_t mapStage (const uint8_t *address)
{
  const uintptr_t offset = reinterpret_cast<uintptr_t> (address) - reinterpret_cast<uintptr_t> (stage);
  if (offset >= kLargeBytes || offset % kBlock) return 0;
  const unsigned page = static_cast<unsigned> (offset / kBlock);
  if (page == unreachablePage) return 0;
  return gHost.phys + kDmaBytes + uint64_t (page + page / dmaRunPages) * kBlock;
}

void setupDma (unsigned runPages, unsigned unreachable = UINT32_MAX)
{
  dmaRunPages = runPages;
  unreachablePage = unreachable;
  gTestDmaMap = mapStage;
  m.stageDevice.resize (2 * kLargeBytes, 0xcc);
}

struct Medium {
  std::map<uint64_t, Block> stable, cached;
  unsigned writes = 0, reads = 0, syncs = 0;
  unsigned failWrite = 0, durablePrefix = 0;
  Fault writeFault = Fault::Residual;

  Medium () {
    stable[kFirst - 1].fill (0x91);
    stable[kFirst + kBlocks].fill (0x19);
  }
  void connect () {
    reset ();
    setupDma (4);  // every 16 KiB kernel page separated by a physical gap
    cached.clear ();
    reads = writes = syncs = 0;
    failWrite = 0;
    writeFault = Fault::Residual;
    m.onBlockCommand = [this] (uint8_t lun, const uint8_t *cdb, uint8_t *payload) {
      assert (lun == 0);
      if (cdb[0] == 0x35) {
        assert (std::all_of (cdb + 1, cdb + 10, [] (uint8_t x) { return x == 0; }));
        for (const auto &[at, block] : cached) stable[at] = block;
        cached.clear ();
        ++syncs;
        return;
      }
      const uint64_t lba = loadBe32 (cdb + 2);
      const uint32_t count = uint32_t (cdb[7]) << 8 | cdb[8];
      assert ((StoreWindow{kFirst, kBlocks}.contains (lba - kFirst, count)));
      if (cdb[0] == 0x28) {
        static constexpr Block zero{};
        ++reads;
        for (uint32_t i = 0; i < count; ++i) {
          const auto pending = cached.find (lba + i), durable = stable.find (lba + i);
          const auto &block = pending != cached.end () ? pending->second : durable != stable.end () ? durable->second : zero;
          memcpy (payload + i * kBlock, block.data (), kBlock);
        }
        return;
      }
      assert (cdb[0] == 0x2a && (cdb[1] == 0 || cdb[1] == 8));
      const bool fua = cdb[1] == 8;
      const bool fail = ++writes == failWrite;
      const unsigned transferred = fail ? durablePrefix : count;
      assert (transferred <= count);
      for (unsigned i = 0; i < transferred; ++i) {
        memcpy ((fua ? stable : cached)[lba + i].data (), payload + i * kBlock, kBlock);
        if (fua) cached.erase (lba + i);
      }
      if (fail) m.fault = writeFault;
    };
    assert (hostStoreOpen (kFirst, kBlocks));
  }
  void checkGuards () const {
    Block before, after;
    before.fill (0x91);
    after.fill (0x19);
    assert (stable.at (kFirst - 1) == before && stable.at (kFirst + kBlocks) == after);
  }
};

struct Store {
  bool live = false;
  unsigned bitmapPublications = 0;
  DirectWriteState state;
  bool read (uint64_t rel, uint32_t blocks, void *out) {
    return StoreWindow{kFirst, kBlocks}.contains (rel, blocks) &&
           hostRead4k (0, kFirst + rel, blocks, out, &live) == kIOReturnSuccess;
  }
  bool put (uint64_t rel, uint32_t blocks, const void *in, bool fua) {
    if (!StoreWindow{kFirst, kBlocks}.contains (rel, blocks) || state.failed ()) return false;
    if (!fua) state.markCached ();
    if (hostWrite4k (0, kFirst + rel, blocks, in, fua, &live) == kIOReturnSuccess) return true;
    state.fail ();
    return false;
  }
  bool write (uint64_t rel, uint32_t blocks, const void *in) { return put (rel, blocks, in, true); }
  bool writeCached (uint64_t rel, uint32_t blocks, const void *in) { return put (rel, blocks, in, false); }
  bool sync () { return hostSyncCache () == kIOReturnSuccess; }
  void published (uint64_t) { ++bitmapPublications; }
};

struct Buffer {
  std::vector<uint8_t> data;
  size_t limit;
  explicit Buffer (size_t bytes) : data (bytes, 0xe5), limit (bytes) {}
  size_t read (size_t at, void *dst, size_t bytes) {
    assert (at <= data.size () && bytes <= data.size () - at);
    bytes = std::min (bytes, at < limit ? limit - at : 0);
    memcpy (dst, data.data () + at, bytes);
    return bytes;
  }
  size_t copy (size_t at, const void *src, size_t bytes) {
    assert (at <= data.size () && bytes <= data.size () - at);
    bytes = std::min (bytes, at < limit ? limit - at : 0);
    memcpy (data.data () + at, src, bytes);
    return bytes;
  }
  void fill (unsigned salt) {
    for (size_t i = 0; i < data.size (); ++i) data[i] = uint8_t (salt + i / kBlock * 7 + i / 256 + i);
  }
};

struct Seed {
  uint64_t bytes = kPages * kBlock;
  Block pattern;
  Seed () { pattern.fill (0x34); }
  const uint8_t *find (uint64_t page) const { return page % 2 ? pattern.data () : nullptr; }
};

struct SerialEnv {
  void lock () { assert (false); }
  void unlock () { assert (false); }
  void lockCommit () { assert (false); }
  void unlockCommit () { assert (false); }
};

struct Disk {
  persist::Overlay overlay;
  DirectCommitQueue commits;
  Store store;
  Seed seed;
  std::array<uint8_t, 2 * kBlock> bits{};
  bool error = false;

  persist::Open open (bool readOnly = false, const uint8_t *digest = kDigest,
                      uint64_t bind = kFirst, uint32_t replace = 0) {
    return overlay.open (store, kPages, digest, readOnly, bits.data (), false, replace, bind, kFirst);
  }
  uint64_t io (bool write, uint64_t offset, Buffer &buffer, uint32_t pages = kDirectLargeStagePages) {
    SerialEnv env;
    ConcurrentDirect<SerialEnv, Store> policy{overlay, commits, env, store, stage, true};
    return directDiskIOWithPolicy (seed, overlay, store, stage, pages, write, offset, buffer.data.size (), buffer, &error, policy);
  }
  void cachedWrite (uint64_t offset, Buffer &buffer) {
    DirectAdmission::Request range (offset, buffer.data.size (), true);
    CachedOverwrite<Store> cached{overlay, store};
    assert (cached.eligible (range));
    assert (directDiskIOWithPolicy (seed, overlay, store, stage, kDirectLargeStagePages, true, offset,
                                    buffer.data.size (), buffer, &error, cached) == buffer.data.size () && !error);
  }
};

void checkPrds (Medium &medium)
{
  constexpr unsigned pages = kDirectLargeStagePages;
  Buffer expected (kLargeBytes);
  expected.fill (0x27);
  const auto lba = kFirst + persist::pageBlock (kPages, 0);
  for (const unsigned runPages : {pages, 4U, 1U, 0U}) {
    medium.connect ();
    setupDma (runPages ? runPages : pages);
    gZeroCopy = runPages != 0;
    memcpy (stage, expected.data.data (), kLargeBytes);
    bool live = true;
    assert (hostWrite4k (0, lba, pages, stage, true, &live) == kIOReturnSuccess && !live);
    const unsigned commands = runPages > 1 ? 1 : pages / kDirectStagePages;
    const unsigned entries = runPages == 4 ? kMaxPrds : runPages == pages ? kLargeBytes / kPrdMax :
                             runPages == 1 ? kDirectStagePages : 1;
    assert (medium.writes == commands && m.lastPrds.size () == entries);
    unsigned page = pages - pages / commands;
    for (const auto prd : m.lastPrds) {
      assert (prd.addr == (runPages ? mapStage (stage + page * kBlock) : gHost.phys + ufsSlotDataOffset (0)));
      assert (prd.bytes == kLargeBytes / commands / entries);
      page += prd.bytes / kBlock;
    }
    memset (stage, 0, kLargeBytes);
    assert (hostRead4k (0, lba, pages, stage, &live) == kIOReturnSuccess && !live);
    assert (medium.reads == commands && std::equal (expected.data.begin (), expected.data.end (), stage));
  }
  medium.connect ();
  // A single unreachable tail page makes the full PRDT ineligible. The first
  // seven chunks may still use DMA, while the last chunk uses the slot bounce.
  setupDma (pages, pages - 1);
  assert (hostRead4k (0, lba, pages, stage) == kIOReturnSuccess);  // untracked always bounces
  assert (medium.reads == 8);
  bool live = true;
  assert (hostRead4k (0, lba, pages, stage, &live) == kIOReturnSuccess && !live);
  assert (medium.reads == 16 && m.lastPrds.size () == 1 && m.lastPrds[0].addr == gHost.phys + ufsSlotDataOffset (0));
  assert (std::equal (expected.data.begin (), expected.data.end (), stage));
  assert (hostRead4k (0, lba, pages, stage + 1, &live) == kIOReturnSuccess && !live);
  assert (medium.reads == 24 && std::equal (expected.data.begin (), expected.data.end (), stage + 1));
  assert (hostWrite4k (0, lba, pages, stage + 1, false, &live) == kIOReturnSuccess && !live && medium.writes == 8);
  const unsigned submitted = m.doorbells;
  assert (hostWrite4k (0, UINT32_MAX, 2, stage, true, &live) == kIOReturnBadArgument);
  assert (hostWrite4k (1, lba, pages, stage, true, &live) == kIOReturnBadArgument);
  assert (hostWrite4k (0, lba, pages + 1, stage, true, &live) == kIOReturnBadArgument);
  assert (hostWrite4k (0, kFirst - 1, pages, stage, true, &live) == kIOReturnBadArgument);
  assert (m.doorbells == submitted && !live);
  medium.checkGuards ();
}

void checkCoalescing ()
{
  Medium medium;
  medium.connect ();
  Disk disk;
  assert (disk.open () == persist::Open::Fresh);
  // An aligned 4 MiB extent, leaving a seed hole before and after it.
  constexpr uint64_t offset = kBlock;
  Buffer expected (4 * kLargeBytes), out (expected.data.size ());
  expected.fill (0x6d);
  assert (disk.io (true, offset, expected) == expected.data.size () && !disk.error);
  assert (disk.overlay.present == 1024);
  for (unsigned pages : {kDirectStagePages, kDirectLargeStagePages}) {
    const unsigned commands = 1024 / pages;
    unsigned before = medium.writes;
    assert (disk.io (true, offset, expected, pages) == expected.data.size () && !disk.error);
    assert (medium.writes - before == commands);
    before = medium.reads;
    assert (disk.io (false, offset, out, pages) == out.data.size () && out.data == expected.data && !disk.error);
    assert (medium.reads - before == commands);
  }
  // Cross two partial pages with a full stage between them.
  Buffer patch (kLargeBytes + kBlock);
  patch.fill (0x13);
  const uint64_t skip = 512;
  assert (disk.io (true, offset + skip, patch) == patch.data.size () && !disk.error);
  std::copy (patch.data.begin (), patch.data.end (), expected.data.begin () + skip);
  const unsigned before = medium.writes;
  patch.limit = 512;
  assert (!disk.io (true, offset, patch) && !disk.error && before == medium.writes);
  out.limit = kLargeBytes + 512;
  assert (disk.io (false, offset, out) == out.limit && !disk.error);
  assert (std::equal (out.data.begin (), out.data.begin () + out.limit, expected.data.begin ()));
  out.limit = out.data.size ();
  assert (disk.io (false, offset, out) == out.data.size () && out.data == expected.data && !disk.error);
  Buffer withHoles (out.data.size () + 2 * kBlock);
  assert (disk.io (false, 0, withHoles) == withHoles.data.size () && !disk.error);
  assert (std::all_of (withHoles.data.begin (), withHoles.data.begin () + kBlock, [] (uint8_t x) { return x == 0; }));
  assert (std::equal (expected.data.begin (), expected.data.end (), withHoles.data.begin () + kBlock));
  assert (std::all_of (withHoles.data.end () - kBlock, withHoles.data.end (), [] (uint8_t x) { return x == 0x34; }));

  const auto durable = medium.stable;
  expected.fill (0x88);
  const unsigned written = medium.writes, synced = medium.syncs;
  disk.cachedWrite (offset, expected);
  assert (medium.writes - written == 4 && medium.stable == durable && medium.syncs == synced && disk.store.state.dirty ());
  assert (disk.io (false, offset, out) == out.data.size () && out.data == expected.data);
  assert (disk.store.state.fence (false, [&] { return disk.store.state.flush (disk.store); }));
  assert (medium.cached.empty () && medium.syncs == synced + 1 && !disk.store.state.dirty ());
  medium.connect ();
  Disk reboot;
  assert (reboot.open () == persist::Open::Resumed);
  assert (reboot.io (false, offset, out) == out.data.size () && out.data == expected.data && !reboot.error);
  const auto stable = medium.stable;
  uint8_t wrongSeed[32] = {1};
  Disk wrong;
  assert (wrong.open (false, wrongSeed) == persist::Open::Kept);
  assert (wrong.open (false, kDigest, kFirst - 1, 1) == persist::Open::Failed);
  assert (wrong.open (true) == persist::Open::Resumed && !wrong.io (true, offset, expected));
  assert (medium.stable == stable && !medium.writes);
  medium.checkGuards ();
}

void checkVisible (Disk &disk, uint64_t start, const Buffer &expected, unsigned present)
{
  assert (disk.overlay.present == present);
  Buffer out (expected.data.size ());
  assert (disk.io (false, start * kBlock, out) == out.data.size () && !disk.error);
  for (unsigned i = 0; i < kDirectLargeStagePages; ++i) {
    assert (disk.overlay.has (start + i) == (i < present));
    for (unsigned byte = 0; byte < kBlock; ++byte) {
      const auto at = i * kBlock + byte;
      assert (out.data[at] == (i < present ? expected.data[at] : (start + i) % 2 ? 0x34 : 0));
    }
  }
}

void checkCuts ()
{
  constexpr unsigned half = kDirectLargeStagePages / 2;
  constexpr uint64_t start = kBitmapPages - half, offset = start * kBlock;
  Buffer expected (kLargeBytes);
  expected.fill (0x97);
  // Loss during data (including a full write with a residual), publication of
  // the first bitmap block, publication of the second, and successful completion.
  struct Cut { unsigned command, prefix, present; };
  for (const auto cut : {Cut{1, 0, 0}, Cut{1, 1, 0}, Cut{1, half, 0}, Cut{1, 256, 0}, Cut{2, 0, 0},
                         Cut{2, 1, half}, Cut{3, 0, half}, Cut{3, 1, 256}, Cut{0, 0, 256}}) {
    Medium medium;
    medium.connect ();
    Disk disk;
    assert (disk.open () == persist::Open::Fresh);
    medium.failWrite = cut.command ? medium.writes + cut.command : 0;
    medium.durablePrefix = cut.prefix;
    const auto actual = disk.io (true, offset, expected);
    assert (actual == (cut.command ? 0 : kLargeBytes) && disk.error == (cut.command != 0));
    assert (!disk.store.live);
    if (cut.command) assert (disk.store.state.failed () && gHost.poisoned);
    const unsigned published = !cut.command ? kDirectLargeStagePages : cut.command == 3 ? half : 0;
    assert (disk.overlay.present == published);
    medium.connect ();
    Disk reboot;
    assert (reboot.open () == persist::Open::Resumed);
    checkVisible (reboot, start, expected, cut.present);
    medium.checkGuards ();
  }
}

void checkSerialBitmapFailure ()
{
  constexpr unsigned half = kDirectLargeStagePages / 2;
  constexpr uint64_t start = kBitmapPages - half;
  Buffer expected (kLargeBytes);
  expected.fill (0x72);
  for (const unsigned runPages : {4U, 1U, 0U}) {
    for (const Fault fault : {Fault::CheckCondition, Fault::Timeout}) {
      for (unsigned failedBlock = 0; failedBlock < 2; ++failedBlock) {
        Medium medium;
        medium.connect ();
        Disk disk;
        assert (disk.open () == persist::Open::Fresh);
        setupDma (runPages ? runPages : 4);
        gZeroCopy = runPages != 0;
        const unsigned dataCommands = runPages == 4 ? 1 : kDirectLargeStagePages / kDirectStagePages;
        const unsigned beforeFailure = m.doorbells + dataCommands + failedBlock;
        if (fault == Fault::Timeout) {
          m.onCache = [&] (bool clean, uint64_t, uint64_t bytes) {
            if (clean && bytes == kBlock && m.doorbells == beforeFailure) m.fault = fault;
          };
        } else {
          medium.failWrite = medium.writes + dataCommands + failedBlock + 1;
          medium.writeFault = fault;
        }
        assert (!disk.io (true, start * kBlock, expected) && disk.error && disk.store.state.failed ());
        assert (m.doorbells == beforeFailure + 1);
        const unsigned published = failedBlock * half;
        assert (disk.overlay.present == published && disk.store.bitmapPublications == failedBlock);
        assert (disk.store.live == (fault == Fault::Timeout && runPages != 0));
        if (fault == Fault::Timeout) assertQuarantined ();
        else {
          assert (!gHost.poisoned);
          m.fault = Fault::None;
          checkVisible (disk, start, expected, published);
        }
        medium.connect ();
        Disk reboot;
        assert (reboot.open () == persist::Open::Resumed);
        checkVisible (reboot, start, expected, published);
        medium.checkGuards ();
      }
    }
  }
}

void checkFailures ()
{
  for (bool write : {false, true}) {
    for (Fault fault : {Fault::Residual, Fault::Ocs, Fault::CheckCondition, Fault::Fatal, Fault::Timeout}) {
      Medium medium;
      medium.connect ();
      Disk disk;
      assert (disk.open () == persist::Open::Fresh);
      Buffer initialized (2 * kLargeBytes);
      initialized.fill (0x67);
      assert (disk.io (true, 0, initialized) == initialized.data.size ());
      const unsigned doorbells = m.doorbells;
      m.onCache = [&] (bool clean, uint64_t address, uint64_t bytes) {
        if (clean && address == gHost.phys + kStageOffset && bytes == kLargeBytes && m.doorbells == doorbells + 1)
          m.fault = fault;
      };
      Buffer io (initialized.data.size ());
      if (write) io.fill (0x98);
      assert (disk.io (write, 0, io) == kLargeBytes && disk.error && m.doorbells == doorbells + 2);
      const bool live = fault == Fault::Fatal || fault == Fault::Timeout;
      assert (disk.store.live == live);
      if (live) assertQuarantined ();
      if (write) assert (disk.store.state.failed ());
      else {
        assert (std::equal (io.data.begin (), io.data.begin () + kLargeBytes, initialized.data.begin ()));
        assert (std::all_of (io.data.begin () + kLargeBytes, io.data.end (), [] (uint8_t x) { return x == 0xe5; }));
      }
      medium.checkGuards ();
    }
  }
}

void checkSplitFailures ()
{
  for (bool write : {false, true}) {
    for (bool mapped : {false, true}) {
      Medium medium;
      medium.connect ();
      Disk disk;
      assert (disk.open () == persist::Open::Fresh);
      Buffer io (kLargeBytes);
      if (write) io.fill (0x63);
      else {
        Buffer initial (kLargeBytes);
        initial.fill (0x95);
        assert (disk.io (true, 0, initial) == kLargeBytes);
      }
      // A fully fragmented 4 KiB mapping spills the PRDT and is retried in
      // 128 KiB chunks. Repeat with those chunks using the slot bounce.
      setupDma (1);
      gZeroCopy = mapped;
      const unsigned first = m.doorbells, present = static_cast<unsigned> (disk.overlay.present);
      m.onCache = [&] (bool clean, uint64_t, uint64_t bytes) {
        if (clean && bytes == kDataMax && m.doorbells == first + 1) m.fault = Fault::Timeout;
      };
      assert (!disk.io (write, 0, io) && disk.error && m.doorbells == first + 2);
      assert (disk.store.live == mapped && disk.overlay.present == present);
      if (write) assert (disk.store.state.failed ());
      else assert (std::all_of (io.data.begin (), io.data.end (), [] (uint8_t x) { return x == 0xe5; }));
      assertQuarantined ();
      medium.connect ();
      Disk reboot;
      assert (reboot.open () == persist::Open::Resumed && reboot.overlay.present == present);
      medium.checkGuards ();
    }
  }
}
} // namespace

// data-store-split's transport half: hostStoreBegin/hostStoreEnd keep several commands of one caller on separate slots, each from
// its own part of the stage; with no slot, or a stage the controller cannot reach, nothing starts.
void checkTwoPhase ()
{
  Medium medium;
  constexpr unsigned lanes = 8, pages = kDirectStagePages;
  const auto lba = kFirst + persist::pageBlock (kPages, 0);
  Buffer expected (kLargeBytes);
  expected.fill (0x51);
  medium.connect ();
  memcpy (stage, expected.data.data (), kLargeBytes);
  UfsStoreOp ops[lanes];
  for (unsigned k = 0; k < lanes; ++k)
    assert (hostStoreBegin (ops[k], lba + k * pages, pages, stage + k * pages * kBlock, true, k % 2) == kIOReturnSuccess);
  assert (gSlotsBusy == lanes && gSlotsPeak == lanes && medium.writes == lanes);
  for (unsigned k = 0; k < lanes; ++k)
    for (unsigned j = 0; j < k; ++j) assert (ops[k].slot.index != ops[j].slot.index);
  for (unsigned k = lanes; k--;) {
    bool live = true;
    assert (hostStoreEnd (ops[k], &live) == kIOReturnSuccess && !live);
  }
  // Odd lanes asked for FUA, even lanes went through the cache.
  assert (!gSlotsBusy && medium.cached.size () == lanes / 2 * pages && medium.stable.count (lba + pages) && !medium.stable.count (lba));
  memset (stage, 0, kLargeBytes);
  for (unsigned k = 0; k < lanes; ++k)
    assert (hostStoreBegin (ops[k], lba + k * pages, pages, stage + k * pages * kBlock, false, false) == kIOReturnSuccess);
  assert (gSlotsBusy == lanes && medium.reads == lanes);
  for (unsigned k = 0; k < lanes; ++k) {
    bool live = true;
    assert (hostStoreEnd (ops[k], &live) == kIOReturnSuccess && !live);
  }
  assert (!gSlotsBusy && std::equal (expected.data.begin (), expected.data.end (), stage));

  // Two pooled slots: the third command does not start and nothing is rung for it. A held queue starts nothing either.
  ufs_test_slots (3);
  const unsigned doorbells = m.doorbells;
  assert (hostStoreBegin (ops[0], lba, pages, stage, false, false) == kIOReturnSuccess);
  assert (hostStoreBegin (ops[1], lba + pages, pages, stage + pages * kBlock, false, false) == kIOReturnSuccess);
  assert (hostStoreBegin (ops[2], lba + 2 * pages, pages, stage + 2 * pages * kBlock, false, false) == kIOReturnBusy);
  assert (m.doorbells == doorbells + 2 && gSlotsBusy == 2);
  bool live = true;
  assert (hostStoreEnd (ops[0], &live) == kIOReturnSuccess && hostStoreEnd (ops[1], &live) == kIOReturnSuccess && !gSlotsBusy);
  gHostHeld = true;
  assert (hostStoreBegin (ops[0], lba, pages, stage, false, false) == kIOReturnBusy && !gSlotsBusy);
  gHostHeld = false;
  // A stage page the controller cannot reach, a range outside the write window, more than one command's worth.
  medium.connect ();
  setupDma (4, 3);
  assert (hostStoreBegin (ops[0], lba, pages, stage, true, false) == kIOReturnBusy && !medium.writes && !gSlotsBusy);
  setupDma (4);
  assert (hostStoreBegin (ops[0], kFirst - 1, 2, stage, true, false) == kIOReturnBadArgument);
  assert (hostStoreBegin (ops[0], kFirst + kBlocks - 1, 2, stage, true, false) == kIOReturnBadArgument);
  assert (hostStoreBegin (ops[0], lba, kXferMax / kBlock + 1, stage, false, false) == kIOReturnBadArgument && !m.doorbells);

  // BUSY is retried on the same slot when the command is collected.
  for (Fault fault : {Fault::Busy, Fault::TaskSetFull}) {
    medium.connect ();
    memcpy (stage, expected.data.data (), kLargeBytes);
    m.fault = fault;
    m.busyLeft = 3;
    assert (hostStoreBegin (ops[0], lba, pages, stage, true, true) == kIOReturnSuccess && !medium.writes);
    assert (hostStoreEnd (ops[0], &live) == kIOReturnSuccess && !live && medium.writes == 1 && !gSlotsBusy && m.doorbells == 4);
    assert (!memcmp (medium.stable.at (lba).data (), stage, kBlock));
  }
  // A command that never completes: the stage stays the controller's, the transport is quarantined, the other lane still ends.
  for (Fault fault : {Fault::Timeout, Fault::Fatal}) {
    medium.connect ();
    assert (hostStoreBegin (ops[0], lba, pages, stage, false, false) == kIOReturnSuccess);
    m.fault = fault;
    assert (hostStoreBegin (ops[1], lba + pages, pages, stage + pages * kBlock, false, false) == kIOReturnSuccess);
    bool first = true, second = false;
    assert (hostStoreEnd (ops[1], &second) != kIOReturnSuccess && second);
    (void) hostStoreEnd (ops[0], &first);
    assert (!gSlotsBusy);
    assertQuarantined ();
    assert (hostStoreBegin (ops[0], lba, pages, stage, false, false) != kIOReturnSuccess);
  }
  medium.checkGuards ();
}

// UniXNU-piano 2026-11-29 (ufs-qos, data-store-zero-copy): hostStoreBeginPages / hostStoreEndPages: commands straight from and into a
// client's pages (here the stage, through its physical pages), the flush before each command and after a read, nothing copied;
// pages the stream cannot reach are not lendable (nothing rung), no slot is kIOReturnBusy, BUSY is retried with a new flush, and a
// command that never completes leaves its pages unflushed (the caller keeps them wired).
void checkPages ()
{
  Medium medium;
  constexpr unsigned lanes = 4, pages = kDirectStagePages;
  const auto lba = kFirst + persist::pageBlock (kPages, 0);
  Buffer expected (lanes * pages * kBlock);
  expected.fill (0x63);
  medium.connect ();
  std::vector<bool> dirty (kLargeBytes / kBlock, false);
  unsigned flushes = 0;
  struct Seg {
    uint64_t base;
    uint64_t operator() (uint64_t at, uint64_t *length) { const uint64_t a = mapStage (stage + base + at); *length = a ? kBlock : 0; return a; }
  };
  // Clean and invalidate by physical address: a dirty CPU page goes to the device first, then the CPU view is the device's.
  auto flush = [&] (const UfsPrd *prd, unsigned prds) {
    ++flushes;
    for (unsigned i = 0; i < prds; ++i)
      for (uint64_t off = 0; off < prd[i].bytes; off += kBlock)
        for (unsigned p = 0; p < kLargeBytes / kBlock; ++p)
          if (mapStage (stage + uint64_t (p) * kBlock) == prd[i].addr + off) {
            if (dirty[p]) { cacheCivac (stage + uint64_t (p) * kBlock, kBlock); dirty[p] = false; }
            cacheInvalidate (stage + uint64_t (p) * kBlock, kBlock);
          }
  };
  memcpy (stage, expected.data.data (), expected.data.size ());
  std::fill (dirty.begin (), dirty.end (), true);
  UfsStoreOp ops[lanes];
  bool notLendable = true, live = true;
  for (unsigned k = 0; k < lanes; ++k) {
    Seg seg { uint64_t (k) * pages * kBlock };
    assert (hostStoreBeginPages (ops[k], lba + k * pages, pages, seg, flush, UINT64_MAX, true, false, false, &notLendable) ==
            kIOReturnSuccess && !notLendable && ops[k].pages);
  }
  assert (flushes == lanes && medium.writes == lanes && gSlotsBusy == lanes);
  for (unsigned k = 0; k < lanes; ++k) { Seg seg { uint64_t (k) * pages * kBlock }; assert (hostStoreEndPages (ops[k], seg, flush, UINT64_MAX, &live) == kIOReturnSuccess && !live); }
  assert (flushes == lanes && !gSlotsBusy);                                       // a write needs no flush after
  // Read them back into zeroed (dirty) pages: a flush before and one after each, the data the device wrote.
  memset (stage, 0, expected.data.size ());
  std::fill (dirty.begin (), dirty.end (), true);
  for (unsigned k = 0; k < lanes; ++k) {
    Seg seg { uint64_t (k) * pages * kBlock };
    assert (hostStoreBeginPages (ops[k], lba + k * pages, pages, seg, flush, UINT64_MAX, false, false, false, &notLendable) ==
            kIOReturnSuccess);
  }
  for (unsigned k = 0; k < lanes; ++k) { Seg seg { uint64_t (k) * pages * kBlock }; assert (hostStoreEndPages (ops[k], seg, flush, UINT64_MAX, &live) == kIOReturnSuccess && !live); }
  assert (flushes == 3 * lanes && medium.reads == lanes && std::equal (expected.data.begin (), expected.data.end (), stage));
  // A page the stream cannot reach: not lendable, nothing rung, no slot taken.
  setupDma (4, 3);
  const unsigned doorbells = m.doorbells;
  { Seg seg { 0 }; assert (hostStoreBeginPages (ops[0], lba, pages, seg, flush, UINT64_MAX, false, false, false, &notLendable) == kIOReturnBusy && notLendable); }
  assert (m.doorbells == doorbells && !gSlotsBusy);
  setupDma (4);
  // No free slot (one pooled slot, taken): busy, not "not lendable".
  ufs_test_slots (2);
  { Seg seg { 0 }; assert (hostStoreBeginPages (ops[0], lba, pages, seg, flush, UINT64_MAX, false, false, false, &notLendable) == kIOReturnSuccess); }
  { Seg seg { pages * kBlock }; assert (hostStoreBeginPages (ops[1], lba + pages, pages, seg, flush, UINT64_MAX, false, false, false, &notLendable) == kIOReturnBusy && !notLendable); }
  { Seg seg { 0 }; assert (hostStoreEndPages (ops[0], seg, flush, UINT64_MAX, &live) == kIOReturnSuccess); }
  ufs_test_slots (kRegionSlots);
  // BUSY: sent again on the same slot after a new flush.
  medium.connect ();
  m.fault = Fault::Busy;
  m.busyLeft = 2;
  flushes = 0;
  { Seg seg { 0 }; assert (hostStoreBeginPages (ops[0], lba, pages, seg, flush, UINT64_MAX, false, false, false, &notLendable) == kIOReturnSuccess);
    assert (hostStoreEndPages (ops[0], seg, flush, UINT64_MAX, &live) == kIOReturnSuccess && !live && flushes == 4 && !gSlotsBusy); }
  // A command that never completes: live, no flush after it (the controller may still write the pages), the transport quarantined.
  medium.connect ();
  m.fault = Fault::Timeout;
  flushes = 0;
  { Seg seg { 0 }; assert (hostStoreBeginPages (ops[0], lba, pages, seg, flush, UINT64_MAX, false, false, false, &notLendable) == kIOReturnSuccess);
    assert (hostStoreEndPages (ops[0], seg, flush, UINT64_MAX, &live) != kIOReturnSuccess && live && flushes == 1 && !gSlotsBusy); }
  assertQuarantined ();
  medium.checkGuards ();
  printf ("  PASS zero-copy store commands: client pages written and read back with a flush before each and after each read, not "
          "lendable / no slot / BUSY retry / never-completing command\n");
}

// The Data consumer's split and batch code over the real command path: a 4 MiB first touch and its read back with eight commands
// in flight, bits published only by the fence, and the medium's own view (cached, then stable) checked at each stage.
void checkSplitOverTransport ()
{
  Medium medium;
  medium.connect ();
  struct SplitStore : Store {
    UfsStoreOp ops[DirectSplit::kMaxLanes];
    unsigned started = 0;
    int beginRead (unsigned lane, uint64_t rel, uint32_t blocks, void *out) {
      const IOReturn status = hostStoreBegin (ops[lane], kFirst + rel, blocks, out, false, false);
      started += status == kIOReturnSuccess;
      return status == kIOReturnSuccess ? 1 : status == kIOReturnBusy ? 0 : -1;
    }
    bool endRead (unsigned lane) { return hostStoreEnd (ops[lane], &live) == kIOReturnSuccess; }
    int beginCached (unsigned lane, uint64_t rel, uint32_t blocks, const void *in) {
      if (state.failed ()) return -1;
      state.markCached ();
      const IOReturn status = hostStoreBegin (ops[lane], kFirst + rel, blocks, in, true, false);
      started += status == kIOReturnSuccess;
      return status == kIOReturnSuccess ? 1 : status == kIOReturnBusy ? 0 : -1;
    }
    bool endCached (unsigned lane) { return hostStoreEnd (ops[lane], &live) == kIOReturnSuccess; }
    bool publish (uint64_t rel, const uint8_t *snapshot) { return write (rel, 1, snapshot); }
  } store;
  persist::Overlay overlay;
  std::array<uint8_t, 2 * kBlock> bits{};
  assert (overlay.open (store, kPages, kDigest, false, bits.data (), false, 0, kFirst, kFirst) == persist::Open::Fresh);
  std::array<uint8_t, 1> dirty{};
  alignas (4096) static uint8_t snapshot[kBlock];
  DirectBatch batch;
  batch.configure (dirty.data (), persist::bitmapBlocks (kPages), 0);
  Seed seed;
  uint8_t *lanes[DirectSplit::kMaxLanes];
  for (unsigned k = 0; k < DirectSplit::kMaxLanes; ++k) lanes[k] = stage + k * kDirectStagePages * kBlock;
  BatchFirstTouch<SplitStore> touched{overlay, batch, store.state, store};
  Buffer source (4 * kLargeBytes);
  source.fill (0x3c);
  bool error = true;
  const uint64_t start = (kBitmapPages - 300) * uint64_t (kBlock);   // across the bitmap block boundary
  const unsigned writesBefore = medium.writes;
  assert (DirectSplit::run (seed, overlay, store, lanes, 8, kDirectStagePages, true, start, source.data.size (), source, &error, touched) ==
          source.data.size () && !error && !store.live);
  assert (store.started == 32 && medium.writes == writesBefore + 32 && gSlotsPeak == 8 && !gSlotsBusy);
  assert (batch.pendingPages () == 1024 && medium.cached.size () == 1024 && store.state.unpublishedBits ());
  // Live at once, nothing on the medium yet: the bitmap blocks there are still empty.
  static const Block empty{};
  assert (overlay.present == 1024 && medium.stable.at (kFirst + 1) == empty && medium.stable.at (kFirst + 2) == empty);
  Buffer back (source.data.size ());
  CachedOverwrite<SplitStore> view{overlay, store};
  store.started = 0;
  assert (DirectSplit::run (seed, overlay, store, lanes, 8, kDirectStagePages, false, start, back.data.size (), back, &error, view) ==
          back.data.size () && !error && store.started == 32 && back.data == source.data);
  // The fence: one cache sync, then the two bitmap blocks with FUA.
  const unsigned writes = medium.writes;
  assert (store.state.flush (store, [&] { return batch.publish (overlay, store, snapshot); }));
  assert (medium.syncs >= 1 && medium.cached.empty () && medium.writes == writes + 2 && !store.state.dirty ());
  assert (!memcmp (medium.stable.at (kFirst + 1).data (), bits.data (), kBlock) &&
          !memcmp (medium.stable.at (kFirst + 2).data (), bits.data () + kBlock, kBlock));
  // An overwrite of the same range: cached, split, no bitmap traffic.
  source.fill (0x77);
  assert (DirectSplit::run (seed, overlay, store, lanes, 8, kDirectStagePages, true, start, source.data.size (), source, &error, view) ==
          source.data.size () && !error && medium.writes == writes + 2 + 32 && !store.state.unpublishedBits ());
  medium.checkGuards ();
}

int main ()
{
  Medium medium;
  checkPrds (medium);
  checkCoalescing ();
  checkCuts ();
  checkSerialBitmapFailure ();
  checkFailures ();
  checkSplitFailures ();
  checkTwoPhase ();
  checkPages ();
  checkSplitOverTransport ();
  puts ("PASS: PRDT 4/64 entries and fallbacks, 4 MiB 32-to-4 data commands, byte oracle, 9 cuts and 26 transport failures; "
        "two-phase commands on 8 slots, exhaustion, BUSY retry and quarantine; split and batch publication over the transport");
}
