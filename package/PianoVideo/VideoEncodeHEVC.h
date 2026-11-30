// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include "VideoEncodeContract.h"
#include "vt/PianoVideoHEVC.h"

namespace pianovideo::enc {

// One progressive Main8/Main10/B0 picture per Iris FBD. Joined parameter sets
// bootstrap the first IDR and may be repeated unchanged on subsequent IDRs.
// hvc1 samples carry the parameter sets exclusively in the format description.
// The accepted geometry, profile, depth, level and frame rate are the session's
// (expect()); there are no fixed resolution or rate constants here.
class HevcFraming {
  hevc::Config format;
  uint32_t levelIdc = 150, fps = 30, hfiProfile = HevcMain, sessionMaxAnnexB = kHevc1080p.bitstreamBytes;
  bool tenBit = false;
  uint32_t expectedColor = 0;   // the session's packed SIGNAL_COLOR_INFO; 0 = the limited/unspecified set
  Geometry expected;

  static bool timingMatches(const hevc::Timing &timing, uint32_t fps)
  {
    const uint32_t ticks = timing.ticksPerPoc ? timing.ticksPerPoc : 1;
    return !timing.units || (fps && timing.scale % fps == 0 && uint64_t(timing.units) * ticks == timing.scale / fps);
  }

  bool parseSets(const uint8_t *data, const Nal (&sets)[3])
  {
    if (!sets[0].size || !sets[1].size || !sets[2].size) return false;
    const auto &v = format.v;
    const auto &s = format.s;
    if (!hevc::vps(data + sets[0].offset, sets[0].size, format.v) ||
        !hevc::sps(data + sets[1].offset, sets[1].size, v, format.s) ||
        !hevc::pps(data + sets[2].offset, sets[2].size, s, format.p)) return false;
    constexpr uint32_t limited = kColorInfoUnspecified | (1u << 29);
    constexpr uint32_t limitedWithDescription = (limited & ~0xffu) | (1u << 24) | 0x020202;
    // Main is 8-bit; the 10-bit lane is Main10 (profile_idc 2). MainStill is profile_idc 3.
    // The compatibility flags are not second-guessed: the hvcC carries the PTL bytes verbatim.
    const uint32_t profile = tenBit ? 2u : hfiProfile == HevcMainStill ? 3u : 1u;
    const uint32_t depth = tenBit ? 10u : 8u;
    if (s.pt.profile != profile || s.depth != depth ||
        s.pt.tier || s.pt.level != levelIdc ||
        s.subLayers != 1 || v.maxReorder || s.maxReorder || s.longTerm || format.p.tiles ||
        s.codedWidth != expected.codedWidth || s.codedHeight != expected.codedHeight ||
        s.left || s.top || s.right || s.width != expected.width || s.height != expected.height ||
        (s.color != kColorInfoUnspecified && s.color != limited && s.color != limitedWithDescription &&
         (!expectedColor || s.color != expectedColor)) ||
        !timingMatches(s.timing, fps) || !timingMatches(v.timing, fps)) return false;
    memcpy(format.vps, data + sets[0].offset, sets[0].size);
    memcpy(format.sps, data + sets[1].offset, sets[1].size);
    memcpy(format.pps, data + sets[2].offset, sets[2].size);
    format.vpsBytes = sets[0].size;
    format.spsBytes = sets[1].size;
    format.ppsBytes = sets[2].size;
    return true;
  }

public:
  HevcFraming() { expect(HevcMain, LevelHevc50, 30, kHevc1080p); }
  void expect(uint32_t profile, uint32_t hfiLevel, uint32_t sessionFps, const Geometry &g)
  {
    hfiProfile = profile;
    tenBit = profile == HevcMain10;
    levelIdc = levelIdcFor(hfiLevel);
    fps = sessionFps;
    expected = g;
    expectedColor = 0;
    sessionMaxAnnexB = g.bitstreamBytes ? g.bitstreamBytes : kHevc1080p.bitstreamBytes;
  }
  // The HDR lane: the session describes BT.2020 PQ/HLG in the VUI it accepts.
  void expectColor(uint32_t transfer, uint32_t primaries, uint32_t matrixCoeff) { expectedColor = colorInfo(transfer, primaries, matrixCoeff); }
  static uint32_t levelIdcFor(uint32_t hfiLevel)
  {
    // general_level_idc = 30 x level; the .1 and .2 steps add 3 and 6.
    static constexpr uint32_t kLevels[] = {30, 60, 63, 90, 93, 120, 123, 150, 153, 156, 180, 183, 186};
    return hfiLevel < sizeof kLevels / sizeof *kLevels ? kLevels[hfiLevel] : 0;
  }
  static constexpr uint32_t MaxAnnexB = kWorst.bitstreamBytes;
  static constexpr uint32_t MaxNals = 64;
  static constexpr uint32_t MaxHvcc = MaxAnnexB + MaxNals;
  static constexpr uint32_t MaxHvcC = 23 + 3 * (5 + hevc::MaxParameter);

