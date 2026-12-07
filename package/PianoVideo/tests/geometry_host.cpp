// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Geometry vectors include padding-heavy small pictures and the cropped 1080
// allocation. Check capacities, the single scratch generation and DMA guard gaps.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. geometry_host.cpp -o /tmp/video_geometry_host && /tmp/video_geometry_host
#include <cstdio>
#include <cstdlib>
#include <vector>
#include "VideoMixedArena.h"
using namespace pianovideo;
using namespace pianovideo::session;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)
struct Vector {
  uint32_t w, h, stride, rows, uv, raw, dpb, bin, comv4, comv16, non, line;
};
static constexpr Vector vectors[] = {
  {160,96,256,96,24576,36864,49152,5652480,35328,139776,249856,347904},
  {320,240,384,256,98304,147456,155648,5652480,172544,688640,557056,685824},
  {1280,720,1280,736,942080,1413120,1445888,5652480,1946112,7782912,1217536,2689280},
  {1920,1088,1920,1088,2088960,3133440,3153920,12533760,4311552,17244672,1217536,4054272},
};
// AVC-4K.md: above 1920x1088 the layout holds kWideAvcMaxN (10) pictures in the 768 MiB aperture. Values from the pinned
// reference's decoder size functions compiled on a host (BIN/COMV/NON_COMV/LINE, NV12 RAW, QC08C DPB; COMV at N 4 and N 10).
static constexpr Vector wideVectors[] = {
  {3840,2160,3840,2176,8355840,12533760,12591104,49766400,17236480,43090432,1217536,8234752},
  {3840,2176,3840,2176,8355840,12533760,12591104,50135040,17236480,43090432,1217536,8237824},
  {4096,2160,4096,2176,8912896,13369344,13426688,53084160,18385408,45962752,1217536,8753152},
  {4096,2176,4096,2176,8912896,13369344,13426688,53477376,18385408,45962752,1217536,8756224},
};
static void verifyLayout(const Layout &l) {
  CHECK(l.bytes <= l.arenaBytes());
  uint32_t previousEnd = 0;
  for (unsigned i = 0; i < l.used; ++i) {
    const auto &b = l.buf[i];
    CHECK(b.capacity && b.size == b.capacity && !(b.off & 16383));
    CHECK(b.off >= previousEnd);
    CHECK(l.mapped(b.off / 4096));
    CHECK(l.mapped((b.off + b.capacity - 1) / 4096));
    const uint32_t roundedEnd = b.off + ((b.capacity + 16383) & ~16383u);
    CHECK(!l.mapped(roundedEnd / 4096));
    CHECK(!l.mapped((roundedEnd + 16383) / 4096));
    previousEnd = roundedEnd + 16384;
  }
  CHECK(previousEnd == l.bytes);
  CHECK(!l.mapped(l.bytes / 4096));
  CHECK(!l.mapped(l.arenaBytes() / 4096));
  CHECK(!l.mapped(UINT32_MAX));
}
// Independent size vectors from the pinned reference's layout facts, including
// heights that give different NV12 and P010/reference plane padding.
struct HevcVector {
  uint32_t w, h, depth, stride, rows, uv, raw, dpb, bin, motion, non, line;
};
static constexpr HevcVector hevcVectors[] = {
  {2,2,8,128,32,4096,8192,16384,5652480,512,453888,115712},
  {2,2,10,256,32,8192,12288,16384,5652480,512,453888,115712},
  {160,96,8,256,96,24576,36864,49152,5652480,15360,1568256,305152},
  {160,96,10,512,96,49152,73728,45056,5652480,15360,1568256,305152},
  {320,240,8,384,256,98304,147456,155648,5652480,76800,1636864,510976},
  {320,240,10,768,256,196608,294912,196608,5652480,76800,1636864,510976},
  {1920,1088,8,1920,1088,2088960,3133440,3153920,12533760,2088960,1668352,2920448},
  {1920,1088,10,3840,1088,4177920,6266880,4210688,12533760,2088960,1668352,2920448},
  {3840,2160,8,3840,2176,8355840,12533760,12591104,49766400,8294400,1766144,5956096},
  {3840,2160,10,7680,2176,16711680,25067520,16736256,49766400,8294400,1766144,5956096},
  {3840,2174,8,3840,2176,8355840,12533760,12591104,50135040,8355840,1766144,5960192},
  {3840,2174,10,7680,2176,16711680,25067520,16818176,50135040,8355840,1766144,5960192},
  {3840,2176,8,3840,2176,8355840,12533760,12591104,50135040,8355840,1766144,5960192},
  {3840,2176,10,7680,2176,16711680,25067520,16818176,50135040,8355840,1766144,5960192},
};
static unsigned extraArenas = 0;
static void invalidTableRangeTest() {
  Layout layout;
  CHECK(layout.init());
  const unsigned count = vsmmu::sessionTablePages(layout.arenaBytes());
  std::vector<uint64_t> words(count * 512), pages(layout.arenaBytes() / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096;
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = kXnuDramBase + 0x1000000 + i * 4096;
  vsmmu::Tables t{words.data(), kXnuDramEnd - 4096, count};
  const auto untouched = words;
  CHECK(!vsmmu::build(t, uc.data(), unsigned(uc.size()), kXnuDramBase + 0x800000) && words == untouched);
  words = untouched;
  t.cpu = words.data();
  CHECK(!buildArena(t, layout, pages.data()) && words == untouched);
}
static void verifyArena(const Layout &l) {
  const unsigned pageCount = l.arenaBytes() / 4096;
  const unsigned tableCount = vsmmu::sessionTablePages(l.arenaBytes());
  CHECK(tableCount == 4 + (l.hevc || l.avcWide ? (l.bytes + 2097151) / 2097152 : 128));
  std::vector<uint64_t> words(tableCount * 512), pages(pageCount), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < pages.size(); ++i)
    pages[i] = kXnuDramBase + 0x100000000ull + uint64_t((i * 149u) % pageCount) * 4096;
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + 0x1000000 + uint64_t(i) * 4096;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tableCount};
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), kXnuDramBase + 0x3000000));
  CHECK(buildArena(t, l, pages.data()));
  unsigned mapped = 0, unmapped = 0;
  for (unsigned i = 0; i < pageCount; ++i) {
    const bool present = l.mapped(i);
    mapped += present; unmapped += !present;
    CHECK(vsmmu::walk(t, kArenaBase + i * 4096) == (present ? pages[i] : 0));
    CHECK(vsmmu::walk(t, kArenaBase + i * 4096 + 4095) == (present ? pages[i] + 4095 : 0));
  }
  CHECK(mapped && unmapped >= l.used * 4);
  CHECK(vsmmu::walk(t, kArenaBase - 1) == kXnuDramBase + 0x3000fff);
  CHECK(!vsmmu::walk(t, kArenaBase + l.arenaBytes()));
  CHECK(!vsmmu::walk(t, 0xc0000000));
  // Every dynamic L3 page is backed by exactly the expected table page.
  for (unsigned i = 0; i < tableCount - 4; ++i)
    CHECK(words[512 + ((kArenaBase >> 21) & 511u) + i] == vsmmu::tableDesc(t.pa + (4 + i) * 4096));
  CHECK(!buildArena(t, l, nullptr));
  const unsigned savedCount = t.pageCount;
  t.pageCount = savedCount + 1;
  CHECK(!buildArena(t, l, pages.data()));
  t.pageCount = savedCount;
  const unsigned last = (l.buf[l.used - 1].off + l.buf[l.used - 1].capacity - 1) / 4096;
  const uint64_t saved = pages[last];
  for (uint64_t bad : {saved + 1, kXnuDramBase - 4096, kXnuDramEnd, kExtraArenaBase - 4096, kExtraArenaEnd, kExtraArenaBase + 1,
                       0x9c300000ull /* the video carve-out */, 0x9d200000ull /* cdsp */}) {
    pages[last] = bad;
    CHECK(!buildArena(t, l, pages.data()));
  }
  // S3 (DarwinBoot 0005, stage 3): pages of the CMA block and of video's DXE run are arena pages too; their edges are not.
  for (uint64_t good : {kExtraDxeBase, kExtraDxeEnd - 4096, kExtraCmaBase, kExtraCmaEnd - 4096}) {
    pages[last] = good;
    CHECK(buildArena(t, l, pages.data()));
  }
  for (uint64_t bad : {kExtraDxeBase - 4096, kExtraDxeEnd, kExtraCmaBase - 4096, kExtraCmaEnd, 0xd3400000ull /* dxe-gpu */,
                       0xa8000000ull /* the Kernel area (GPU) */}) {
    pages[last] = bad;
    CHECK(!buildArena(t, l, pages.data()));
  }
  pages[last] = saved;
  CHECK(buildArena(t, l, pages.data()));
  // RAM16G: the same arena backed by the region0 run (2 MiB slabs, here in reverse slab order), and mixed with XNU pages; only
  // arenas the run holds (the AVC 256 MiB one; HEVC's larger ones stay XNU-backed).
  if (uint64_t(pageCount) * 4096 <= kExtraArenaEnd - kExtraArenaBase) {
    using namespace pianoxram;
    const uint8_t property[kMaxRuns * kRecordBytes] = {
        0, 0, 0, 0x80, 8, 0, 0, 0, 0, 0, 0x20, 0, 0, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0, // GPU
        0, 0, 0xe0, 0x89, 0, 0, 0, 0, 0, 0, 0x20, 0x11, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, // modem
        0, 0, 0xe0, 0x9e, 0, 0, 0, 0, 0, 0, 0x60, 4, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0, 0, // pil-tail
    };
    {
      // S3: modem (stage 1), the CMA block (use 0, stage 2, served to video by piano-extra-ram-any=3) and dxe-video (stage 3):
      // 684 MiB at stage 3, the modem run alone at stage 1 (the 0002 FD's records, or no stage argument).
      const uint8_t s3[kMaxRuns * kRecordBytes] = {
          0, 0, 0xe0, 0x89, 0, 0, 0, 0, 0, 0, 0x20, 0x11, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, // modem
          0, 0, 0x80, 0xe3, 0, 0, 0, 0, 0, 0, 0, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,    // cma-block
          0, 0, 0xa0, 0xbd, 0, 0, 0, 0, 0, 0, 0xa0, 0x09, 0, 0, 0, 0, 0, 0, 0, 0, 3, 0, 0, 0, // dxe-video
      };
      Config c{UseVideo};
      c.anyOwner = UseVideo;
      c.stage = 3;
      Pool p3;
      CHECK(p3.load(s3, sizeof s3, c) == 3 && p3.count == 3);
      CHECK(p3.runs[0].slabs + p3.runs[1].slabs + p3.runs[2].slabs == 342);
      for (unsigned i = 0; i < 3; ++i)
        for (uint64_t pa = p3.runs[i].first; pa < p3.runs[i].first + uint64_t(p3.runs[i].slabs) * kSlab; pa += kSlab)
          CHECK(arenaPagePa(pa) && arenaPagePa(pa + kSlab - 4096));
      c.stage = 1;
      CHECK(p3.load(s3, sizeof s3, c) == 1 && p3.runs[0].state == StateOurs && p3.runs[1].state == StateRefused &&
            p3.runs[2].state == StateRefused);
      c.stage = 3;
      c.stageLimit = 1;   // the consumer's cap wins over the argument
      CHECK(p3.load(s3, sizeof s3, c) == 1);
    }
    Pool pool;
    CHECK(pool.load(property, sizeof property, Config{UseVideo}) == 1 && pool.count == 3);
    CHECK(pool.runs[0].state == StateOtherUse && pool.runs[2].state == StateOtherUse);
    const auto &modem = pool.runs[1];
    CHECK(modem.state == StateOurs && modem.first == kExtraArenaBase && modem.slabs == 137);
    ++extraArenas;
    std::vector<uint64_t> extra(pageCount);
    const unsigned slabs = (pageCount + 511) / 512;
    CHECK(slabs <= modem.slabs);
    for (unsigned i = 0; i < pageCount; ++i) extra[i] = modem.slab(slabs - 1 - i / 512) + (i % 512) * 4096ull;
    CHECK(extra.back() < kExtraArenaEnd);
    CHECK(buildArena(t, l, extra.data()));
    for (unsigned i = 0; i < pageCount; ++i) CHECK(vsmmu::walk(t, kArenaBase + i * 4096 + 8) == (l.mapped(i) ? extra[i] + 8 : 0));
    extra[0] = pages[0];
    CHECK(buildArena(t, l, extra.data()));
  }
  CHECK(buildArena(t, l, pages.data()));
  // Rebuilding with fewer allocated slots must not leave an old valid PTE.
  Layout shortened = l;
  shortened.used -= 2;
  CHECK(buildArena(t, shortened, pages.data()));
  CHECK(!vsmmu::walk(t, kArenaBase + last * 4096));
}
static void residentArenaTest() {
  constexpr unsigned tableCount = vsmmu::kSessionTablePages;
  std::vector<uint64_t> words(tableCount * 512), pages(kAvcArenaBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096ull;
  for (unsigned i = 0; i < pages.size(); ++i) pages[i] = kXnuDramBase + 0x100000000ull + i * 4096ull;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tableCount};
  const uint64_t scratch = kXnuDramBase + 0x3000000;
  CHECK(vsmmu::build(t, uc.data(), unsigned(uc.size()), scratch));
  Layout layout;
  CHECK(layout.init(1920,1088));
  CHECK(buildArena(t,layout,pages.data(),kAvcArenaBytes));
  layout.buf[0].queued = layout.buf[0].readonly = layout.buf[0].pendingRelease = true;
  const uint64_t queuePage = vsmmu::walk(t,kIovaBase);
  const std::vector<uint64_t> links(words.begin(),words.begin()+vsmmu::kTablePages*512);
  CHECK(layout.initHevc(1920,1088,10));
  CHECK(layout.arenaBytes() == 128 * 1024 * 1024);
  CHECK(!layout.buf[0].queued && !layout.buf[0].readonly && !layout.buf[0].pendingRelease);
  CHECK(buildArena(t,layout,pages.data(),kAvcArenaBytes));
  CHECK(std::equal(links.begin(),links.end(),words.begin()));
  CHECK(vsmmu::walk(t,kIovaBase) == queuePage);
  for (unsigned i = 0; i < pages.size(); ++i)
    CHECK(vsmmu::walk(t,kArenaBase+i*4096) == (layout.mapped(i) ? pages[i] : 0));
  CHECK(layout.init(1920,1088));
  CHECK(buildArena(t,layout,pages.data(),kAvcArenaBytes));
}
static void mixedAllocationTest() {
  using namespace pianoxram;
  for (unsigned args = 0; args < 8; ++args)
    CHECK(mixedArenaRequested(args & 1, (args >> 1) & 1, (args >> 2) & 1) == (args == 7));
  CHECK(!mixedArenaRequested(2,1,1) && !mixedArenaRequested(1,2,1) && !mixedArenaRequested(1,1,2));

  for (unsigned free : {0u, 1u, 3u, 4u}) {
    // Two disjoint modem records with a slab-sized gap. The production pool
    // supplies the slabs in record order and accounts for the allocation.
    const uint8_t prop[] = {
      0,0,0xe0,0x89,0,0,0,0, 0,0,0x40,0,0,0,0,0, 0,0,0,0, 3,0,0,0,
      0,0,0x40,0x8a,0,0,0,0, 0,0,0x40,0,0,0,0,0, 0,0,0,0, 3,0,0,0,
    };
    for (bool exhaust : {false, true}) {
      Pool pool;
      CHECK(pool.load(prop, sizeof prop, Config{UseVideo}) == 2);
      pool.runs[0].tested = pool.runs[1].tested = 1;
      uint64_t held[4]{}, reserved[4]{};
      if (free != 4) CHECK(pool.take(4 - free, false, held));
      unsigned slabs = 0, attempts = 0;
      uint32_t managed = 0;
      const auto take = [&](unsigned n) { return pool.take(n, false, reserved); };
      const auto allocate = [&](uint32_t bytes) { ++attempts; managed = bytes; return !exhaust; };
      const bool ok = allocateMixedArena(3 * kSlab, pool.freeSlabs(), slabs, take, allocate);
      const unsigned expected = std::min(free, 3u);
      CHECK(ok == (!exhaust || expected == 3));
      CHECK(slabs == expected && pool.usedSlabs() == 4 - free + expected);
      CHECK(attempts == (expected < 3) && managed == (3 - expected) * kSlab);
      if (free == 4) CHECK(reserved[0] == kExtraArenaBase && reserved[2] == kExtraArenaBase + 3 * kSlab);
      for (unsigned i = 0; i < slabs; ++i) CHECK(pool.give(reserved[i]));
      CHECK(pool.freeSlabs() == free);
    }
  }
  for (unsigned free : {0u, 64u, 137u, 249u, 342u, 400u}) {
    const unsigned expected = std::min(free, 249u);
    for (bool haveXnu : {false, true}) {
      unsigned staged = 0, taken = 0;
      uint32_t managed = 0;
      const bool ok = allocateMixedArena(kWideReservationBytes, free, staged,
        [&](unsigned n) { taken = n; return true; },
        [&](uint32_t n) { managed = n; return haveXnu; });
      CHECK(ok == haveXnu && staged == expected && taken == expected);
      CHECK(managed == (908u - 2 * expected) << 20);
      if (free >= 137) CHECK(908u - (managed >> 20) == 2 * expected);
    }
  }
  unsigned slabs = 0;
  CHECK(!allocateMixedArena(4096, 1, slabs, [](unsigned) { return true; }, [](uint32_t) { return true; }));
  CHECK(!allocateMixedArena(kSlab, 1, slabs, [](unsigned) { return false; }, [](uint32_t) { return true; }));
  CHECK(slabs == 0);
}

