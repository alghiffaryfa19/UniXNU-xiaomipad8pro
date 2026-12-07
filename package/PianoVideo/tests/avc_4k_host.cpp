// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// AVC above 1080p on the wide reservation (AVC-4K.md): admission (narrow and wide envelopes, the level/DPB rule), the sample
// path at 4K, the native layout and its 420v surfaces, and direct output against layouts CoreVideo printed on a Mac.
// c++ -std=c++20 -O1 -Wall -Wextra -Werror -I .. -I ../vt -I ../../include avc_4k_host.cpp -o /tmp/avc_4k_host && /tmp/avc_4k_host
#include "AvcFixture.h"
#include "PianoVideoVTSurface.h"
#include "VideoDirect.h"
#include "VideoMixedArena.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

using namespace pianovideo;
using namespace vtwire;
using avcfixture::Bytes;
using avcfixture::Stream;

namespace {
constexpr uint8_t Padding = 0xa5;
unsigned checks;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } ++checks; } while (0)

size_t appendAtom(Bytes &out, uint32_t type, uint32_t size) {
  const auto at = out.size();
  out.resize(at + 8 + size);
  put32(out.data() + at, 8 + size);
  put32(out.data() + at + 4, type);
  return at + 8;
}
// A dsta/dcan request carrying an ImageDescription with one avcC extension (the layout CoreMedia serializes).
Bytes formatMessage(const Stream &s, uint32_t selector, uint32_t width = 0, uint32_t height = 0) {
  uint8_t uuid[16]{};
  Bytes request(256);
  Writer w(request.data(), uint32_t(request.size()));
  w.header(selector, FlagRequest, uuid, 1);
  request.resize(w.size());
  const size_t param = appendAtom(request, cc("para"), uint32_t(8 + 86 + 8 + s.avcc.size()));
  put32(request.data() + param, cc(",fds"));
  put32(request.data() + param + 4, cc("=fds"));
  auto *fds = request.data() + param + 8;
  put32(fds, uint32_t(86 + 8 + s.avcc.size()));
  put32(fds + 4, cc("avc1"));
  put32(fds + 32, (width ? width : s.width) << 16 | (height ? height : s.height));
  put32(fds + 86, uint32_t(8 + s.avcc.size()));
  put32(fds + 90, cc("avcC"));
  memcpy(fds + 94, s.avcc.data(), s.avcc.size());
  return request;
}
Bytes frameMessage(const Bytes &sample) {
  uint8_t uuid[16]{};
  Bytes request(128);
  Writer w(request.data(), uint32_t(request.size()));
  w.header(cc("dfrm"), FlagRequest, uuid, 2);
  w.s64(cc(",frm"), 109);
  w.u32(cc(",dfl"), 1);
  request.resize(w.size());
  const auto param = appendAtom(request, cc("para"), 8);
  put32(request.data() + param, cc(",sbf"));
  put32(request.data() + param + 4, cc("=sbf"));
  const auto sbuf = appendAtom(request, cc("sbuf"), 0);
  const auto count = appendAtom(request, cc("nsmp"), 4);
  const auto size = appendAtom(request, cc("ssiz"), 4);
  const auto timing = appendAtom(request, cc("stia"), 72);
  const auto data = appendAtom(request, cc("sdat"), uint32_t(sample.size()));
  const uint32_t one = 1, sampleSize = uint32_t(sample.size()), scale = 90000;
  memcpy(request.data() + count, &one, 4);
  memcpy(request.data() + size, &sampleSize, 4);
  memcpy(request.data() + timing + 24 + 8, &scale, 4);
  memcpy(request.data() + timing + 24 + 12, &one, 4);
  memcpy(request.data() + data, sample.data(), sample.size());
  put32(request.data() + param - 8, uint32_t(request.size() - param + 8));
  put32(request.data() + sbuf - 8, uint32_t(request.size() - sbuf + 8));
  return request;
}