  FramedSample convert(const uint8_t *annexB, size_t bytes, uint8_t *out, size_t capacity)
  {
    if (!annexB || !out || bytes < 6 || bytes > sessionMaxAnnexB ||
        overlaps(uintptr_t(annexB), bytes, uintptr_t(out), capacity)) return {};
    uint32_t at = 0;
    while (at < bytes && !annexB[at]) ++at;
    if (at < 2 || at == bytes || annexB[at++] != 1) return {};
    Nal kept[MaxNals], sets[3];
    unsigned count = 0, keptCount = 0, setCount = 0;
    uint32_t total = 0;
    bool picture = false, suffix = false;
    for (;;) {
      const uint32_t start = at;
      uint32_t end = start;
      for (; at < bytes; ++at) {
        if (!annexB[at]) continue;
        if (annexB[at] == 1 && at - end >= 2) break;
        end = at + 1;
      }
      const auto *p = annexB + start;
      const uint32_t n = end - start;
      hevc::Nal h;
      if (++count > MaxNals || !hevc::header(p, n, h) || h.temporalId || !hevc::ebsp(p, n)) return {};
      const Nal nal{start, n, uint8_t(h.type)};
      if (h.type >= 32 && h.type <= 34) {
        if (picture || h.type != 32 + setCount || n > hevc::MaxParameter) return {};
        sets[setCount++] = nal;
      } else if (h.type == 35) {
        hevc::Bits b{p + 2, n - 2};
        if (count != 1 || b.read(3) > 2 || !b.end()) return {};
      } else if (h.type == 38) {
        for (uint32_t i = 2; i + 1 < n; ++i) if (p[i] != 0xff) return {};
        if (p[n - 1] != 0x80) return {};
      } else {
        if (h.type == 39 || h.type == 40) {
          if ((h.type == 40) != picture || !hevc::sei(p, n)) return {};
          suffix |= h.type == 40;
        } else {
          if (suffix || (h.type > 1 && h.type != 19 && h.type != 20)) return {};
          picture = true;
        }
        kept[keptCount++] = nal;
        total += n + 4;
      }
      if (at == bytes) break;
      ++at;
    }
    if (!picture || total > capacity || (setCount && setCount != 3)) return {};

    const bool established = format.valid();
    if (!established) {
      if (!parseSets(annexB, sets)) return {};
    } else if (setCount) {
      if (sets[0].size != format.vpsBytes || memcmp(annexB + sets[0].offset, format.vps, format.vpsBytes) ||
          sets[1].size != format.spsBytes || memcmp(annexB + sets[1].offset, format.sps, format.spsBytes) ||
          sets[2].size != format.ppsBytes || memcmp(annexB + sets[2].offset, format.pps, format.ppsBytes)) return {};
    }

    hevc::Picture first;
    uint32_t previous = 0;
    bool seen = false;
    for (unsigned i = 0; i < keptCount; ++i) {
      const auto &nal = kept[i];
      if (nal.type >= 32) continue;
      hevc::Picture current;
      if (!hevc::slice(annexB + nal.offset, nal.size, format, current) || !current.output ||
          (!current.dependent && !current.type) ||
          (!seen && (!current.first || ((!established || setCount) && !current.idr))) ||
          (seen && (current.first || !first.same(current) || current.address <= previous))) {
        if (!established) format.vpsBytes = format.spsBytes = format.ppsBytes = 0;
        return {};
      }
      if (!seen) first = current;
      seen = true;
      previous = current.address;
    }
    for (unsigned i = 0; i < keptCount; ++i) {
      const auto &nal = kept[i];
      for (unsigned j = 0; j < 4; ++j) *out++ = uint8_t(nal.size >> (24 - 8 * j));
      memcpy(out, annexB + nal.offset, nal.size);
      out += nal.size;
    }
    return {total, first.idr};
  }

  uint32_t writeHvcC(uint8_t *out, size_t capacity) const
  {
    if (!format.valid() || !out) return 0;
    const uint32_t bytes = 38 + format.vpsBytes + format.spsBytes + format.ppsBytes;
    if (capacity < bytes) return 0;
    const auto &s = format.s;
    const auto &pt = s.pt;
    const uint32_t segmentation = s.minSpatialSegmentation;
    const uint32_t depthField = s.depth - 8;   // bit_depth_xxx_minus8
    out[0] = 1;
    out[1] = uint8_t(pt.tier << 5 | pt.profile);
    for (unsigned i = 0; i < 4; ++i) out[2 + i] = uint8_t(pt.compatibility >> (24 - 8 * i));
    for (unsigned i = 0; i < 6; ++i) out[6 + i] = uint8_t(pt.constraints >> (40 - 8 * i));
    out[12] = uint8_t(pt.level);
    out[13] = uint8_t(0xf0 | (segmentation >> 8));
    out[14] = uint8_t(segmentation);
    out[15] = uint8_t(0xfc | (segmentation ? (format.p.wpp ? 3 : 1) : 0));
    out[16] = 0xfd; // 4:2:0
    out[17] = out[18] = uint8_t(0xf8 | depthField); // 8- or 10-bit
    out[19] = out[20] = 0; // average frame rate unspecified
    out[21] = uint8_t(s.subLayers << 3 | uint32_t(s.nested) << 2 | 3); // four-byte NAL lengths
    out[22] = 3;
    out += 23;
    const uint8_t *sets[] = {format.vps, format.sps, format.pps};
    const uint32_t lengths[] = {format.vpsBytes, format.spsBytes, format.ppsBytes};
    for (unsigned i = 0; i < 3; ++i) {
      *out++ = uint8_t(0x80 | (32 + i)); // complete array, with one NAL
      *out++ = 0;
      *out++ = 1;
      *out++ = uint8_t(lengths[i] >> 8);
      *out++ = uint8_t(lengths[i]);
      memcpy(out, sets[i], lengths[i]);
      out += lengths[i];
    }
    return bytes;
  }
};
} // namespace pianovideo::enc