static void mixedPageTableTest() {
  Layout layout;
  const uint32_t bytes = mixedArenaLayout(layout);
  CHECK(bytes == 908 * 1024 * 1024 && bytes == layout.arenaBytes() * 2 && bytes == kWideReservationBytes);
  CHECK(wideReservationHeld(bytes, 274u << 20) && wideReservationHeld(bytes, 0) && !wideReservationHeld(kAvcArenaBytes, 0));
  const unsigned count = bytes / 4096;
  const unsigned tables = vsmmu::sessionTablePages(bytes);
  std::vector<uint64_t> words(tables * 512), pages(count), uc(vsmmu::kUcPages);
  // Exercise the end of the modem span with a gap in the region0 prefix.
  constexpr uint32_t seam = kExtraArenaEnd - kExtraArenaBase - pianoxram::kSlab;
  for (unsigned i = 0; i < count; ++i) {
    const uint32_t offset = i * 4096;
    pages[i] = offset < seam ? kExtraArenaBase + offset + (offset < pianoxram::kSlab ? 0 : pianoxram::kSlab) :
                              kXnuDramBase + 0x10000000 + 8192ull * (i - seam / 4096);
  }
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096ull;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tables};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), kXnuDramBase + 0x3000000));
  // Both daily boot captures offered all 342 slabs. Replay a full three-run
  // reservation through the same guarded page-table build as the boot check.
  std::vector<uint64_t> stage3;
  const uint64_t runs[][2] = {{kExtraArenaBase, kExtraArenaEnd}, {kExtraCmaBase, kExtraCmaEnd}, {kExtraDxeBase, kExtraDxeEnd}};
  for (const auto &run : runs)
    for (uint64_t pa = run[0]; pa < run[1]; pa += 4096) stage3.push_back(pa);
  CHECK(stage3.size() == (684u * 1024 * 1024) / 4096);
  // The remaining 224 MiB of the dual reservation comes from XNU.
  for (unsigned i = unsigned(stage3.size()); i < count; ++i)
    stage3.push_back(kXnuDramBase + 0x20000000ull + 8192ull * (i - (684u * 1024 * 1024) / 4096));
  CHECK(stage3.size() == count && buildArena(t, layout, stage3.data(), bytes));
  CHECK(buildArena(t, layout, pages.data(), bytes));
  unsigned crossings = 0;
  for (unsigned i = 0; i < layout.used; ++i) {
    const Buffer &b = layout.buf[i];
    if (!crossesArenaBoundary(b, seam)) continue;
    ++crossings;
    CHECK(vsmmu::walk(t, b.iova()) == pages[b.off / 4096]);
    const uint32_t loanSeam = seam - b.off;
    CHECK(vsmmu::walk(t, b.iova() + loanSeam - 1) == kExtraArenaEnd - 1);
    CHECK(vsmmu::walk(t, b.iova() + loanSeam) == kXnuDramBase + 0x10000000);
    CHECK(vsmmu::walk(t, b.iova() + b.size - 1) == pages[(b.off + b.size - 1) / 4096] + (b.size - 1) % 4096);
  }
  CHECK(crossings == 1);
  for (unsigned i = 0; i < count; ++i)
    CHECK(words[vsmmu::kTablePages * 512 + i] == (layout.mapped(i) ? vsmmu::pageDesc(pages[i]) : 0));
  CHECK(!vsmmu::walk(t, kArenaBase + bytes));
  const unsigned seamPage = seam / 4096;
  const uint64_t saved = pages[seamPage];
  pages[seamPage]++;
  CHECK(!buildArena(t, layout, pages.data(), bytes));
  pages[seamPage] = saved;
  const uint64_t across[] = {pages[seamPage - 1], pages[seamPage]};
  // A shorter video run can put the region0/XNU seam inside a RAW loan.
  Layout rawLayout;
  CHECK(rawLayout.initHevc(1920,1088,10));
  const Buffer &raw = *rawLayout.find(Raw,0);
  const uint32_t rawSeam = (raw.off + pianoxram::kSlab) & ~(pianoxram::kSlab - 1);
  CHECK(crossesArenaBoundary(raw, rawSeam) && rawSeam < seam);
  for (unsigned i = rawSeam / 4096; i < count; ++i)
    pages[i] = kXnuDramBase + 0x10000000 + 8192ull * (i - rawSeam / 4096);
  CHECK(buildArena(t, rawLayout, pages.data(), bytes));
  const uint32_t loanOffset = rawSeam - raw.off;
  CHECK(vsmmu::walk(t, raw.iova() + loanOffset - 1) == pages[rawSeam / 4096 - 1] + 4095);
  CHECK(vsmmu::walk(t, raw.iova() + loanOffset) == kXnuDramBase + 0x10000000);
  t.pa++;
  CHECK(!buildArena(t, layout, pages.data(), bytes));
  t.pa = kXnuDramEnd - 4096;
  CHECK(!buildArena(t, layout, pages.data(), bytes));

  uint64_t alias[1024] = {};
  const auto physical = [&](const volatile uint64_t *address) { return across[(address - alias) / 512]; };
  int failedPage;
  uint64_t resolved;
  CHECK(!mixedAliasFailure(alias, across, 2, physical, [] {}, failedPage, resolved) && failedPage == -1 && !resolved);
  alias[0] = 0;
  const char *translation = mixedAliasFailure(alias, across, 2, [&](const volatile uint64_t *) { return across[0]; }, [] {}, failedPage, resolved);
  CHECK(translation && !strcmp(translation, "alias-translation") && failedPage == 1 && resolved == across[0]);
  CHECK(alias[0] == 0); // failed translation check did not touch the alias
  // Replay every golden page through an independent mixed-descriptor VA model.
  std::vector<uint64_t> view(bytes / sizeof(uint64_t)), golden(stage3);
  constexpr unsigned modemPages = (274u << 20) / 4096;
  for (unsigned i = modemPages; i < count; ++i)
    golden[i] = kXnuDramBase + uint64_t(i - modemPages) * 8192;
  const auto mapped = [&](const volatile uint64_t *va) {
    const unsigned i = unsigned((va - view.data()) / 512);
    return i < modemPages ? kExtraArenaBase + uint64_t(i) * 4096 : kXnuDramBase + uint64_t(i - modemPages) * 8192;
  };
  CHECK(!mixedAliasFailure(view.data(), golden.data(), count, mapped, [] {}, failedPage, resolved));
  CHECK(failedPage == -1 && resolved == 0);
  const auto partial = [&](const volatile uint64_t *va) { return va == view.data() ? stage3[0] : uint64_t(0); };
  translation = mixedAliasFailure(view.data(), stage3.data(), count, partial, [] { CHECK(false); }, failedPage, resolved);
  CHECK(translation && !strcmp(translation, "alias-translation") && failedPage == 1 && resolved == 0);
  unsigned syncs = 0;
  const char *pattern = mixedAliasFailure(alias, across, 2, physical, [&] { if (++syncs == 1) alias[512] ^= 1; }, failedPage, resolved);
  CHECK(pattern && !strcmp(pattern, "alias-pattern") && failedPage == 1);
  CHECK(syncs == 2 && alias[0] == 0 && alias[512] == 0);
}
static void dualArenaTest() {
  Layout first, second;
  CHECK(first.initHevc(3840,2176,10,8) && second.initHevc(3840,2176,10,8));
  CHECK(first.bytes == 474841088 && first.arenaBytes() == kDualSessionBytes);
  CHECK(first.setBase(kArenaBase) && second.setBase(kSecondArenaBase));
  first.apertureBytes = kDualSessionBytes;
  second.apertureBytes = kDualSessionBytes;
  CHECK(first.find(Raw,0)->iova() == 0x89908000 && second.find(Raw,0)->iova() == 0xa5f08000);
  constexpr unsigned tableCount = vsmmu::kMaxSessionTablePages;
  std::vector<uint64_t> words(tableCount * 512), a(kDualSessionBytes / 4096), b(kDualSessionBytes / 4096), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096ull;
  for (unsigned i = 0; i < a.size(); ++i) {
    a[i] = kXnuDramBase + 0x100000000ull + i * 4096ull;
    b[i] = kXnuDramBase + 0x200000000ull + i * 4096ull;
  }
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tableCount};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), kXnuDramBase + 0x3000000));
  CHECK(buildArena(t, first, a.data(), kWideReservationBytes));
  CHECK(buildArena(t, second, b.data(), kWideReservationBytes));
  for (unsigned i = 0; i < first.used; ++i) {
    const Buffer &x = first.buf[i], &y = second.buf[i];
    CHECK(vsmmu::walk(t, x.iova()) == a[x.off / 4096]);
    CHECK(vsmmu::walk(t, y.iova()) == b[y.off / 4096]);
    CHECK(x.iova() + x.capacity < second.base && y.iova() >= second.base);
  }
  const unsigned secondLeaf = vsmmu::kTablePages * 512 + (kDualSessionBytes / (2 * 1024 * 1024)) * 512;
  const std::vector<uint64_t> preserved(words.begin() + secondLeaf, words.end());
  CHECK(first.initHevc(1920,1088,10,8));
  CHECK(buildArena(t, first, a.data(), kWideReservationBytes));
  CHECK(std::equal(preserved.begin(), preserved.end(), words.begin() + secondLeaf));
  for (unsigned i = 0; i < second.used; ++i) {
    const Buffer &y = second.buf[i];
    CHECK(vsmmu::walk(t, y.iova() + y.capacity - 1) == b[(y.off + y.capacity - 1) / 4096] + ((y.capacity - 1) & 4095));
  }
  const uint64_t saved = b[0];
  b[0] = 1;
  CHECK(!buildArena(t, second, b.data(), kWideReservationBytes));
  b[0] = saved;
  CHECK(buildArena(t, second, b.data(), kWideReservationBytes));
}
static void hevcTests() {
  CHECK(kAvcArenaBytes == 256 * 1024 * 1024 && kArenaBytes == 768 * 1024 * 1024);
  CHECK(kArenaPages == 232448 && vsmmu::kSessionTablePages == 132 && vsmmu::kMaxSessionTablePages == 458);
  CHECK(vsmmu::sessionTablePages(kAvcArenaBytes) == 132 && vsmmu::sessionTablePages(kArenaBytes) == 388);
  CHECK(vsmmu::sessionTablePages(kWideReservationBytes) == 458);
  CHECK(!vsmmu::sessionTablePages(0) && !vsmmu::sessionTablePages(1));
  CHECK(!vsmmu::sessionTablePages(kWideReservationBytes + 2 * 1024 * 1024) && !vsmmu::sessionTablePages(UINT32_MAX));
  CHECK(kArenaBase + kWideReservationBytes == 0xb9000000 && kSecondArenaBase == 0x9ca00000);
  for (const auto &v : hevcVectors) {
    Layout l;
    CHECK(l.initHevc(v.w, v.h, v.depth));
    const auto &g = l.hevcGeometry;
    CHECK(l.general && l.hevc && !l.geometry.width && l.arenaLimit() == kArenaBytes);
    CHECK(l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152);
    CHECK(!(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 8 && l.scratchCount() == 4 && l.scratchSets() == 1 && l.used == 23);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == v.depth);
    CHECK(g.stride == v.stride && g.scanlines == v.rows && g.comvPerPicture == v.motion);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.motion * 4 + 512);
    CHECK(l.scratchSize(1,8) == v.motion * 8 + 512 && l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(!l.scratchSize(1,0) && !l.scratchSize(1,11) && !l.scratchSize(4,4));
    CHECK(l.find(Persist,0) && l.find(Persist,0)->capacity == 422144);
    CHECK(l.find(Raw,7) && l.find(Dpb,7) && !l.find(Raw,8) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0);
      CHECK(a && a->capacity == l.scratchSize(i,8) && !l.find(scratchType[i],1));
    }
    verifyLayout(l);
    verifyArena(l);
  }
  // The admitted 1080p budgets include all stream-required buffers and invalid
  // guards (eight here), not a fixed ten-picture reservation.
  for (unsigned depth : {8u,10u}) {
    Layout l;
    CHECK(l.initHevc(1920,1088,depth));
    CHECK(l.bytes == (depth == 8 ? 99287040u : 132710400u));
    CHECK(l.arenaBytes() == (depth == 8 ? 100663296u : 134217728u));
    CHECK(vsmmu::sessionTablePages(l.arenaBytes()) == (depth == 8 ? 52u : 68u));
    const unsigned span = l.arenaBytes();
    // PSC adoption changes geometry/payload sizes, never reserved capacities.
    CHECK(l.hevcGeometry.configure(1920,1080,depth));
    l.find(Dpb,0)->size = l.hevcGeometry.dpb;
    CHECK(l.arenaBytes() == span);
    CHECK(l.init(1920,1088) && l.arenaBytes() == kAvcArenaBytes);
    CHECK(l.initHevc(1920,1088,depth) && l.arenaBytes() == span);
  }
  // Literal budgets independently calculated for one scratch generation, both
  // inputs and N split DPB/RAW pairs. Each capacity has its own 16 KiB guard.
  static constexpr uint32_t bytes[2][7] = {
    {206667776,240189440,273711104,307232768,340754432,374276096,407797760},
    {273711104,323993600,374276096,424558592,474841088,525123584,575406080},
  };
  for (unsigned depth = 8; depth <= 10; depth += 2) {
    Layout full;
    CHECK(full.initHevc(3840,2176,depth,10));
    CHECK(full.bytes == bytes[(depth - 8) / 2][6]);
    for (unsigned n = 4; n <= 10; ++n) {
      Layout l;
      CHECK(l.initHevc(3840,2176,depth,n));
      l.used = l.bytes = 0;
      CHECK(l.add(Bitstream,0,kInputBytes,1) && l.add(Bitstream,1,kInputBytes,1) && l.add(Persist,0,422144,0));
      for (unsigned i = 0; i < 4; ++i) CHECK(l.add(scratchType[i],0,l.scratchSize(i,n),1));
      for (unsigned i = 0; i < n; ++i) CHECK(l.add(Dpb,i,l.dpbBytes(),2) && l.add(Raw,i,l.rawBytes(),2));
      CHECK(l.used == 7 + 2 * n && l.bytes == bytes[(depth - 8) / 2][n - 4]);
      verifyLayout(l);
      verifyArena(l);
    }
    CHECK(full.init(1920,1088) && !full.hevc && !full.hevcGeometry.width && full.arenaBytes() == kAvcArenaBytes);
    CHECK(full.initHevc(3840,2176,depth) && full.init() && !full.hevc && !full.hevcGeometry.width);
  }
  const uint32_t invalid[][3] = {
    {0,96,8},{160,0,8},{161,96,8},{160,95,10},{3842,2176,10},{3840,2178,10},
    {160,96,0},{160,96,9},{160,96,12},{UINT32_MAX,UINT32_MAX,10},{3840,2176,UINT32_MAX},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initHevc(3840,2176,10));
    CHECK(!l.initHevc(v[0],v[1],v[2]));
    CHECK(!l.hevc && !l.general && !l.used && !l.bytes && !l.hevcGeometry.width && !l.geometry.width);
  }
  for (bool hevc : {false,true}) {
    Layout l;
    l.hevc = hevc;
    const uint32_t limit = l.arenaLimit();
    if(hevc) CHECK(!l.arenaBytes());
    CHECK(!l.add(Raw,0,0,2) && !l.add(Raw,0,UINT32_MAX,2));
    CHECK(!l.used && !l.bytes);
    CHECK(l.add(Raw,0,limit - 16384,2));
    CHECK(l.bytes == limit && l.arenaBytes() == limit && !l.add(Raw,1,1,2) && l.used == 1);
    CHECK(!l.mapped((l.arenaBytes() - 16384) / 4096));
    l.bytes = UINT32_MAX;
    if(hevc) CHECK(!l.arenaBytes());
    CHECK(!l.add(Raw,1,4096,2) && l.used == 1 && l.bytes == UINT32_MAX);
    l.bytes = 0; l.used = kSlots;
    CHECK(!l.add(Raw,1,4096,2) && l.used == kSlots && !l.bytes);
  }
}
// VP9 (VP9-NATIVE-DESIGN.md section 3): the sizes re-expressed from the pinned iris_vpu_buffer.c formulas, verified
// against an independent transcription of the same source. The scratch generation holds BIN and LINE only, the inputs
// are the doubled 14,155,776, PERSIST is the fixed 9,268,992, and there is no COMV/NON_COMV/PARTIAL. References and the
// linear output reuse the verified HevcGeometry QC08C/QC10C/RAW formulas verbatim (the design's 3,215,360 DPB figure
// is superseded by the pinned-source formula the HEVC vectors already verify: 3,153,920 at 1080p8).
static void vp9Tests() {
  struct Vector { uint32_t w, h, depth, bin, line; };
  static constexpr Vector vectors[] = {
    {1280, 720, 8, 5652480, 259328},
    {1280, 736, 8, 5652480, 262400},
    {1600, 896, 8, 8601600, 327936},
    {1920, 1088, 8, 12533760, 406784},
    {1920, 1088, 10, 12533760, 406784},
    {3840, 2160, 8, 49766400, 935168},
    {3840, 2176, 8, 50135040, 938240},
  };
  CHECK(Vp9Geometry::PersistBytes == 9268992 && Vp9Geometry::InputBytes == 14155776);
  CHECK(Vp9Geometry::MaxN == 9 && Vp9Geometry::ScratchCount == 2);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.initVp9(v.w, v.h, v.depth));
    const auto &g = l.vp9Geometry;
    CHECK(l.general && l.vp9 && !l.hevc && !l.avcWide && !l.geometry.width && !l.hevcGeometry.width);
    CHECK(l.arenaLimit() == kArenaBytes && l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 &&
          !(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 9 && l.scratchCount() == 2 && l.scratchSets() == 1 && l.used == 23);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == v.depth);
    CHECK(g.bin == v.bin && g.line == v.line);
    CHECK(l.persistBytes() == 9268992);
    CHECK(l.find(Bitstream, 0) && l.find(Bitstream, 0)->capacity == 14155776 &&
          l.find(Bitstream, 1) && l.find(Bitstream, 1)->capacity == 14155776);
    CHECK(l.find(Persist, 0) && l.find(Persist, 0)->capacity == 9268992);
    CHECK(l.scratchSize(0, 9) == v.bin && l.scratchSize(1, 9) == v.line);
    CHECK(!l.scratchSize(2, 9) && !l.scratchSize(4, 9));
    CHECK(l.scratchBufType(0) == Bin && l.scratchBufType(1) == Line);
    // One complete scratch generation; no COMV/NON_COMV/PARTIAL exists.
    for (unsigned i = 0; i < 2; ++i) {
      const Buffer *a = l.find(l.scratchBufType(i), 0);
      CHECK(a && a->capacity == l.scratchSize(i, 9) && !l.find(l.scratchBufType(i), 1));
    }
    CHECK(!l.find(Comv, 0) && !l.find(NonComv, 0) && !l.find(Partial, 0));
    CHECK(l.find(Raw, 8) && l.find(Dpb, 8) && !l.find(Raw, 9) && !l.find(Dpb, 9));
    // References and the linear output are HEVC's verified formulas, unchanged.
    HevcGeometry h;
    CHECK(h.configure(v.w, v.h, v.depth));
    CHECK(g.raw == h.raw && g.dpb == h.dpb && g.stride == h.stride && g.scanlines == h.scanlines && g.uvOffset == h.uvOffset);
    CHECK(l.rawBytes() == h.raw && l.dpbBytes() == h.dpb && l.uvOffset() == h.uvOffset);
    if (v.w == 1920 && v.h == 1088 && v.depth == 8)
      CHECK(g.raw == 3133440 && g.dpb == 3153920);   // the design's pinned 1080p8 output pair
    verifyLayout(l);
    // The whole VP9 layout, guards included, fits either 454 MiB session aperture.
    Layout r;
    const uint32_t reserved = mixedArenaLayout(r);
    CHECK(reserved == 908u * 1024 * 1024 && l.arenaBytes() <= kDualSessionBytes);
    // A PSC that adopts a smaller coded size keeps the aperture and the capacities of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.vp9Geometry.configure(v.w, v.h - 16, v.depth) && l.arenaBytes() == span && l.maxN() == 9);
    CHECK(l.init(1920, 1088) && !l.vp9 && l.general && !l.vp9Geometry.width);
    CHECK(l.initVp9(v.w, v.h, v.depth) && l.vp9 && l.general && l.arenaBytes() == span);
    CHECK(l.init() && !l.vp9 && !l.general && l.arenaBytes() == kAvcArenaBytes);
    CHECK(l.initHevc(1920, 1088, 10) && !l.vp9);
  }
  const uint32_t invalid[][3] = {
    {0, 96, 8}, {160, 0, 8}, {161, 96, 8}, {160, 95, 10}, {4098, 2176, 10}, {4096, 2178, 10},
    {160, 96, 0}, {160, 96, 9}, {160, 96, 12},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initVp9(1920, 1088, 8));
    CHECK(!l.initVp9(v[0], v[1], v[2]));
    CHECK(!l.vp9 && !l.general && !l.used && !l.bytes && !l.vp9Geometry.width);
  }
}

