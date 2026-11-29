/* SPDX-License-Identifier: MIT */
/* The region1 GPU tier (A830GpuTier.h, RAM16G R1; boot argument piano-gpu-tier, default off).
 *  1. /chosen piano-extra-ram parsing: both banks in one property, empty padding, malformed records and the XNU window.
 *  2. The off switch: modes 1 and 2; the last token wins; prefixes and other values stay off.
 *  3. The slab allocator: whole 2 MiB slabs, lowest first, spans inside one run, all-or-nothing refusals
 *     (span limit, size and address width), release refuses foreign / partial / double frees, exhaustion, refill and reset.
 *  4. The per-run self-test: a run whose probe fails is kept out (its line says FAIL) and never handed out.
 * The wired BO paths, including import and CPU-map denial and XNU fallback, are tested in test_tier_boalloc.cpp.
 * Build: clang++ -std=c++17 -O1 -g -Wall -Wextra -Werror -Wsign-conversion -fsanitize=address,undefined -fno-sanitize-recover=all test_a830gputier.cpp -o /tmp/test_a830gputier && /tmp/test_a830gputier
 * host-test: */
#include "../A830GpuTier.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
using namespace a830tier;
static int fails = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { fails++; std::fprintf(stderr, "FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)
static void put(uint8_t *p, uint64_t v, unsigned bytes) {
  for (unsigned i = 0; i < bytes; i++) p[i] = uint8_t(v >> (8 * i));
}
static std::vector<uint8_t> prop(std::initializer_list<pianoxram::Run> runs) {
  std::vector<uint8_t> bytes(pianoxram::kMaxRuns * pianoxram::kRecordBytes, 0);
  uint8_t *p = bytes.data();
  for (const auto &run : runs) {
    put(p, run.base, 8);
    put(p + 8, run.size, 8);
    put(p + 16, run.bank, 4);
    put(p + 20, run.use, 4);
    p += pianoxram::kRecordBytes;
  }
  return bytes;
}
struct Ctx {
    std::vector<Run> probed;   // base = PA, size = run number
    std::vector<uint64_t> badProbe;
    std::vector<std::string> lines;
};
static bool probe(uint64_t pa, unsigned run, void *c) {
  auto &ctx = *static_cast<Ctx *>(c);
  ctx.probed.push_back({pa, run});
  for (auto b : ctx.badProbe) if (b == pa) return false;
  return true;
}
static void line(const char *l, void *c) { ((Ctx *)c)->lines.push_back(l); }
static constexpr uint64_t MiB = 1ull << 20;

static void testFragmentation(const Run (&runs)[3], uint64_t limit) {
  Ctx ctx;
  Tier tier;
  tier.init(runs, 3, limit, probe, &ctx, nullptr);
  constexpr uint64_t capacity = 870 * MiB;
  const uint64_t sizes[] = {2 * MiB, 4 * MiB, 8 * MiB, 16 * MiB, 32 * MiB, 64 * MiB, 128 * MiB};
  const uint64_t residencyMiB[] = {2, 6, 14, 30, 62, 126, 254};
  Span pieces[3]{};
  Span prefix{}, held[7]{};
  CHECK(tier.alloc(504 * MiB, &prefix, 1, limit) == 1);
  uint64_t next = runs[0].base + prefix.bytes;
  for (unsigned i = 0; i < 7; ++i) {
    CHECK(tier.alloc(sizes[i], &held[i], 1, limit) == 1);
    CHECK(held[i].pa == next && held[i].bytes == sizes[i]);
    CHECK(tier.freeBytes() == capacity - prefix.bytes - residencyMiB[i] * MiB);
    next += sizes[i];
  }
  CHECK(next == runs[0].base + runs[0].size);
  CHECK(tier.alloc(112 * MiB, pieces, 3, limit) == 2);
  CHECK(pieces[0].pa == runs[1].base && pieces[0].bytes == runs[1].size);
  CHECK(pieces[1].pa == runs[2].base && pieces[1].bytes == runs[2].size);
  CHECK(tier.freeBytes() == 0 && tier.alloc(1, pieces + 2, 1, limit) == 0);

  // Leave two separated holes. Failing the span limit must put the first hole back.
  CHECK(tier.release(held + 4, 1) && tier.release(held + 6, 1));
  CHECK(tier.freeBytes() == 160 * MiB);
  Span holes[2]{};
  CHECK(tier.alloc(160 * MiB, holes, 1, limit) == 0 && tier.freeBytes() == 160 * MiB);
  CHECK(tier.alloc(160 * MiB, holes, 2, limit) == 2 && tier.freeBytes() == 0);
  CHECK(holes[0].pa == held[4].pa && holes[0].bytes == held[4].bytes);
  CHECK(holes[1].pa == held[6].pa && holes[1].bytes == held[6].bytes);
  CHECK(tier.release(holes, 2) && tier.release(held + 5, 1));
  Span coalesced{};
  CHECK(tier.alloc(224 * MiB, &coalesced, 1, limit) == 1);
  CHECK(coalesced.pa == held[4].pa && coalesced.bytes == 224 * MiB);

  const Span overflow{pieces[0].pa, UINT64_MAX & ~(kSlab - 1)};
  const Span acrossRuns{pieces[0].pa + pieces[0].bytes - kSlab, 2 * kSlab};
  const Span overlap[] = {coalesced, {coalesced.pa + kSlab, kSlab}};
  const Span invalidBatch[] = {pieces[1], acrossRuns};
  CHECK(!tier.release(&overflow, 1) && !tier.release(overlap, 2));
  CHECK(!tier.release(invalidBatch, 2) && tier.freeBytes() == 0);
  CHECK(!tier.release(nullptr, 1) && !tier.release(pieces, 0));
  CHECK(tier.release(&coalesced, 1) && tier.release(held, 4) && tier.release(&prefix, 1));
  CHECK(tier.release(pieces, 2) && tier.freeBytes() == capacity);

  // A narrower allocation limit can fail after taking a span from an accessible run.
  CHECK(tier.alloc(capacity, pieces, 3, runs[1].base) == 0 && tier.freeBytes() == capacity);
  CHECK(tier.alloc(capacity, pieces, 3, limit) == 3 && tier.freeBytes() == 0);
  for (unsigned i = 0; i < 3; ++i) {
    CHECK(pieces[i].pa == runs[i].base && pieces[i].bytes == runs[i].size);
  }
  CHECK(tier.release(pieces, 3) && tier.freeBytes() == capacity);
  CHECK(tier.alloc(0, pieces, 3, limit) == 0 && tier.alloc(kSlab, nullptr, 3, limit) == 0);
  CHECK(tier.alloc(kSlab, pieces, 0, limit) == 0 && tier.freeBytes() == capacity);

  // The BO path's 64-span limit must reject 65 holes without consuming any of them.
  Span alternating[130]{};
  for (Span &slab : alternating) { CHECK(tier.alloc(kSlab, &slab, 1, limit) == 1); }
  Span tail[3]{};
  const unsigned tailCount = tier.alloc(tier.freeBytes(), tail, 3, limit);
  CHECK(tailCount == 3 && tier.freeBytes() == 0);
  for (unsigned i = 0; i < 130; i += 2) { CHECK(tier.release(alternating + i, 1)); }
  Span fragmented[65]{};
  CHECK(tier.alloc(65 * kSlab, fragmented, 64, limit) == 0 && tier.freeBytes() == 65 * kSlab);
  CHECK(tier.alloc(65 * kSlab, fragmented, 65, limit) == 65 && tier.freeBytes() == 0);
  for (unsigned i = 0; i < 65; ++i) { CHECK(fragmented[i].pa == alternating[2 * i].pa && fragmented[i].bytes == kSlab); }
  CHECK(tier.release(fragmented, 65) && tier.release(tail, tailCount));
  for (unsigned i = 1; i < 130; i += 2) { CHECK(tier.release(alternating + i, 1)); }
  CHECK(tier.freeBytes() == capacity);

  // Adjacent physical runs still have independent qualification and release boundaries.
  const Run adjacent[] = {{runs[0].base, kSlab}, {runs[0].base + kSlab, kSlab}};
  tier.init(adjacent, 2, limit, probe, &ctx, nullptr);
  CHECK(tier.alloc(2 * kSlab, pieces, 3, limit) == 2);
  const Span merged{adjacent[0].base, 2 * kSlab};
  CHECK(!tier.release(&merged, 1) && tier.freeBytes() == 0);
  CHECK(tier.release(pieces, 2) && tier.freeBytes() == 2 * kSlab);
}

/* 5. Pool 2: the region0 GPU share of an S3 FD (stage 3, bank 0, use 1; S2-S3-GPU.md): the 518 MiB layout of the installed FD's
 * map (S4 run-1129-2107), all-or-nothing parsing next to region1, per-slab CPU test, canaries, region1-first allocation across
 * segments, the pool-2-first order (alloc's pool2First), the pool switch and quarantine. */
struct FakeSlabs {
  std::vector<uint64_t> tested, failTest;
  std::vector<std::pair<uint64_t, uint64_t>> words;   /* (pa, value) of every canary word written */
  std::vector<uint64_t> corrupt;                      /* canary word PAs overwritten by a "foreign writer" */
  static bool test(uint64_t pa, void *c) {
    auto &f = *static_cast<FakeSlabs *>(c);
    f.tested.push_back(pa);
    for (auto b : f.failTest) if (b == pa) return false;
    return true;
  }
  static void arm(uint64_t pa, void *c) {
    for (uint64_t off : kCanaryOffsets) static_cast<FakeSlabs *>(c)->words.push_back({pa + off, canaryAt(pa + off)});
  }
  static bool check(uint64_t pa, void *c) {
    auto &f = *static_cast<FakeSlabs *>(c);
    for (uint64_t off : kCanaryOffsets) {
      bool armed = false;
      for (auto &w : f.words) armed |= w.first == pa + off && w.second == canaryAt(pa + off);
      for (auto x : f.corrupt) if (x == pa + off) armed = false;
      if (!armed) return false;
    }
    return true;
  }
  SlabHooks hooks() { SlabHooks h; h.test = test; h.arm = arm; h.check = check; h.ctx = this; return h; }
};

static void testPool2(const pianoxram::Run &a, const pianoxram::Run &b, const pianoxram::Run &c, const pianoxram::Run &modem,
                      const pianoxram::Run &pil) {
  using pianoxram::Region0; using pianoxram::UseGpu; using pianoxram::UseVideo; using pianoxram::UseAny;
  const pianoxram::Run cma{0xe3800000ull, 256 * MiB, Region0, UseAny};
  const pianoxram::Run fdLow{0xa7000000ull, 6 * MiB, Region0, UseGpu};            /* below the FD runtime slab 0xa7600000 */
  const pianoxram::Run fdKernel{0xa7800000ull, 264 * MiB, Region0, UseGpu};       /* FD rest + Kernel load area, one record */
  const pianoxram::Run dxeVideo{0xbda00000ull, 154 * MiB, Region0, UseVideo};
  const pianoxram::Run dxe1{0xc7400000ull, 192 * MiB, Region0, UseGpu};           /* to the DWC3 event slab 0xd3400000 */
  const pianoxram::Run dxe2{0xd3600000ull, 4 * MiB, Region0, UseGpu};             /* to the runtime slabs 0xd3a00000/0xd3c00000 */
  const pianoxram::Run dxe3{0xd3e00000ull, 16 * MiB, Region0, UseGpu};
  const pianoxram::Run tail1{0xd5200000ull, 16 * MiB, Region0, UseGpu};
  const pianoxram::Run tail2{0xd6800000ull, 4 * MiB, Region0, UseGpu};
  const pianoxram::Run tail3{0xd6e00000ull, 16 * MiB, Region0, UseGpu};
  const pianoxram::Run pool2[] = {fdLow, fdKernel, dxe1, dxe2, dxe3, tail1, tail2, tail3};
  constexpr uint64_t pool2MiB = 6 + 264 + 192 + 4 + 16 + 16 + 4 + 16;   /* 518 */
  /* DarwinBoot's record order: region1, then the pre-EBS region0 runs, then the post-EBS class (16 records at most). */
  const auto full = prop({a, b, c, modem, pil, cma, fdKernel, fdLow, dxeVideo, dxe1, dxe2, dxe3, tail1, tail2, tail3});
  Run r[kMaxRuns]; unsigned n = 0; LoadInfo info;
  auto load = [&](const std::vector<uint8_t> &p, uint32_t stage) {
    return loadRuns(p.data(), p.size(), 0x8c0004000ull, 0x33fe00000ull, r, n, stage, &info);
  };
  for (uint32_t stage : {1u, 2u}) {
    CHECK(load(full, stage) == Parse::ok && n == 3 && info.pool2Records == 8 && info.pool2StageSkipped == 8 && !info.pool2Kept);
  }
  CHECK(load(full, 3) == Parse::ok && n == 11 && info.pool2Kept == 8 && !info.pool2Refused && !info.pool2StageSkipped);
  CHECK(r[0].base == a.base && r[1].base == b.base && r[2].base == c.base);
  for (unsigned i = 0; i < 8; ++i) CHECK(r[3 + i].base == pool2[i].base && r[3 + i].size == pool2[i].size);
  /* One bad region0 GPU record closes pool 2 whole; region1 stays. */
  const pianoxram::Run intoLog{0xd7c00000ull, 4 * MiB, Region0, UseGpu};
  CHECK(load(prop({a, b, c, fdLow, intoLog, tail1}), 3) == Parse::ok && n == 3 && info.pool2Refused == 1 &&
        std::string(info.pool2Why) == "never-use" && !info.pool2Kept);
  const pianoxram::Run overVideo{dxe1.base, 4 * MiB, Region0, UseVideo};
  CHECK(load(prop({a, b, c, dxe1, overVideo}), 3) == Parse::ok && n == 3 && info.pool2Refused == 1);
  const pianoxram::Run unaligned{0xc7500000ull, 4 * MiB, Region0, UseGpu};
  CHECK(load(prop({a, b, c, unaligned}), 3) == Parse::ok && n == 3 && std::string(info.pool2Why) == "unaligned");
  CHECK(load(prop({fdLow, dxe1}), 3) == Parse::ok && n == 2 && r[0].base == fdLow.base && r[1].base == dxe1.base);
  /* A region1 refusal still rejects the whole tier, as before. */
  CHECK(load(prop({a, {0x880200000ull, 2 * MiB, pianoxram::Region1, UseGpu}, fdLow}), 3) == Parse::rejected && n == 0);

  load(full, 3);
  const unsigned count = n;
  const uint64_t limit = UINT64_C(1) << 36;
  /* No hooks: pool 2 stays closed, region1 serves as before. */
  {
    Ctx ctx; Tier t;
    t.init(r, count, limit, probe, &ctx, line);
    CHECK(t.runs() == 11 && t.totalBytes() == 870 * MiB && !t.pool2TotalBytes() && !t.pool2Open());
    CHECK(t.runPassed(0) && t.runPassed(1) && t.runPassed(2) && !t.runPassed(3) && t.runPool(3) == 2);
    CHECK(ctx.probed.size() == 6 && ctx.lines.size() == 11);
    CHECK(ctx.lines[3] == "gpu tier: run 3 0xa7000000+6 MiB region0 self-test FAIL slabs 3 bad 0 closed: no slab hooks");
  }
  /* Region0 runs out of order or before region1 are a malformed layout. */
  {
    Ctx ctx; Tier t; FakeSlabs fs; const SlabHooks h = fs.hooks();
    const Run swapped[] = {{fdLow.base, fdLow.size}, {a.base, a.size}};
    t.init(swapped, 2, limit, probe, &ctx, line, &h);
    CHECK(!t.runs() && ctx.probed.empty() && fs.tested.empty());
    const Run descending[] = {{a.base, a.size}, {dxe1.base, dxe1.size}, {fdLow.base, fdLow.size}};
    t.init(descending, 3, limit, probe, &ctx, line, &h);
    CHECK(!t.runs() && ctx.probed.empty());
    const Run outside[] = {{0x100000000ull - kSlab, 2 * kSlab}};
    t.init(outside, 1, limit, probe, &ctx, line, &h);
    CHECK(!t.runs());
  }
  FakeSlabs fs;
  const uint64_t badSlab = dxe1.base + 100 * MiB;
  fs.failTest.push_back(badSlab);
  const SlabHooks hooks = fs.hooks();
  Ctx ctx; Tier t;
  t.init(r, count, limit, probe, &ctx, line, &hooks);
  CHECK(fs.tested.size() == pool2MiB / 2 && ctx.probed.size() == 22);
  CHECK(t.totalBytes() == (870 + pool2MiB - 2) * MiB && t.pool2TotalBytes() == (pool2MiB - 2) * MiB && t.pool2Open());
  CHECK(t.badSlabs() == 1 && t.virginSlabs() == pool2MiB / 2 - 1 && fs.words.size() == 3 * (pool2MiB / 2 - 1));
  CHECK(t.pool2Runs() == 8 && ctx.lines[5] == "gpu tier: run 5 0xc7400000+192 MiB region0 self-test ok slabs 96 bad 1");
  for (unsigned i = 0; i < 11; ++i) CHECK(t.runPassed(i));
  CHECK(t.owns(fdKernel.base) && t.owns(tail3.base + tail3.size - 1) && !t.owns(dxeVideo.base) && !t.owns(0xa7600000ull));
  /* Region1 first: the whole 870 MiB, then region0 lowest first, across segments. */
  Span s1[3]{};
  CHECK(t.alloc(870 * MiB, s1, 3, limit) == 3 && s1[0].pa == a.base && s1[2].pa == c.base);
  CHECK(t.pool2FreeBytes() == t.pool2TotalBytes());
  Span s2[4]{};
  CHECK(t.alloc(300 * MiB, s2, 4, limit) == 3);
  CHECK(s2[0].pa == fdLow.base && s2[0].bytes == 6 * MiB && s2[1].pa == fdKernel.base && s2[1].bytes == 264 * MiB);
  CHECK(s2[2].pa == dxe1.base && s2[2].bytes == 30 * MiB);
  struct Piece { uint64_t offset, physical, bytes; } pc[4]{};
  asPieces(s2, 3, pc);
  CHECK(pc[2].offset == 270 * MiB && pc[2].physical == dxe1.base);
  CHECK(t.virginSlabs() == pool2MiB / 2 - 1 - 150 && t.pool2FreeBytes() == (pool2MiB - 2 - 300) * MiB);
  /* The bad slab splits dxe1: the next request skips it. */
  Span s3[4]{};
  CHECK(t.alloc(72 * MiB, s3, 4, limit) == 2 && s3[0].pa == dxe1.base + 30 * MiB && s3[0].bytes == 70 * MiB &&
        s3[1].pa == badSlab + kSlab && s3[1].bytes == 2 * MiB);
  const Span overBad{badSlab - kSlab, 4 * MiB};
  CHECK(!t.release(&overBad, 1));
  CHECK(t.release(s3, 2));
  /* The address width: below 4 GiB only region0 is reachable. */
  CHECK(t.release(s1, 3));
  Span low[2]{};
  CHECK(t.alloc(2 * MiB, low, 2, UINT64_C(1) << 32) == 1 && poolOf(low[0].pa) == 2 && low[0].pa == dxe1.base + 30 * MiB);
  CHECK(t.release(low, 1));
  /* The switch: closed, pool 2 serves nothing new; held slabs stay and return. */
  CHECK(t.setPool2Open(false) && !t.pool2Open());
  CHECK(t.alloc(870 * MiB, s1, 3, limit) == 3 && t.alloc(2 * MiB, low, 2, limit) == 0);
  CHECK(t.setPool2Open(true) && t.alloc(2 * MiB, low, 2, limit) == 1 && t.release(low, 1));
  /* A foreign writer in a never-used slab: the scan finds it, quarantines the slab and closes pool 2 for good. */
  const uint64_t victim = tail2.base;
  fs.corrupt.push_back(victim + kCanaryOffsets[1]);
  const uint64_t before = t.totalBytes();
  CHECK(t.scanCanaries() == 1 && t.canaryHits() == 1 && !t.pool2Open() && t.scans() == 1);
  CHECK(t.totalBytes() == before - kSlab && t.badSlabs() == 2 && !t.setPool2Open(true));
  CHECK(t.alloc(2 * MiB, low, 2, limit) == 0);
  CHECK(t.release(s1, 3) && t.release(s2, 3));
  /* The same hit found at first allocation instead of a scan: the request is refused, nothing else changes. */
  {
    FakeSlabs f2; const SlabHooks h2 = f2.hooks(); Ctx c2; Tier u;
    const Run two[] = {{a.base, 4 * MiB}, {fdLow.base, fdLow.size}};
    u.init(two, 2, limit, probe, &c2, nullptr, &h2);
    CHECK(u.totalBytes() == 10 * MiB && u.virginSlabs() == 3);
    f2.corrupt.push_back(fdLow.base + kSlab + kCanaryOffsets[2]);
    Span x[3]{};
    CHECK(u.alloc(8 * MiB, x, 3, limit) == 0 && u.canaryHits() == 1 && !u.pool2Open() && u.virginSlabs() == 2);
    CHECK(u.freeBytes() == 8 * MiB && u.totalBytes() == 8 * MiB);
    CHECK(u.alloc(4 * MiB, x, 3, limit) == 1 && x[0].pa == a.base && u.alloc(2 * MiB, x + 1, 2, limit) == 0);
    CHECK(u.release(x, 1) && u.freeBytes() == 8 * MiB);
    /* A slab whose test fails at the endpoints closes only its run when no good slab is left. */
    FakeSlabs f3; f3.failTest = {fdLow.base, fdLow.base + kSlab, fdLow.base + 2 * kSlab}; const SlabHooks h3 = f3.hooks();
    u.init(two, 2, limit, probe, &c2, nullptr, &h3);
    CHECK(u.runPassed(0) && !u.runPassed(1) && u.totalBytes() == 4 * MiB && !u.pool2Open() && u.badSlabs() == 3);
  }
  /* Pool 2 first (machdep.piano_gpu_tier_pool2=3, alloc's pool2First): the first allocation takes region0's lowest run, a size
   * pool 2 holds only across segments continues into region1, a full pool 2 falls back to region1, and without the flag the
   * order is today's (region1 first). */
  {
    FakeSlabs f5; const SlabHooks h5 = f5.hooks(); Ctx c5; Tier v;
    v.init(r, count, limit, probe, &c5, nullptr, &h5);
    Span p[9]{};
    CHECK(v.alloc(2 * MiB, p, 9, limit, true) == 1 && p[0].pa == fdLow.base);
    CHECK(v.release(p, 1) && v.pool2FreeBytes() == v.pool2TotalBytes());
    CHECK(v.alloc(300 * MiB, p, 9, limit, true) == 3 && p[0].pa == fdLow.base && p[0].bytes == 6 * MiB &&
          p[1].pa == fdKernel.base && p[1].bytes == 264 * MiB && p[2].pa == dxe1.base && p[2].bytes == 30 * MiB);
    CHECK(v.release(p, 3));
    const uint64_t rest = v.pool2FreeBytes();
    CHECK(rest == pool2MiB * MiB && v.alloc(rest, p, 9, limit, true) == 8 && !v.pool2FreeBytes() &&
          poolOf(p[0].pa) == 2 && poolOf(p[7].pa) == 2);
    CHECK(v.alloc(2 * MiB, p + 8, 1, limit, true) == 1 && p[8].pa == a.base);   /* pool 2 full: region1 */
    CHECK(v.release(p, 9));
    CHECK(v.alloc(2 * MiB, p, 9, limit) == 1 && p[0].pa == a.base);             /* the default order is untouched */
    CHECK(v.release(p, 1) && v.freeBytes() == v.totalBytes());
  }
  /* Churn across both pools: every slab comes back. */
  {
    FakeSlabs f4; const SlabHooks h4 = f4.hooks(); Ctx c4; Tier u;
    u.init(r, count, limit, probe, &c4, nullptr, &h4);
    const uint64_t total = u.totalBytes();
    CHECK(total == (870 + pool2MiB) * MiB);
    srand(11); std::vector<std::vector<Span>> held; uint64_t heldBytes = 0;
    for (int round = 0; round < 3000; round++) {
      if (held.empty() || (rand() % 3)) {
        uint64_t want = (uint64_t)(1 + rand() % 96) * MiB; std::vector<Span> v(16);
        unsigned k = u.alloc(want, v.data(), 16, limit);
        if (k) { v.resize(k); uint64_t sum = 0; for (auto &x : v) sum += x.bytes; heldBytes += sum; held.push_back(v); }
      } else {
        size_t i = (size_t)rand() % held.size(); uint64_t sum = 0; for (auto &x : held[i]) sum += x.bytes;
        CHECK(u.release(held[i].data(), (unsigned)held[i].size())); heldBytes -= sum; held.erase(held.begin() + (long)i);
      }
      CHECK(u.freeBytes() + heldBytes == total);
    }
    for (auto &v : held) CHECK(u.release(v.data(), (unsigned)v.size()));
    CHECK(u.freeBytes() == total && u.pool2FreeBytes() == u.pool2TotalBytes() && !u.canaryHits());
  }
}

int main() {
  /* 1 */
  using pianoxram::Region0; using pianoxram::Region1;
  using pianoxram::UseGpu; using pianoxram::UseDsp; using pianoxram::UseVideo; using pianoxram::UseAny;
  const pianoxram::Run a{0x880000000ull, 758 * MiB, Region1, UseGpu};
  const pianoxram::Run b{0x8b0000000ull, 84 * MiB, Region1, UseGpu};
  const pianoxram::Run c{0x8b5800000ull, 28 * MiB, Region1, UseGpu};
  const pianoxram::Run modem{0x89e00000, 274 * MiB, Region0, UseVideo};
  const pianoxram::Run pil{0x9ee00000, 70 * MiB, Region0, UseDsp};
  Run r[kMaxRuns]; unsigned n = 9;
  auto load = [&](const std::vector<uint8_t> &p) {
    return loadRuns(p.data(), p.size(), 0x8c0004000ull, 0x33fe00000ull, r, n);
  };
  CHECK(load(prop({b, modem, c, pil, a})) == Parse::ok && n == 3);
  CHECK(r[0].base == a.base && r[0].size == a.size && r[1].base == b.base && r[2].size == c.size);
  CHECK(loadRuns(nullptr, 0, 0, 0, r, n) == Parse::absent && n == 0);
  CHECK(load(prop({})) == Parse::absent && n == 0);
  CHECK(load(std::vector<uint8_t>(136, 0)) == Parse::badLength && n == 0);
  auto shortProperty = prop({a});
  shortProperty.resize(pianoxram::kRecordBytes);
  CHECK(load(shortProperty) == Parse::badLength && n == 0);
  CHECK(load(prop({a, {}, b})) == Parse::rejected && n == 0);
  CHECK(load(prop({modem, pil, {modem.base, modem.size, Region0, UseGpu},
                  {a.base, a.size, Region1, UseAny}, {b.base, b.size, Region1, UseVideo}})) == Parse::ok && n == 0);
  CHECK(load(prop({{0x880001000ull, 4 * MiB, Region1, UseGpu}})) == Parse::rejected && n == 0);
  CHECK(load(prop({{0x880000000ull, 0, Region1, UseGpu}})) == Parse::rejected && n == 0);
  CHECK(load(prop({{0x80000000ull, 2 * MiB, Region1, UseGpu}})) == Parse::rejected && n == 0);
  CHECK(load(prop({{0x8bfe00000ull, 4 * MiB, Region1, UseGpu}})) == Parse::rejected && n == 0);
  CHECK(load(prop({a, {0x880200000ull, 2 * MiB, Region1, UseGpu}})) == Parse::rejected && n == 0);
  const pianoxram::Run wrongUse{a.base + kSlab, kSlab, Region1, UseVideo};
  CHECK(load(prop({a, wrongUse})) == Parse::rejected && n == 0);
  CHECK(load(prop({wrongUse, a})) == Parse::rejected && n == 0);
  const pianoxram::Run wrapping{UINT64_MAX - kSlab + 1, 2 * kSlab, Region1, UseGpu};
  CHECK(load(prop({a, wrapping})) == Parse::rejected && n == 0);
  CHECK(load(prop({wrapping, a})) == Parse::rejected && n == 0);
  const auto mixed = prop({a, modem, pil});
  CHECK(loadRuns(mixed.data(), mixed.size(), 0x880000000ull, MiB, r, n) == Parse::rejected && n == 0);
  CHECK(loadRuns(mixed.data(), mixed.size(), a.base - kSlab, MiB, r, n) == Parse::rejected && n == 0);
  CHECK(loadRuns(mixed.data(), mixed.size(), a.base, UINT64_MAX, r, n) == Parse::rejected && n == 0);
  /* 2 */
  CHECK(!bootArgMode(nullptr)); CHECK(!bootArgMode("")); CHECK(!bootArgMode("piano-dpu=2 piano-gpu-user-vm=1"));
  CHECK(bootArgMode("piano-dpu=2 piano-gpu-tier=1") == 1); CHECK(!bootArgMode("piano-gpu-tier=0"));
  CHECK(!bootArgMode("piano-gpu-tier=1 piano-gpu-tier=0")); CHECK(bootArgMode("piano-gpu-tier=0 piano-gpu-tier=1") == 1);
  CHECK(!bootArgMode("piano-gpu-tier=11")); CHECK(!bootArgMode("piano-gpu-tiers=1")); CHECK(!bootArgMode("xpiano-gpu-tier=1"));
  CHECK(bootArgMode("piano-gpu-tier=1\tpiano-gpu-tier=2  ") == 2);
  CHECK(bootArgMode("piano-gpu-tier=2 piano-gpu-tier=") == 0);
  CHECK(bootArgMode("piano-gpu-tier=2 piano-gpu-tier=1") == 1);
  CHECK(!eligible(0, kSlab) && !eligible(1, kSlab - kPage) && eligible(1, kSlab) && eligible(2, kPage));
  CHECK(!eligible(3, UINT64_MAX) && bootArgMode("piano-gpu-tier=2 piano-gpu-tier=-1") == 0);
  const uint64_t maxSlabBytes = UINT64_MAX & ~(kSlab - 1);
  CHECK(slabBytes(0) == 0 && slabBytes(1) == kSlab && slabBytes(kSlab + 1) == 2 * kSlab);
  CHECK(slabBytes(maxSlabBytes) == maxSlabBytes && slabBytes(maxSlabBytes + 1) == 0 && slabBytes(UINT64_MAX) == 0);
  /* 3 */
  std::vector<Run> sm = {{0x880000000ull, 512 * MiB}, {0x8a0400000ull, 256 * MiB}, {0x8b0400000ull, 106 * MiB}};
  Ctx ctx; Tier t;
  const uint64_t limit = UINT64_C(1) << 36;
  const Run region1[] = {{a.base, a.size}, {b.base, b.size}, {c.base, c.size}};
  testFragmentation(region1, limit);
  t.init(sm.data(), 3, limit, probe, &ctx, line);
  CHECK(ctx.probed.size() == 6);
  for (unsigned i = 0; i < sm.size(); ++i) {
      CHECK(ctx.probed[2*i].base == sm[i].base && ctx.probed[2*i].size == i);
      CHECK(ctx.probed[2*i+1].base == sm[i].base + sm[i].size - kPage && ctx.probed[2*i+1].size == i);
  }
  CHECK(t.totalBytes() == 874 * MiB && t.freeBytes() == 874 * MiB && ctx.lines.size() == 3);
  CHECK(ctx.lines[0] == "gpu tier: run 0 0x880000000+512 MiB self-test ok");
  Span s[8]{};
  CHECK(t.alloc(1, s, 8, limit) == 1 && s[0].pa == 0x880000000ull && s[0].bytes == 2 * MiB);
  CHECK(t.freeBytes() == 872 * MiB);
  Span big[8]{};
  unsigned bn = t.alloc(600 * MiB, big, 8, limit);                     /* rest of run 0 (510 MiB) + 90 MiB of run 1 */
  CHECK(bn == 2 && big[0].pa == 0x880200000ull && big[0].bytes == 510 * MiB && big[1].pa == 0x8a0400000ull && big[1].bytes == 90 * MiB);
  struct Piece { uint64_t offset, physical, bytes; } pc[8]{};
  asPieces(big, bn, pc);
  CHECK(pc[0].offset == 0 && pc[0].physical == 0x880200000ull && pc[1].offset == 510 * MiB && pc[1].physical == 0x8a0400000ull && pc[1].bytes == 90 * MiB);
  CHECK(t.owns(0x8a0400000ull) && !t.owns(0x8c0000000ull) && !t.owns(0x87fe00000ull));
  Span one[1]; uint64_t f0 = t.freeBytes();
  CHECK(t.alloc(300 * MiB, one, 1, limit) == 0 && t.freeBytes() == f0);   /* needs 2 spans: refused whole */
  CHECK(t.alloc(t.freeBytes() + 1, s + 1, 7, limit) == 0 && t.freeBytes() == f0);                     /* too big: nothing taken */
  CHECK(t.alloc(UINT64_MAX, one, 1, limit) == 0 && t.freeBytes() == f0);
  CHECK(t.alloc(kSlab, one, 1, UINT64_C(1) << 32) == 0 && t.freeBytes() == f0);
  Span duplicate[] = {s[0], s[0]};
  CHECK(!t.release(duplicate, 2) && t.freeBytes() == f0);
  Span foreign = {0x8c0000000ull, 2 * MiB}, part = {0x880100000ull, 2 * MiB};
  CHECK(!t.release(&foreign, 1)); CHECK(!t.release(&part, 1));
  CHECK(t.release(big, bn) && !t.release(big, bn));             /* double free refused, nothing changed */
  CHECK(t.release(s, 1) && t.freeBytes() == 874 * MiB);
  srand(7); std::vector<std::vector<Span>> held; uint64_t heldBytes = 0;
  for (int round = 0; round < 2000; round++) {
    if (held.empty() || (rand() % 3)) {
      uint64_t want = (uint64_t)(1 + rand() % 64) * MiB; std::vector<Span> v(8);
      unsigned k = t.alloc(want, v.data(), 8, limit);
      if (k) { v.resize(k); uint64_t b = 0; for (auto &x : v) b += x.bytes; CHECK(b == (want + kSlab - 1) / kSlab * kSlab); heldBytes += b; held.push_back(v); }
    } else {
      size_t i = (size_t)rand() % held.size(); uint64_t b = 0; for (auto &x : held[i]) b += x.bytes;
      CHECK(t.release(held[i].data(), (unsigned)held[i].size())); heldBytes -= b; held.erase(held.begin() + (long)i);
    }
    CHECK(t.freeBytes() + heldBytes == 874 * MiB);
  }
  for (auto &v : held) CHECK(t.release(v.data(), (unsigned)v.size()));
  CHECK(t.freeBytes() == 874 * MiB);
  /* 4 */
  Ctx bad; bad.badProbe.push_back(0x8a0400000ull + 256 * MiB - kPage); Tier u;
  u.init(sm.data(), 3, limit, probe, &bad, line);
  CHECK(u.runPassed(0) && !u.runPassed(1) && u.runPassed(2));
  CHECK(bad.lines[1] == "gpu tier: run 1 0x8a0400000+256 MiB self-test FAIL" && u.totalBytes() == 618 * MiB);
  Span w[8]{}; unsigned wn = u.alloc(600 * MiB, w, 8, limit);
  CHECK(wn == 2 && w[0].pa == 0x880000000ull && w[1].pa == 0x8b0400000ull && !u.owns(0x8a0400000ull));
  CHECK(u.release(w, wn) && u.freeBytes() == u.totalBytes());
  const Span failedRun{sm[1].base, kSlab};
  CHECK(!u.release(&failedRun, 1) && !u.runPassed(3) && u.freeBytes() == u.totalBytes());
  Ctx failed;
  for (const auto &run : region1) { failed.badProbe.push_back(run.base); }
  u.init(region1, 3, limit, probe, &failed, line);
  CHECK(failed.probed.size() == 6 && failed.lines.size() == 3 && u.runs() == 3);
  for (unsigned i = 0; i < 3; ++i) {
    CHECK(!u.runPassed(i) && !u.owns(region1[i].base) && failed.lines[i].find("FAIL") != std::string::npos);
  }
  CHECK(u.totalBytes() == 0 && u.freeBytes() == 0 && u.alloc(kSlab, w, 8, limit) == 0);
  Tier e;
  Ctx narrow;
  e.init(sm.data(), 3, UINT64_C(1) << 32, probe, &narrow, nullptr);
  CHECK(e.runs() == 3 && !e.runPassed(0) && !e.runPassed(2) && narrow.probed.empty());
  CHECK(e.alloc(kSlab, w, 8, limit) == 0);
  const Run overlapping[] = {{a.base, 2 * kSlab}, {a.base + kSlab, kSlab}};
  Ctx invalid;
  e.init(region1, 3, limit, probe, &narrow, nullptr);
  Span heldSlab{};
  CHECK(e.alloc(kSlab, &heldSlab, 1, limit) == 1 && heldSlab.pa == a.base);
  e.init(overlapping, 2, limit, probe, &invalid, line);
  CHECK(!e.runs() && !e.totalBytes() && !e.freeBytes() && invalid.probed.empty() && invalid.lines.empty());
  CHECK(!e.owns(heldSlab.pa) && !e.release(&heldSlab, 1) && e.alloc(kSlab, w, 8, limit) == 0);
  e.init(region1, 3, limit, probe, &narrow, nullptr);
  CHECK(e.freeBytes() == 870 * MiB && e.alloc(kSlab, w, 8, limit) == 1 && w[0].pa == heldSlab.pa);
  CHECK(e.release(w, 1) && e.freeBytes() == 870 * MiB);
  e.init(nullptr, 1, limit, probe, &invalid, line);
  CHECK(!e.runs() && invalid.probed.empty());
  e.init(region1, kMaxRuns + 1, limit, probe, &invalid, line);
  CHECK(!e.runs() && invalid.probed.empty());
  e.init(region1, 3, limit, nullptr, &invalid, line);
  CHECK(!e.runs() && invalid.lines.empty());
  testPool2(a, b, c, modem, pil);
  if (fails) { std::fprintf(stderr, "%d of %d checks failed\n", fails, checks); return 1; }
  std::printf("PASS: gpu tier: %d checks for ADT parsing, modes 0/1/2, exact probe endpoints, failed runs, address widths, "
              "all-or-nothing slabs, reset and 2000 churn rounds\n", checks);
  return 0;
}
