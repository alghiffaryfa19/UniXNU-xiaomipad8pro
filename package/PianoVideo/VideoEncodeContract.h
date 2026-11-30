// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Shared copy and AVC framing for the bounded VT encoder. Callers supply stable,
// CPU-readable source mappings and perform authorization and cache handoff.
#pragma once
#include <stddef.h>
#include "VideoEncode.h"
#include "vt/PianoVideoAVC.h"

namespace pianovideo::enc {

constexpr uint32_t k420v = 0x34323076;
constexpr uint32_t kX420 = 0x78343230;   // kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange (the 10-bit lane)

struct Nv12Plane {
  size_t offset, stride;
};

struct Nv12View {
  const uint8_t *data;
  size_t bytes;
  uint32_t format, width, height;
  const Nv12Plane *planes;
  size_t planeCount;
};

inline bool overlaps(uintptr_t a, size_t aBytes, uintptr_t b, size_t bBytes)
{
  return a <= b ? b - a < aBytes : a - b < bBytes;
}

inline bool valid420v(const Nv12View &src)
{
  const unsigned sample = src.format == kX420 ? 2u : 1u;
  if (!src.data || src.bytes > UINTPTR_MAX - uintptr_t(src.data) || (src.format != k420v && src.format != kX420) ||
      !src.width || !src.height || (src.width & 1) || (src.height & 1) || !src.planes || src.planeCount != 2) return false;
  size_t extent[2];
  for (unsigned i = 0; i < 2; ++i) {
    const auto [offset, stride] = src.planes[i];
    const size_t rows = i ? src.height / 2 : src.height;
    if (offset > src.bytes || stride < size_t(src.width) * sample || stride > (src.bytes - offset) / rows) return false;
    extent[i] = stride * rows;
  }
  return !overlaps(src.planes[0].offset, extent[0], src.planes[1].offset, extent[1]);
}

// Validate the complete mapped plane extents before touching RAW, and initialize all Iris padding.
inline bool copy420v(Nv12View src, uint8_t *raw, size_t rawCapacity, const Geometry &g)
{
  const unsigned sample = src.format == kX420 ? 2u : 1u;
  if (!raw || src.width != g.width || src.height != g.height || bool(sample == 2) != g.tenBit ||
      rawCapacity < g.rawBytes || !valid420v(src) ||
      overlaps(uintptr_t(src.data), src.bytes, uintptr_t(raw), g.rawBytes)) return false;
  // Snapshot the descriptors before writing the destination.
  const Nv12Plane planes[2] = {src.planes[0], src.planes[1]};
  memset(raw, 0, g.rawBytes);
  for (unsigned i = 0; i < 2; ++i) {
    const auto [offset, stride] = planes[i];
    const size_t rows = i ? g.height / 2 : g.height;
    uint8_t *out = raw + (i ? g.uvOffset : 0);
    for (size_t row = 0; row < rows; ++row)
      memcpy(out + row * g.stride, src.data + offset + row * stride, size_t(g.width) * sample);
  }
  return true;
}

inline bool copy420v(Nv12View src, uint8_t *raw, size_t rawCapacity)
{
  Geometry g;
  return g.configure(src.width, src.height, CodecEncodeAvc, RcVbrCfr, src.format == kX420) &&
         copy420v(src, raw, rawCapacity, g);
}

struct FramedSample {
  uint32_t bytes = 0;
  bool sync = false;
};

// One Iris FBD per access unit, with the session's profile/level, its crop and no B slices.
// Validate framing, parameter sets and picture identity. Slice entropy remains opaque.
// The first IDR carries both parameter sets, and subsequent joined headers must match.
// SPS/PPS move into avcC, AUD/filler are omitted and prefix SEI and slices retain their EBSP bytes.
class AvcFraming {
  avc::Config format;
  uint32_t profileIdc = 100, levelIdc = 50, sessionMaxAnnexB = kAvc1080p.bitstreamBytes;
  Geometry expected;

public:
  AvcFraming() { expect(AvcHigh, Level50, kAvc1080p); }
  // The HFI level enum is V4L2's menu order; the SPS carries level_idc (H.264 Table A-1).
  static uint32_t levelIdcFor(uint32_t hfiLevel)
  {
    static constexpr uint32_t kLevels[] = {10, 9, 11, 12, 13, 20, 21, 22, 30, 31, 32, 40, 41, 42, 50, 51, 52, 60};
    return hfiLevel < sizeof kLevels / sizeof *kLevels ? kLevels[hfiLevel] : 0;
  }
  void expect(uint32_t hfiProfile, uint32_t hfiLevel, const Geometry &g)
  {
    profileIdc = hfiProfile == AvcMain ? 77u : hfiProfile == AvcHigh || hfiProfile == AvcConstrainedHigh ? 100u : 66u;
    levelIdc = levelIdcFor(hfiLevel);
    expected = g;
    sessionMaxAnnexB = g.bitstreamBytes ? g.bitstreamBytes : kAvc1080p.bitstreamBytes;
  }
  static constexpr uint32_t MaxAnnexB = kWorst.bitstreamBytes;
  static constexpr uint32_t MaxNals = 64;
  static constexpr uint32_t MaxAvcc = MaxAnnexB + MaxNals;
  static constexpr uint32_t MaxAvcC = 15 + 2 * avc::MaxParameter;