// AV1 (AV1-RESEARCH.md section 3): two 7077888-byte inputs (no VP9 doubling), the fixed
// 1865728 persist, the four-scratch generation BIN/COMV/LINE/PARTIAL (no NON_COMV), eleven
// DPB/RAW pairs from the firmware minimum, HEVC's verified DPB/RAW formulas verbatim, and
// and the whole reserved layout inside either 454 MiB session aperture - the wide 4K span
// computed from Av1Geometry::arenaBytes is the same budget the admission gate checks.
static void av1Tests() {
  struct Vector { uint32_t w, h, bin, comv, line, partial, partialCapacity; };
  static constexpr Vector vectors[] = {
    {1280, 736, 5652480, 337920, 1773568, 1998848, 1998848},
    {1920, 1088, 12533760, 760320, 2678272, 4628480, 4628480},
    {3840, 2176, 50135040, 2872320, 5380608, 16818176, 17653760},
  };
  CHECK(Av1Geometry::PersistBytes == 1865728 && Av1Geometry::InputBytes == 7077888);
  CHECK(Av1Geometry::MaxN == 11 && Av1Geometry::ScratchCount == 4);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.initAv1(v.w, v.h, 8));
    const auto &g = l.av1Geometry;
    CHECK(l.general && l.av1 && !l.vp9 && !l.hevc && !l.avcWide && !l.geometry.width && !l.hevcGeometry.width && !l.vp9Geometry.width);
    CHECK(l.arenaLimit() == kArenaBytes && l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 &&
          !(l.arenaBytes() & 2097151));
    CHECK(l.maxN() == 11 && l.scratchCount() == 4 && l.scratchSets() == 1 && l.used == 29);
    CHECK(g.width == v.w && g.height == v.h && g.bitDepth == 8);
    CHECK(g.bin == v.bin && g.line == v.line && g.partial == v.partial);
    CHECK(g.comvPerUnit == v.comv && l.scratchSize(1, 11) == v.comv * 11);
    CHECK(l.persistBytes() == 1865728);
    CHECK(l.find(Bitstream, 0) && l.find(Bitstream, 0)->capacity == 7077888 &&
          l.find(Bitstream, 1) && l.find(Bitstream, 1)->capacity == 7077888);
    CHECK(l.find(Persist, 0) && l.find(Persist, 0)->capacity == 1865728);
    CHECK(l.scratchSize(0, 11) == v.bin && l.scratchSize(2, 11) == v.line && l.scratchSize(3, 11) == v.partial);
    CHECK(!l.scratchSize(4, 11));
    CHECK(l.scratchBufType(0) == Bin && l.scratchBufType(1) == Comv && l.scratchBufType(2) == Line && l.scratchBufType(3) == Partial);
    // One complete scratch generation; no NON_COMV exists.
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(l.scratchBufType(i), 0);
      const uint32_t size = l.scratchSize(i, 11);
      const uint32_t capacity = i == 3 ? v.partialCapacity : size;
      CHECK(a && a->capacity == capacity && !l.find(l.scratchBufType(i), 1));
    }
    CHECK(!l.find(NonComv, 0));
    CHECK(l.find(Raw, 10) && l.find(Dpb, 10) && !l.find(Raw, 11) && !l.find(Dpb, 11));
    // References and the linear output are HEVC's verified formulas, unchanged.
    HevcGeometry h;
    CHECK(h.configure(v.w, v.h, 8));
    CHECK(g.raw == h.raw && g.dpb == h.dpb && g.stride == h.stride && g.scanlines == h.scanlines && g.uvOffset == h.uvOffset);
    CHECK(l.rawBytes() == h.raw && l.dpbBytes() == h.dpb && l.uvOffset() == h.uvOffset);
    if (v.w == 1920 && v.h == 1088)
      CHECK(g.raw == 3133440 && g.dpb == 3153920);   // the pinned 1080p8 output pair, VP9 parity
    // The computed span the admission gate checks is exactly this layout's reservation.
    CHECK(Av1Geometry::arenaBytes(v.w, v.h, 11) == l.arenaBytes());
    verifyLayout(l);
    // The whole AV1 layout, guards included, fits either 454 MiB session aperture.
    Layout r;
    const uint32_t reserved = mixedArenaLayout(r);
    CHECK(reserved == 908u * 1024 * 1024 && l.arenaBytes() <= kDualSessionBytes);
    // A PSC that adopts a smaller coded size keeps the aperture and the capacities of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.av1Geometry.configure(v.w, v.h - 16, 8) && l.arenaBytes() == span && l.maxN() == 11);
    CHECK(l.init(1920, 1088) && !l.av1 && l.general && !l.av1Geometry.width);
    CHECK(l.initAv1(v.w, v.h, 8) && l.av1 && l.general && l.arenaBytes() == span);
    CHECK(l.init() && !l.av1 && !l.general && l.arenaBytes() == kAvcArenaBytes);
    CHECK(l.initHevc(1920, 1088, 10) && !l.av1);
    CHECK(l.initVp9(1920, 1088, 8) && !l.av1);
  }
  const uint32_t invalid[][3] = {
    {0, 96, 8}, {160, 0, 8}, {161, 96, 8}, {4098, 2176, 8}, {4096, 2178, 8},
    {160, 96, 10}, {160, 96, 9}, {160, 96, 12}, {160, 96, 0},
  };
  for (const auto &v : invalid) {
    Layout l;
    CHECK(l.initAv1(1920, 1088, 8));
    CHECK(!l.initAv1(v[0], v[1], v[2]));
    CHECK(!l.av1 && !l.general && !l.used && !l.bytes && !l.av1Geometry.width);
  }
}