// What dsta answers with the reservation absent (narrow), with it (wide), and what dcan answers.
struct Verdict { bool narrow, wide; const char *narrowDecision, *wideDecision; };
Verdict verdict(const Stream &s, codec::Config &cfg) {
  vtcontract::FormatReport narrow, wide, can;
  Verdict v{};
  const auto start = formatMessage(s, cc("dsta"));
  v.narrow = vtcontract::formatRequest(start.data(), uint32_t(start.size()), narrow, &cfg, false, false);
  // The HEVC switch alone never widens AVC.
  codec::Config other;
  vtcontract::FormatReport hevcOnly;
  CHECK(vtcontract::formatRequest(start.data(), uint32_t(start.size()), hevcOnly, &other, true, false) == v.narrow);
  v.wide = vtcontract::formatRequest(start.data(), uint32_t(start.size()), wide, &cfg, true, true);
  const auto compatible = formatMessage(s, cc("dcan"));
  codec::Config candidate;
  CHECK(vtcontract::formatRequest(compatible.data(), uint32_t(compatible.size()), can, &candidate, true, true) == v.wide);
  CHECK(!strcmp(can.decision, wide.decision));
  if (v.wide) CHECK(cfg.same(candidate));
  v.narrowDecision = narrow.decision;
  v.wideDecision = wide.decision;
  return v;
}

