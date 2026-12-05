// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#include "HEVCFixture.h"
#include "PianoVideoVTSurface.h"
#include "VideoBuffers.h"
#include <algorithm>
#include <cassert>
#include <cstdio>

using namespace pianovideo;
using namespace vtwire;
using hevcfixture::Bytes;

namespace {
constexpr uint32_t Width = 3840, Height = 2160, CodedHeight = 2176, BottomCrop = 16;
constexpr uint8_t Padding = 0xa5;
static_assert(session::kInputBytes == 7077888);
static_assert(vtcontract::kMaxAuBytes == 1048576 && hevc::MaxAu == vtcontract::kMaxAuBytes);
static_assert(vtcontract::kMaxAuBytesWide == 4194304);   // G16: piano-video-au-4m; the narrow default stays
static_assert(vtcontract::kMaxSurfaceBytes == 67108864);

size_t appendAtom(Bytes &out, uint32_t type, uint32_t size) {
  const auto at = out.size();
  out.resize(at + 8 + size);
  put32(out.data() + at, 8 + size);
  put32(out.data() + at + 4, type);
  return at + 8;
}

Bytes formatMessage(const Bytes &hvcc, uint32_t selector) {
  uint8_t uuid[16]{};
  Bytes request(256);
  Writer w(request.data(), uint32_t(request.size()));
  w.header(selector, FlagRequest, uuid, 1);
  request.resize(w.size());
  const size_t param = appendAtom(request, cc("para"), uint32_t(8 + 86 + 8 + hvcc.size()));
  put32(request.data() + param, cc(",fds"));
  put32(request.data() + param + 4, cc("=fds"));
  auto *fds = request.data() + param + 8;
  put32(fds, uint32_t(86 + 8 + hvcc.size()));
  put32(fds + 4, cc("hvc1"));
  put32(fds + 32, Width << 16 | Height);
  put32(fds + 86, uint32_t(8 + hvcc.size()));
  put32(fds + 90, cc("hvcC"));
  memcpy(fds + 94, hvcc.data(), hvcc.size());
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

void admission(const hevcfixture::Fixture &fixture, codec::Config &cfg) {
  vtcontract::FormatReport report;
  const auto start = formatMessage(fixture.hvcc, cc("dsta"));
  assert(!vtcontract::formatRequest(start.data(), uint32_t(start.size()), report, &cfg));
  assert(!strcmp(report.decision, "hevc-native-envelope"));
  assert(!codec::nativeAdmitted(cfg) && codec::nativeAdmitted(cfg, true, true));
  assert(vtcontract::formatRequest(start.data(), uint32_t(start.size()), report, &cfg, true, false, true));
  assert(report.width == Width && report.height == Height && report.codec == cc("hvc1"));
  assert(cfg.isHevc() && cfg.depth == fixture.depth && cfg.s.profile == (fixture.depth == 8 ? 1u : 2u));
  assert(cfg.s.level == 150 && cfg.pixelFormat() == (fixture.depth == 8 ? cc("420v") : cc("x420")));
  assert(cfg.s.codedWidth == Width && cfg.s.codedHeight == CodedHeight);
  assert(cfg.s.bottom == BottomCrop && !cfg.s.left && !cfg.s.top && !cfg.s.right);

  const auto compatible = formatMessage(fixture.hvcc, cc("dcan"));
  codec::Config candidate;
  assert(vtcontract::formatRequest(compatible.data(), uint32_t(compatible.size()), report, &candidate, true, false, true));
  assert(cfg.same(candidate));
  const hevcfixture::Vui rate{.ticks=1};
  hevcfixture::Fixture different(fixture.depth, true, Width, Height, 150, 0, 2, &rate);
  const auto changed = formatMessage(different.hvcc, cc("dcan"));
  assert(vtcontract::formatRequest(changed.data(), uint32_t(changed.size()), report, &candidate, true, false, true));
  assert(!cfg.same(candidate));
}

void auBoundaries(const hevcfixture::Fixture &fixture, const codec::Config &cfg) {
  const uint32_t cap = vtcontract::kMaxAuBytes;
  const uint32_t prefix = cfg.parameterBytes();
  const uint32_t bound = cap - prefix;
  const auto idr = fixture.slice(20);
  Bytes sample;
  hevcfixture::append(sample, idr);
  Bytes normalized(cap + 1, Padding);
  for (uint32_t size : {bound - 1, bound, bound + 1, cap, cap + 1}) {
    // Keep an intact header, with opaque slice data free of start codes.
    sample.resize(size, 0x80);
    put32(sample.data(), size - 4);
    const auto request = frameMessage(sample);
    vtcontract::InputReport report;
    assert(vtcontract::inputRequest(request.data(), uint32_t(request.size()), report, &cfg) == (size <= bound));
    assert(report.hasToken && report.token == 109);
    if (size <= bound) {
      assert(report.picture.idr && report.picture.nalType == 20 && report.bytes == size);
      const uint32_t total = size + prefix;
      assert(vtcontract::normalize(report.data, size, normalized.data(), total - 1, cfg, true) == 0);
      assert(vtcontract::normalize(report.data, size, normalized.data(), cap, cfg, true) == total);
      assert(hevc::normalized(normalized.data(), total, cfg.hevc));
      assert(be32(normalized.data() + prefix) == 1);
      assert(!memcmp(normalized.data() + prefix + 4, sample.data() + 4, size - 4));
      assert(normalized[total] == Padding);
    } else {
      assert(!strcmp(report.decision, "sample-not-qualified") && !report.transportReject);
      std::fill(normalized.begin(), normalized.end(), Padding);
      for (bool prepend : {false, true})
        assert(vtcontract::normalize(sample.data(), size, normalized.data(), cap, cfg, prepend) == 0);
      assert(std::all_of(normalized.begin(), normalized.end(), [](auto value) { return value == Padding; }));
    }
  }
}

native::Layout nativeLayout(const codec::Config &cfg) {
  session::Layout arena;
  assert(arena.initHevc(cfg.s.codedWidth, cfg.s.codedHeight, cfg.depth));
  const auto &geometry = arena.hevcGeometry;
  const uint32_t bytesPerSample = cfg.depth == 10 ? 2 : 1;
  assert(geometry.stride == 3840 * bytesPerSample && geometry.scanlines == 2176);
  assert(geometry.uvOffset == 8355840 * bytesPerSample && geometry.raw == 12533760 * bytesPerSample);
  const auto *slot0 = arena.find(session::Bitstream, 0);
  const auto *slot1 = arena.find(session::Bitstream, 1);
  assert(slot0 && slot1 && slot0->capacity == 7077888 && slot1->capacity == 7077888);
  assert(slot0->off + slot0->capacity < slot1->off && !arena.find(session::Bitstream, 2));
  assert(arena.find(session::Raw, 0)->capacity == geometry.raw);

  native::Layout l;
  l.width = cfg.s.width;
  l.height = cfg.s.height;
  l.codedWidth = geometry.width;
  l.codedHeight = geometry.height;
  l.stride = geometry.stride;
  l.scanlines = geometry.scanlines;
  l.yOffset = 0;
  l.uvOffset = geometry.uvOffset;
  l.bytes = geometry.raw;
  l.codec = cfg.format();
  l.format = cfg.pixelFormat();
  l.bitdepth = cfg.depth;
  return l;
}

void copyPlanes(const native::Layout &l) {
  const bool ten = l.bitdepth == 10;
  const uint32_t rowBytes = l.stride;
  assert(vtcontract::layout(l, l.bytes));
  assert(!vtcontract::layout(l, l.bytes - 1));
  auto badLayout = l;
  --badLayout.stride;
  assert(!vtcontract::layout(badLayout, l.bytes));
  badLayout = l;
  badLayout.scanlines -= 32;
  assert(!vtcontract::layout(badLayout, l.bytes));
  badLayout = l;
  badLayout.uvOffset -= rowBytes * BottomCrop + 1;
  assert(!vtcontract::layout(badLayout, l.bytes));
  badLayout = l;
  badLayout.bytes = vtcontract::kMaxSurfaceBytes;
  assert(vtcontract::layout(badLayout, badLayout.bytes));
  ++badLayout.bytes;
  assert(!vtcontract::layout(badLayout, badLayout.bytes));

  vtcontract::Surface s;
  s.base = 0x1000;
  s.id = 7;
  s.format = l.format;
  s.planes = 2;
  // NV12 allows odd byte spacing. P010 requires word-aligned offsets and
  // strides. Give Y and UV distinct pitches and leave a gap between them.
  s.plane[0] = {Width, Height, ten ? 258u : 257u, rowBytes + (ten ? 66u : 65u), 0};
  s.plane[1] = {Width / 2, Height / 2, s.plane[0].offset + Height * s.plane[0].stride + (ten ? 522u : 521u),
                rowBytes + (ten ? 98u : 97u), 0};
  const auto uvEnd = s.plane[1].offset + (Height / 2 - 1) * s.plane[1].stride + rowBytes;
  s.size = uvEnd + 513;
  const auto surfaceOK = [&](const vtcontract::Surface &candidate) {
    return vtcontract::surface(candidate, Width, Height, l.format);
  };
  assert(surfaceOK(s));
  auto bad = s;
  bad.size = uvEnd;
  assert(surfaceOK(bad));
  --bad.size;
  assert(!surfaceOK(bad));
  bad = s;
  bad.size = vtcontract::kMaxSurfaceBytes;
  assert(surfaceOK(bad));
  ++bad.size;
  assert(!surfaceOK(bad));
  bad = s;
  bad.plane[0].stride = rowBytes - 1;
  assert(!surfaceOK(bad));
  bad = s;
  bad.plane[1].stride = rowBytes - 1;
  assert(!surfaceOK(bad));
  bad = s;
  bad.plane[1].offset = s.plane[0].offset + (Height - 1) * s.plane[0].stride + rowBytes;
  assert(surfaceOK(bad));
  bad.plane[1].offset -= ten ? 2 : 1;
  assert(!surfaceOK(bad));
  bad = s;
  bad.base = UINT64_MAX - s.size + 1;
  assert(!surfaceOK(bad));
  if (ten) {
    for (unsigned p = 0; p < 2; ++p) {
      bad = s;
      ++bad.plane[p].offset;
      assert(!surfaceOK(bad));
      bad = s;
      ++bad.plane[p].stride;
      assert(!surfaceOK(bad));
    }
  }

  Bytes src(l.bytes, 0xcd), expected(s.size, Padding), dst(s.size, Padding);
  for (unsigned p = 0; p < 2; ++p) {
    for (unsigned y = 0; y < s.plane[p].height; ++y) {
      auto *in = src.data() + (p ? l.uvOffset : l.yOffset) + y * l.stride;
      auto *out = expected.data() + s.plane[p].offset + y * s.plane[p].stride;
      for (unsigned x = 0; x < Width; ++x) {
        const unsigned value = x + 3 * y + 211 * p;
        if (ten) {
          const uint16_t sample = uint16_t((value & 1023) << 6);
          memcpy(in + 2 * x, &sample, 2);
          out[2 * x] = uint8_t(sample);
          out[2 * x + 1] = uint8_t(sample >> 8);
        } else {
          in[x] = out[x] = uint8_t(value);
        }
      }
    }
  }
  bad = s;
  bad.plane[1].nonlinear = 1;
  assert(!vtsurface::copy(l, src.size(), src.data(), bad, dst.data()));
  assert(std::all_of(dst.begin(), dst.end(), [](auto value) { return value == Padding; }));
  for (bool deviceMemory : {false, true}) {
    std::fill(dst.begin(), dst.end(), Padding);
    assert(vtsurface::copy(l, src.size(), src.data(), s, dst.data(), deviceMemory));
    assert(dst == expected); // Includes per-row padding, plane gap and both ends.
  }
}
}

int main() {
  for (unsigned depth : {8u, 10u}) {
    const hevcfixture::Vui rate{.ticks = 1};
    const hevcfixture::Fixture fixture(depth, true, Width, CodedHeight, 150, BottomCrop, 2, &rate);
    codec::Config cfg;
    admission(fixture, cfg);
    auBoundaries(fixture, cfg);
    copyPlanes(nativeLayout(cfg));
  }
  std::puts("PianoVideo 4K Main8/Main10 contract: cropped NV12/P010, exact plane copies and AU bounds pass");
}
