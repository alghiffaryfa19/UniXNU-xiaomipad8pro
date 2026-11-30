// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Independently implemented, bounded AV1 Main 8-bit av1C admission.
// AV1 has no parameter sets either: the configuration and active dimensions come
// from the av1C/ImageDescription at dsta, and the firmware's PSC re-checks them.
// A sample is one complete temporal unit; the host walks only the OBU headers and
// sizes (never coding syntax) — the firmware validates the bitstream. The walk
// refuses a temporal unit made of tile data alone (the incomplete-TU shape the
// third-party VA-API backend choked on) and a trailing partial OBU.
#pragma once
#include <stdint.h>
#include <string.h>
namespace pianovideo { namespace av1 {
constexpr uint32_t kAuNarrow = 1u << 20, kAuWide = 4u << 20;   // the AU caps in force, like AVC/HEVC/VP9
constexpr uint32_t MaxAu = kAuNarrow;
// The firmware's LEVEL_AV1 menu is the V4L2 av1_level enum, whose index equals the
// sequence header's seq_level_idx for the defined range: 2.0 is 0, 6.1 is 17.
constexpr uint32_t kMaxLevel = 17;
struct Config {
  uint32_t profile = 0, level = 0, bitDepth = 8, tier = 0, chromaSamplePosition = 0;
  uint32_t width = 0, height = 0;   // the active dimensions from the ImageDescription
  bool valid() const { return width && height && profile == 0 && bitDepth == 8 && !tier; }
  bool same(const Config &c) const { return profile == c.profile && level == c.level && bitDepth == c.bitDepth &&
    tier == c.tier && chromaSamplePosition == c.chromaSamplePosition && width == c.width && height == c.height; }
  uint32_t parameterBytes() const { return 0; }   // a TU goes to the bitstream slot unchanged
  uint32_t format() const { return 0x61763031u; } // av01
  uint32_t pixelFormat() const { return 0x34323076u; } // 420v (8-bit NV12 only)
  uint32_t hfiProfile() const { return profile; }      // V4L2 av1_profile MAIN = 0
  uint32_t hfiLevel() const { return level; }          // the V4L2 av1_level menu index
  uint32_t hfiTier() const { return tier; }            // the TIER_AV1 cap: main tier 0
};
// AV1CodecConfigurationRecord v1, the four header bytes (inline mode; a record that
// carries configOBUs is refused). byte 0: marker(1)=1, version(7)=1. byte 1:
// seq_profile(3), seq_level_idx_0(5). byte 2: seq_tier_0(1), high_bitdepth(1),
// twelve_bit(1), monochrome(1), chroma_subsampling_x(1), chroma_subsampling_y(1),
// chroma_sample_position(2). byte 3: reserved(3), initial_presentation_delay_present(1),
// initial_presentation_delay_minus_one(4).
inline bool parseAv1C(const uint8_t *p, uint32_t n, Config &c) {
  c = Config{};
  if (!p || n != 4) return false;
  if (p[0] != 0x81) return false;                       // marker 1, version 1
  c.profile = p[1] >> 5; c.level = p[1] & 31;
  c.tier = (p[2] >> 7) & 1;
  const uint32_t high = (p[2] >> 6) & 1, twelve = (p[2] >> 5) & 1, mono = (p[2] >> 4) & 1;
  const uint32_t subsX = (p[2] >> 3) & 1, subsY = (p[2] >> 2) & 1;
  c.chromaSamplePosition = p[2] & 3;
  if (p[3] & 0xe0) return false;                        // the reserved bits
  if (c.profile != 0 || c.level > kMaxLevel || c.tier) return false;
  if (high || twelve || mono || !subsX || !subsY || c.chromaSamplePosition > 2) return false;
  return true;
}
struct Picture {
  bool idr = false, reference = false;   // key frame / feeds the DPB
  bool showExisting = false;             // re-shows an existing DPB picture (no new decode)
  uint32_t obuType = 0;
};
inline bool obuPayload(uint32_t type) { return type == 1 || type == 3 || type == 6; }   // SEQ / FRAME_HEADER / FRAME
inline bool obuUnit(uint32_t type) { return type == 1 || type == 2 || type == 3 || type == 6; }
// The bounded temporal-unit walk. Every OBU: forbidden bit 7 refused, reserved bit 0
// refused, the type one of SEQ(1) TD(2) FRAME_HEADER(3) TILE_GROUP(4) METADATA(5)
// FRAME(6) REDUNDANT_FRAME_HEADER(7) TILE_LIST(8) PADDING(15); the extension byte's
// reserved bits refused; obu_size a bounded leb128 and never past the sample (an
// open OBU without a size field must be the last one). The first FRAME/FRAME_HEADER
// OBU decides the picture: show_existing bit 7, frame_type bits 6-5 (0 = key). Every
// SEQUENCE_HEADER's profile byte must agree with the av1C. A unit with neither a
// sequence header, a temporal delimiter nor a frame is refused.
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  Picture out;
  if (!p || !c.valid() || n < 2 || n > cap) return false;
  uint32_t at = 0;
  bool sawFrame = false, sawUnit = false;
  while (at < n) {
    if (n - at < 2) return false;   // a header plus its size never fits a one-byte tail
    const uint32_t b0 = p[at];
    if (b0 & 0x80) return false;    // forbidden
    if (b0 & 0x01) return false;    // obu_reserved_1bit
    const uint32_t type = (b0 >> 3) & 15;
    if (!type || (type > 8 && type != 15)) return false;
    uint32_t hdr = 1;
    if (b0 & 0x04) {                // extension_flag: temporal_id, spatial_id, reserved
      if (p[at + 1] & 0x07) return false;
      hdr = 2;
    }
    uint64_t size = 0;
    if (b0 & 0x02) {                // has_size_field: leb128 obu_size, bounded by the sample
      uint32_t bytes = 0;
      for (;;) {
        if (bytes == 8 || at + hdr + bytes >= n) return false;
        const uint32_t b = p[at + hdr + bytes];
        size |= uint64_t(b & 0x7f) << (7 * bytes);
        ++bytes;
        if (!(b & 0x80)) break;
      }
      if (size > n - at - hdr - bytes) return false;
      hdr += bytes;
    } else size = n - at - hdr;     // an open OBU must end the temporal unit
    const uint8_t *body = p + at + hdr;
    if (type == 1 && (!size || ((body[0] >> 5) & 7) != c.profile)) return false;
    if ((type == 3 || type == 6) && !sawFrame && size) {
      out.showExisting = (body[0] & 0x80) != 0;
      const uint32_t frameType = (body[0] >> 5) & 3;
      out.idr = !out.showExisting && frameType == 0;
      sawFrame = true;
    }
    if (obuUnit(type)) sawUnit = true;
    out.obuType = type;
    at += hdr + uint32_t(size);
  }
  if (!sawFrame || !sawUnit) return false;   // tile data (or padding) alone: not a picture
  out.reference = !out.showExisting;
  if (v) *v = out;
  return true;
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  return accessUnit(p, n, c, v, cap);
}
// No parameter prefix exists: the validated temporal unit goes to the bitstream slot unchanged.
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool) {
  if (!out || !accessUnit(p, n, c, nullptr, cap) || n > cap) return 0;
  memcpy(out, p, n);
  return n;
}
} }