void admission() {
  struct Case { Stream s; bool narrow, wide; const char *wideDecision; };
  const Case cases[] = {
    // 4K at the levels that hold it: MaxFS 36864, MaxDpbFrames 5 (5 + 2 <= 10).
    {Stream(3840, 2160, 51, 4, 4, 100, 0, 120, 1), false, true, "accept"}, // 60 fps, 1,944,000 MB/s
    {Stream(3840, 2160, 51, 4, 4), false, true, "accept"},
    {Stream(3840, 2160, 52, 3), false, true, "accept"},
    {Stream(4096, 2160, 52, 5, 5), false, true, "accept"},
    {Stream(4096, 2160, 52, 4, -1, 100, 2176, 120, 1), false, true, "accept"}, // 60 fps, bottom crop 16
    {Stream(3840, 2160, 51, 2, 2, 77), false, true, "accept"},           // Main
    {Stream(3840, 2160, 51, 1, 1, 66), false, true, "accept"},           // Baseline
    // Level 5.0's MaxFS (22080) is below a 4K frame (32400): not a conforming stream.
    {Stream(3840, 2160, 50, 4), false, false, "avc-native-envelope"},
    // 1440p: 5.1 allows a DPB of 12 (+2 > 10), 5.0 one of 7.
    {Stream(2560, 1440, 51, 4, 4), false, false, "avc-native-envelope"},
    {Stream(2560, 1440, 50, 4, 4), false, true, "accept"},
    // The stream's own DPB above the level's.
    {Stream(3840, 2160, 51, 4, 6, 100, 0, 120, 1), false, false, "avc-native-envelope"},
    // The rate ceiling still refuses both 61 fps and a workload above twice 4K60.
    {Stream(3840, 2160, 51, 4, 4, 100, 0, 122, 1), false, false, "coded-rate-high"},
    {Stream(3840, 2160, 51, 4, 4, 100, 0, 242, 1), false, false, "coded-rate-high"},
    // 1080p keeps V8's envelope exactly: 4.2 accepted in both, 5.x declined in both (a DPB of 16 at 1080p).
    {Stream(1920, 1080, 41, 4, 4), true, true, "accept"},
    {Stream(1920, 1080, 42, 4), true, true, "accept"},
    {Stream(1920, 1080, 51, 4, 4), false, false, "avc-native-envelope"},
    {Stream(1920, 1080, 41, 5, 5), false, false, "avc-native-envelope"},
    // 4K labelled with a 1080p level.
    {Stream(3840, 2160, 42, 4, 4), false, false, "avc-native-envelope"},
    // Beyond the syntax: six references, 8K, 4112 wide, 2192 high.
    {Stream(3840, 2160, 51, 6, 6), false, false, "avcC-configuration"},
    {Stream(7680, 4320, 52, 4, 4, 100, 0, 120, 1), false, false, "dimensions"},
    {Stream(4112, 2160, 52, 4, 4), false, false, "dimensions"},
    {Stream(4096, 2176, 52, 4, 4, 100, 2192), false, false, "dimensions"},
  };
  for (const auto &c : cases) {
    codec::Config cfg;
    const Verdict v = verdict(c.s, cfg);
    std::printf("AVC4K_ADMISSION %ux%u coded %ux%u level %u refs %u dpb %d narrow %u (%s) wide %u (%s)\n", c.s.width, c.s.height,
                c.s.codedWidth, c.s.codedHeight, c.s.level, c.s.refs, c.s.dpb, unsigned(v.narrow), v.narrowDecision,
                unsigned(v.wide), v.wideDecision);
    CHECK(v.narrow == c.narrow && v.wide == c.wide && !strcmp(v.wideDecision, c.wideDecision));
    if (!c.narrow && c.wide) CHECK(!strcmp(v.narrowDecision, "avc-native-envelope"));
    if (v.wide) {
      CHECK(!cfg.isHevc() && cfg.depth == 8 && cfg.pixelFormat() == cc("420v") && cfg.format() == cc("avc1"));
      CHECK(cfg.s.width == c.s.width && cfg.s.height == c.s.height && cfg.s.codedWidth == c.s.codedWidth &&
            cfg.s.codedHeight == c.s.codedHeight && cfg.s.level == c.s.level && cfg.s.refs == c.s.refs);
      CHECK(codec::nativeAdmitted(cfg, true) && codec::nativeAdmitted(cfg) == c.narrow);
      CHECK(cfg.hfiLevel() == (c.s.level == 50 ? 14u : c.s.level == 51 ? 15u : c.s.level == 52 ? 16u : cfg.hfiLevel()));
      CHECK(cfg.hfiProfile() == (c.s.profile == 100 ? 4u : c.s.profile == 77 ? 2u : 0u));
    }
  }
  // The level mapping (V4L2 order, HFI_PROP_LEVEL) through 5.2 and nothing above it.
  for (uint32_t level : {50u, 51u, 52u, 60u}) {
    Stream s(3840, 2160, level, 4, 4);
    avc::Config c;
    CHECK(avc::config(s.avcc.data(), uint32_t(s.avcc.size()), c, avc::kWide) == (level <= 52));
    CHECK(!avc::config(s.avcc.data(), uint32_t(s.avcc.size()), c));   // the narrow syntax stays V8's
  }
  // The level rule itself.
  avc::Sps sps;
  sps.codedWidth = 3840; sps.codedHeight = 2160; sps.width = 3840; sps.height = 2160; sps.level = 51; sps.refs = 4; sps.maxDpb = 4;
  CHECK(codec::avcLevelDpb(sps) == 5 && codec::avcWide(sps));
  sps.level = 52; sps.codedWidth = sps.width = 4096; sps.codedHeight = 2176; CHECK(codec::avcLevelDpb(sps) == 5 && codec::avcWide(sps));
  sps.level = 50; CHECK(!codec::avcLevelDpb(sps) && !codec::avcWide(sps));
  sps.level = 53; CHECK(!codec::avcLevelDpb(sps) && !codec::avcWide(sps));
}