  FramedSample convert(const uint8_t *annexB, size_t bytes, uint8_t *out, size_t capacity)
  {
    if (!annexB || !out || bytes < 5 || bytes > sessionMaxAnnexB) return {};
    uint32_t at = 0;
    while (at < bytes && !annexB[at]) ++at;
    if (at < 2 || at == bytes || annexB[at++] != 1) return {};

    Nal kept[MaxNals];
    unsigned count = 0, keptCount = 0;
    uint32_t total = 0, previousMb = 0;
    bool havePicture = false;
    avc::Picture first;
    avc::Config incoming;

    for (;;) {
      const uint32_t start = at;
      // A run of at least two zeros followed by 1 starts the next NAL. Zeros
      // before that delimiter or at the end of the access unit are Annex-B padding.
      uint32_t end = start;
      for (; at < bytes; ++at) {
        if (!annexB[at]) continue;
        if (annexB[at] == 1 && at - end >= 2) break;
        end = at + 1;
      }
      const uint8_t *p = annexB + start;
      const uint32_t n = end - start;
      if (++count > MaxNals || n < 2 || (p[0] & 0x80)) return {};
      const uint8_t type = p[0] & 31;
      const bool reference = (p[0] & 0x60) != 0;
      if (type == 7) {
        if (havePicture || incoming.spsBytes || !reference || !avc::sps(p, n, incoming.s, avc::kWide, true)) return {};
        const auto &s = incoming.s;
        if (s.profile != profileIdc || s.level != levelIdc || s.codedWidth != expected.codedWidth ||
            s.codedHeight != expected.codedHeight || s.width != expected.width || s.height != expected.height ||
            s.left || s.top || s.right || s.bottom != expected.codedHeight - expected.height)
          return {};
        memcpy(incoming.sps, p, n);
        incoming.spsBytes = n;
      } else if (type == 8) {
        if (havePicture || !incoming.spsBytes || incoming.ppsBytes || !reference ||
            !avc::pps(p, n, incoming.s, incoming.p)) return {};
        memcpy(incoming.pps, p, n);
        incoming.ppsBytes = n;
      } else if (type == 9) {
        if (count != 1 || reference || n != 2 || (p[1] & 31) != 16) return {};
      } else if (type == 12) {
        if (reference || p[n - 1] != 0x80) return {};
        for (uint32_t i = 1; i < n - 1; ++i)
          if (p[i] != 0xff) return {};
      } else {
        if (type == 1 || type == 5) {
          const bool joined = incoming.spsBytes != 0;
          if (joined && (!incoming.valid() || type != 5 || (format.valid() && !format.same(incoming)))) return {};
          avc::Picture current;
          if (!avc::slice(p, n, joined ? incoming : format, current, true) || current.type == 1) return {};
          if (havePicture) {
            if (!first.same(current) || current.firstMb <= previousMb) return {};
          } else {
            if (current.firstMb || (!format.valid() && !current.idr)) return {};
            first = current;
            havePicture = true;
          }
          previousMb = current.firstMb;
        } else if (type != 6 || reference || havePicture || !avc::ebsp(p, n) || !validSei(p, n)) {
          return {};
        }
        kept[keptCount++] = {start, n, type};
        total += 4 + n;
      }
      if (at == bytes) break;
      ++at;
    }
    if (!havePicture || total > capacity || overlaps(uintptr_t(annexB), bytes, uintptr_t(out), total)) return {};
    for (unsigned i = 0; i < keptCount; ++i) {
      const auto &nal = kept[i];
      out[0] = uint8_t(nal.size >> 24);
      out[1] = uint8_t(nal.size >> 16);
      out[2] = uint8_t(nal.size >> 8);
      out[3] = uint8_t(nal.size);
      memcpy(out + 4, annexB + nal.offset, nal.size);
      out += 4 + nal.size;
    }
    if (incoming.valid()) format = incoming;
    return {total, first.idr};
  }

  // AVCDecoderConfigurationRecord for avc1 with 4-byte NAL lengths and one SPS/PPS pair.
  uint32_t writeAvcC(uint8_t *out, size_t capacity) const
  {
    if (!format.valid() || !out || capacity < 15 + format.spsBytes + format.ppsBytes) return 0;
    const uint8_t header[] = {1, format.sps[1], format.sps[2], format.sps[3], 0xff, 0xe1,
                              uint8_t(format.spsBytes >> 8), uint8_t(format.spsBytes)};
    memcpy(out, header, sizeof header);
    auto *pps = out + sizeof header + format.spsBytes;
    memcpy(out + sizeof header, format.sps, format.spsBytes);
    pps[0] = 1;
    pps[1] = uint8_t(format.ppsBytes >> 8);
    pps[2] = uint8_t(format.ppsBytes);
    memcpy(pps + 3, format.pps, format.ppsBytes);
    const uint8_t high[] = {0xfd, 0xf8, 0xf8, 0}; // 4:2:0, 8-bit luma/chroma, zero SPS extensions
    memcpy(pps + 3 + format.ppsBytes, high, sizeof high);
    return 15 + format.spsBytes + format.ppsBytes;
  }

private:
  static bool validSei(const uint8_t *p, uint32_t n)
  {
    avc::Bits bits{p + 1, n - 1};
    bool haveMessage = false;
    while (bits.good) {
      avc::Bits tail = bits;
      if (tail.end()) return haveMessage;
      while (bits.read(8) == 255 && bits.good) {}   // payload type
      uint32_t bytes = 0, octet;
      do {
        octet = bits.read(8);
        bytes += octet;
        if (bytes > n) return false;
      } while (octet == 255 && bits.good);
      for (uint32_t i = 0; i < bytes && bits.good; ++i) bits.read(8);
      haveMessage = true;
    }
    return false;
  }
};
} // namespace pianovideo::enc