int main() {
  CHECK(fastRpcOverlapsExtraArena(2, kExtraArenaBase));
  CHECK(fastRpcOverlapsExtraArena(4, kExtraArenaBase - PIANO_DSP_MEMORY_SENSORS_BYTES + 4096));
  CHECK(!fastRpcOverlapsExtraArena(2, kExtraArenaBase - PIANO_DSP_MEMORY_SENSORS_BYTES));
  CHECK(!fastRpcOverlapsExtraArena(2, kExtraArenaEnd));
  CHECK(!fastRpcOverlapsExtraArena(2, PIANO_DSP_MEMORY_SENSORS));
  CHECK(!fastRpcOverlapsExtraArena(1, kExtraArenaBase));
  CHECK(!fastRpcOverlapsExtraArena(2, 0));
  CHECK(!fastRpcOverlapsExtraArena(2, UINT64_MAX));
  uint64_t arena[] = {1, 2, 3, 4};
  zeroDeviceArena(reinterpret_cast<volatile uint8_t *>(arena + 1), 2 * sizeof(uint64_t));
  CHECK(arena[0] == 1 && arena[1] == 0 && arena[2] == 0 && arena[3] == 4);
  for (const auto &v : vectors) {
    Layout l;
    CHECK(l.init(v.w, v.h));
    CHECK(l.general && l.maxN() == 16 && l.scratchCount() == 4 && l.scratchSets() == 1 && l.used == 39);
    CHECK(l.geometry.width == v.w && l.geometry.height == v.h);
    CHECK(l.geometry.stride == v.stride && l.geometry.scanlines == v.rows);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.comv4);
    CHECK(l.scratchSize(1,16) == v.comv16 && l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(!l.scratchSize(1,0) && !l.scratchSize(1,17) && !l.scratchSize(4,4));
    CHECK(l.find(Raw,15) && l.find(Dpb,15) && !l.find(Raw,16) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0);
      CHECK(a && a->capacity == l.scratchSize(i,16) && !l.find(scratchType[i],1));
    }
    verifyLayout(l);
    CHECK(!l.hevc && l.arenaBytes() == kAvcArenaBytes);
    if (v.w == 1920) CHECK(l.bytes == 151306240); // 144.3125 MiB, including every guard
  }
  for (const auto &v : wideVectors) {
    Layout l;
    CHECK(l.init(v.w, v.h));
    CHECK(l.general && !l.hevc && l.avcWide && l.maxN() == kWideAvcMaxN && l.scratchCount() == 4 && l.used == 27);
    CHECK(l.arenaLimit() == kArenaBytes && l.arenaBytes() >= l.bytes && l.arenaBytes() - l.bytes < 2097152 && !(l.arenaBytes() & 2097151));
    CHECK(l.geometry.stride == v.stride && l.geometry.scanlines == v.rows);
    CHECK(l.uvOffset() == v.uv && l.rawBytes() == v.raw && l.dpbBytes() == v.dpb);
    CHECK(l.scratchSize(0,4) == v.bin && l.scratchSize(1,4) == v.comv4 && l.scratchSize(1,10) == v.comv16);
    CHECK(l.scratchSize(2,4) == v.non && l.scratchSize(3,4) == v.line);
    CHECK(l.find(Raw,9) && l.find(Dpb,9) && !l.find(Raw,10) && !l.find(Partial,0));
    for (unsigned i = 0; i < 4; ++i) {
      const Buffer *a = l.find(scratchType[i],0);
      CHECK(a && a->capacity == l.scratchSize(i,10));
    }
    verifyLayout(l);
    verifyArena(l);
    // The widest AVC layout fits either session aperture.
    Layout r; const uint32_t reserved = mixedArenaLayout(r);
    CHECK(reserved == 908u * 1024 * 1024 && l.arenaBytes() <= kDualSessionBytes);
    // A PSC that adopts a smaller coded size keeps the wide aperture and cap of the mapped layout.
    const uint32_t span = l.arenaBytes();
    CHECK(l.geometry.configure(v.w, 2160) && l.arenaBytes() == span && l.maxN() == kWideAvcMaxN);
  }
  {
    Layout l;
    CHECK(l.init(4096, 2176) && l.bytes == 392593408u && l.arenaBytes() == 394264576u);
    CHECK(l.init(3840, 2160) && l.bytes == 368787456u && l.arenaBytes() == 369098752u);
    CHECK(l.init(1920, 1088) && !l.avcWide && l.maxN() == 16 && l.arenaBytes() == kAvcArenaBytes);
    CHECK(l.init(1920, 1104) && l.avcWide && l.maxN() == kWideAvcMaxN);
    CHECK(l.initHevc(3840, 2176, 10) && !l.avcWide && l.init() && !l.avcWide);
  }
  Layout legacy;
  CHECK(legacy.init() && !legacy.general && legacy.used == 136 && legacy.bytes == 46678016);
  CHECK(legacy.maxN() == 64 && legacy.scratchCount() == 5 && legacy.find(Partial,0) && !legacy.find(Partial,1));
  CHECK(legacy.rawBytes() == 147456 && legacy.dpbBytes() == 155648 && legacy.uvOffset() == 98304);
  verifyLayout(legacy);
  verifyArena(legacy);
  const uint32_t invalid[][2] = {{0,96},{160,0},{161,96},{160,95},{4098,2176},{4096,2178},{UINT32_MAX,UINT32_MAX}};
  for (const auto &v : invalid) {
    CHECK(!legacy.init(v[0],v[1]));
    CHECK(!legacy.general && !legacy.used && !legacy.bytes && !legacy.geometry.width);
  }
  CHECK(legacy.init(1920,1088) && legacy.init() && !legacy.general && legacy.bytes == 46678016);
  hevcTests();
  vp9Tests();
  av1Tests();
  dualArenaTest();
  residentArenaTest();
  invalidTableRangeTest();
  mixedAllocationTest();
  mixedPageTableTest();
  CHECK(extraArenas > 0);   // the RAM16G region0 backing was exercised
  std::printf("geometry: %s (%u failures, %u arenas also on region0 slabs)\n", failures ? "FAIL" : "PASS", failures, extraArenas);
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