void samples() {
  const Stream s(3840, 2160, 51, 4, 4);
  codec::Config cfg;
  CHECK(verdict(s, cfg).wide);
  const uint32_t mbs = s.macroblocks();
  CHECK(mbs == 32400);
  // A four-slice IDR covering the whole frame, the last slice starting at the last macroblock.
  for (const auto &slices : {std::vector<uint32_t>{0}, std::vector<uint32_t>{0, 8100, 16200, mbs - 1}}) {
    std::vector<Bytes> nals;
    for (uint32_t first : slices) nals.push_back(s.idr(first, 64));
    const Bytes sample = avcfixture::lengthPrefixed(nals);
    const auto request = frameMessage(sample);
    vtcontract::InputReport report;
    CHECK(vtcontract::inputRequest(request.data(), uint32_t(request.size()), report, &cfg) && report.picture.idr);
    Bytes normalized(vtcontract::kMaxAuBytes, Padding);
    const uint32_t n = vtcontract::normalize(report.data, report.bytes, normalized.data(), uint32_t(normalized.size()), cfg, true);
    CHECK(n == sample.size() + cfg.parameterBytes() && codec::normalized(normalized.data(), n, cfg));
  }
  // A slice outside the 4K frame and a picture that does not start at macroblock 0.
  for (const auto &slices : {std::vector<uint32_t>{0, mbs}, std::vector<uint32_t>{1}}) {
    std::vector<Bytes> nals;
    for (uint32_t first : slices) nals.push_back(s.idr(first, 64));
    const auto request = frameMessage(avcfixture::lengthPrefixed(nals));
    vtcontract::InputReport report;
    CHECK(!vtcontract::inputRequest(request.data(), uint32_t(request.size()), report, &cfg));
  }
  // The 1 MiB access-unit bound is unchanged at 4K (AVC-4K.md: the open gap for high-rate 4K IDR pictures).
  const uint32_t bound = vtcontract::kMaxAuBytes - cfg.parameterBytes();
  for (uint32_t size : {bound, bound + 1}) {
    Bytes sample = avcfixture::lengthPrefixed({s.idr(0, 64)});
    sample.resize(size, 0x80);
    put32(sample.data(), size - 4);
    const auto request = frameMessage(sample);
    vtcontract::InputReport report;
    CHECK(vtcontract::inputRequest(request.data(), uint32_t(request.size()), report, &cfg) == (size <= bound));
  }
}

// The native layout of an admitted 4K stream, the copy path's contract and an exact copy into a padded 420v surface.
void layoutAndCopy(uint32_t width, uint32_t codedHeight) {
  const Stream s(width, 2160, 52, 4, 4, 100, codedHeight);
  codec::Config cfg;
  CHECK(verdict(s, cfg).wide);
  session::Layout arena;
  CHECK(arena.init(cfg.s.codedWidth, cfg.s.codedHeight) && arena.avcWide && arena.maxN() == session::kWideAvcMaxN);
  session::Layout reservation;
  CHECK(arena.arenaBytes() <= session::mixedArenaLayout(reservation));
  const auto &g = arena.geometry;
  CHECK(g.stride == width && g.scanlines == 2176 && g.uvOffset == width * 2176 && g.raw == width * 2176 * 3 / 2);
  native::Layout l;
  l.width = cfg.s.width; l.height = cfg.s.height; l.codedWidth = g.width; l.codedHeight = g.height;
  l.stride = g.stride; l.scanlines = g.scanlines; l.yOffset = 0; l.uvOffset = g.uvOffset; l.bytes = g.raw;
  l.codec = cfg.format(); l.format = cfg.pixelFormat(); l.bitdepth = 8;
  CHECK(vtcontract::layout(l, l.bytes) && !vtcontract::layout(l, l.bytes - 1));
  auto bad = l; --bad.stride; CHECK(!vtcontract::layout(bad, l.bytes));
  bad = l; bad.scanlines -= 32; CHECK(!vtcontract::layout(bad, l.bytes));
  bad = l; bad.codedWidth = 4112; bad.stride = 4224; CHECK(!vtcontract::layout(bad, 1u << 26));

  // Today's copy-path surface (CoreVideo, 64 / 256 / no extension): plane 0 at 512, UV at stride x 2160.
  vtcontract::Surface surface;
  surface.base = 0x1000; surface.id = 9; surface.format = cc("420v"); surface.planes = 2;
  surface.plane[0] = {width, 2160, 512, width, 0};
  surface.plane[1] = {width / 2, 1080, 512 + uint64_t(width) * 2160, width, 0};
  surface.size = width == 4096 ? 13279744 : 12450304;
  CHECK(vtcontract::surface(surface, width, 2160, cc("420v")));
  CHECK(!vtcontract::surface(surface, width, 2160, cc("x420")));
  Bytes src(l.bytes, 0xcd), expected(surface.size, Padding), dst(surface.size, Padding);
  for (unsigned p = 0; p < 2; ++p)
    for (unsigned y = 0; y < surface.plane[p].height; ++y)
      for (unsigned x = 0; x < width; ++x) {
        const uint8_t value = uint8_t(x + 3 * y + 211 * p);
        src[(p ? l.uvOffset : 0) + uint64_t(y) * l.stride + x] = value;
        expected[surface.plane[p].offset + uint64_t(y) * surface.plane[p].stride + x] = value;
      }
  for (bool deviceMemory : {false, true}) {
    std::fill(dst.begin(), dst.end(), Padding);
    CHECK(vtsurface::copy(l, src.size(), src.data(), surface, dst.data(), deviceMemory));
    CHECK(dst == expected);
  }

  // Direct output: CoreVideo's layout for the attributes the session sends (row alignment 128, plane alignment 4096,
  // 16 extended rows) is the VPU's (measured on a Mac: 3840 alloc 12545408 UV at 8359936; 4096 alloc 13374848 UV at 8916992).
  const auto a = session::directAttributes(cfg.s.height, cfg.depth);
  CHECK(a.bytesPerRowAlignment == 128 && a.planeAlignment == 4096 && a.extendedPixelsBottom == 16);
  session::DirectSurface d;
  d.size = width == 4096 ? 13374848 : 12545408;
  d.offset[0] = 4096; d.offset[1] = width == 4096 ? 8916992 : 8359936; d.stride[0] = d.stride[1] = width;
  auto plan = session::directPlan(d, g.stride, g.scanlines, g.raw);
  CHECK(!plan.refused && plan.offset == 4096 && plan.pages == g.raw / 4096);
  // The copy path's surface is refused (plane 0 at 512) and copied as before.
  d.size = surface.size; d.offset[0] = 512; d.offset[1] = surface.plane[1].offset;
  plan = session::directPlan(d, g.stride, g.scanlines, g.raw);
  CHECK(plan.refused && !strcmp(plan.refused, "plane-0-not-on-4KiB"));
  std::printf("AVC4K_LAYOUT %ux2160 coded %ux%u stride %u scanlines %u RAW %u DPB %u layout %u aperture %u Ncap %u direct-plan pages %u\n",
              width, g.width, g.height, g.stride, g.scanlines, g.raw, g.dpb, arena.bytes, arena.arenaBytes(), arena.maxN(),
              g.raw / 4096);
}
// The AVC envelope follows the 684 MiB reservation from any source (VideoMixedArena.h wideReservationHeld): piano-video-4k=1 (XNU
// only), the RAM16G mixed arena (combined12/13: region0 274 MiB + XNU 410 MiB), or region0 alone; never the 256 MiB arena, also not
// a mixed request that fell back to it. The widest AVC layout maps across the mixed arena's region0/XNU seam.
void reservationSources() {
  constexpr uint32_t MiB = 1024 * 1024, region0 = uint32_t(kExtraArenaEnd - kExtraArenaBase);
  session::Layout probe;
  const uint32_t reserved = session::mixedArenaLayout(probe);
  CHECK(reserved == session::kWideReservationBytes && reserved == 684 * MiB && region0 == 274 * MiB);
  struct Source { const char *name; uint32_t arena, extra; bool wide; };
  const Source sources[] = {
    {"piano-video-4k (XNU 684)", reserved, 0, true},
    {"mixed arena (region0 274 + XNU 410)", reserved, region0, true},
    {"region0 only (S3)", reserved, reserved, true},
    {"legacy 256 MiB, XNU", session::kAvcArenaBytes, 0, false},
    {"legacy 256 MiB, region0 (piano-video-extra-ram=1 alone)", session::kAvcArenaBytes, session::kAvcArenaBytes, false},
    {"mixed request fell back to 256 MiB", session::kAvcArenaBytes, 0, false},
    {"one 2 MiB unit short", reserved - 2 * MiB, 0, false},
    {"inconsistent extra > whole", reserved, reserved + 4096, false},
  };
  for (const auto &src : sources) {
    CHECK(session::wideReservationHeld(src.arena, src.extra) == src.wide);
    std::printf("AVC4K_RESERVATION %s backing %u extra %u wide %u\n", src.name, src.arena, src.extra, unsigned(src.wide));
  }
  // The widest AVC layout on the mixed arena's pages: region0 first, XNU after the seam (the order PianoVideo.cpp allocates).
  session::Layout layout;
  CHECK(layout.init(4096, 2176) && layout.arenaBytes() <= reserved);
  const unsigned count = reserved / 4096, tables = vsmmu::sessionTablePages(reserved);
  std::vector<uint64_t> words(uint64_t(tables) * 512), pages(count), uc(vsmmu::kUcPages);
  for (unsigned i = 0; i < count; ++i) {
    const uint64_t offset = uint64_t(i) * 4096;
    pages[i] = offset < region0 ? kExtraArenaBase + offset : kXnuDramBase + 0x10000000 + 8192ull * (i - region0 / 4096);
  }
  for (unsigned i = 0; i < uc.size(); ++i) uc[i] = kXnuDramBase + i * 4096ull;
  vsmmu::Tables t{words.data(), kXnuDramBase + 0x2000000, tables};
  CHECK(vsmmu::build(t, uc.data(), uc.size(), kXnuDramBase + 0x3000000));
  CHECK(session::buildArena(t, layout, pages.data(), reserved));
  unsigned crossings = 0;
  for (unsigned i = 0; i < layout.used; ++i) {
    const auto &b = layout.buf[i];
    CHECK(vsmmu::walk(t, b.iova()) == pages[b.off / 4096]);
    CHECK(vsmmu::walk(t, b.iova() + b.size - 1) == pages[(b.off + b.size - 1) / 4096] + (b.size - 1) % 4096);
    if (!session::crossesArenaBoundary(b, region0)) continue;
    ++crossings;
    CHECK(vsmmu::walk(t, b.iova() + (region0 - b.off) - 1) == kExtraArenaEnd - 1);
    CHECK(vsmmu::walk(t, b.iova() + (region0 - b.off)) == kXnuDramBase + 0x10000000);
  }
  CHECK(crossings <= 1);
  std::printf("AVC4K_MIXED_MAP 4096x2176 layout %u on region0 %u + XNU: buffers across the seam %u\n", layout.bytes, region0, crossings);
  CHECK(!vsmmu::walk(t, session::kArenaBase + layout.arenaBytes()));
  // Mapping the same layout on XNU pages only (piano-video-4k=1).
  for (unsigned i = 0; i < count; ++i) pages[i] = kXnuDramBase + 0x10000000 + 4096ull * i;
  CHECK(session::buildArena(t, layout, pages.data(), reserved));
  // A page outside both runs is refused.
  pages[0] = kExtraArenaEnd;
  CHECK(!session::buildArena(t, layout, pages.data(), reserved));
}
} // namespace

int main() {
  reservationSources();
  admission();
  samples();
  layoutAndCopy(3840, 0);
  layoutAndCopy(4096, 0);
  layoutAndCopy(4096, 2176);
  std::printf("AVC 4K host PASS: admission matrix, 4K samples and AU bound, wide layouts, 420v copy, direct plan, reservation from XNU / mixed / region0 (%u checks)\n", checks);
}
