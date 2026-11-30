// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Independently implemented, bounded VP9 profile 0/2 vpcC admission.
// VP9 has no parameter sets: the configuration and active dimensions come from
// the vpcC/ImageDescription at dsta, and the firmware's PSC re-checks them.
// A sample is one complete VP9 frame or superframe; the host reads only the
// uncompressed header's first byte (frame marker, profile, show-existing and
// frame type) and never parses coding syntax — the firmware validates that.
#pragma once
#include <stdint.h>
#include <string.h>
namespace pianovideo { namespace vp9 {
constexpr uint32_t kAuNarrow = 1u << 20, kAuWide = 4u << 20;   // the AU caps in force, like AVC/HEVC
constexpr uint32_t MaxAu = kAuNarrow;
// VP9 levels 1.0-5.0 only (the firmware's LEVEL_VP9 cap); the vpcC level byte is level×10.
// Level 0 (unspecified) is admitted; the nine defined byte values map to the
// V4L2 level menu index 0..8 the firmware consumes: (byte/10-1)*2 + (byte%10 ? 1 : 0).
constexpr uint32_t kMaxLevelByte = 50;
struct Config {
  uint32_t profile = 0, levelByte = 0, bitDepth = 8, chromaSubsampling = 0;
  uint32_t primaries = 0, transfer = 0, matrix = 0;   // carried, never gating
  uint32_t width = 0, height = 0;                     // the active dimensions from the ImageDescription
  bool valid() const { return width && height && (profile == 0 ? bitDepth == 8 : profile == 2 && bitDepth == 10); }
  bool same(const Config &c) const { return profile == c.profile && levelByte == c.levelByte &&
    bitDepth == c.bitDepth && chromaSubsampling == c.chromaSubsampling && width == c.width && height == c.height; }
  uint32_t parameterBytes() const { return 0; }   // a VP9 sample is a complete frame: nothing is prepended
  uint32_t format() const { return 0x76703039u; } // vp09
  uint32_t pixelFormat() const { return bitDepth == 10 ? 0x78343230u : 0x34323076u; } // x420 / 420v
  uint32_t hfiProfile() const { return profile; }
  uint32_t hfiLevel() const { return !levelByte ? 0u : (levelByte / 10 - 1) * 2 + (levelByte % 10 ? 1u : 0u); }
};
// VPCodecConfigurationRecord v1 (20 bytes with its 4-byte header) or v0 (12).
// v1 payload: version(8) profile(8) level(8) bitDepth(8) chromaSubsampling(8)
// primaries(8) transfer(8) matrix(8) codecInit(16) then six reserved bytes.
// chromaSubsampling: bit 0 the full-range flag, bits 1-2 the subsampling (0 = 4:2:0).
inline bool parseVpcC(const uint8_t *p, uint32_t n, Config &c) {
  c = Config{};
  if (!p || (n != 20 && n != 12)) return false;
  const uint32_t version = p[0];
  if ((n == 20) != (version == 1)) return false;   // v1 is 20 bytes, v0 is 12, nothing else
  c.profile = p[1]; c.levelByte = p[2]; c.bitDepth = p[3]; c.chromaSubsampling = p[4];
  c.primaries = p[5]; c.transfer = p[6]; c.matrix = p[7];
  const bool codecInit = n == 20 && ((p[8] << 8) | p[9]);
  if (codecInit || (c.chromaSubsampling & 1) || (c.chromaSubsampling & 6)) return false;   // limited-range 4:2:0 only
  if (c.profile != 0 && c.profile != 2) return false;
  if (c.levelByte > kMaxLevelByte) return false;
  if (c.profile == 0 ? c.bitDepth != 8 : c.bitDepth != 10) return false;
  return true;
}
struct Picture {
  bool idr = false, reference = false;   // key frame / references an earlier picture
  bool showExisting = false;             // re-shows an existing DPB picture (no new decode)
  uint32_t nalType = 0, temporalId = 0;
};
// The one bounded header-prefix read of byte 0, in the uncompressed_header's bit
// order: frame_marker(2) profile_low(1) profile_high(1) [reserved, profiles > 2
// only] show_existing_frame(1) frame_type(1). The first sample must start a key
// frame; every later sample (each VT sample one frame or one whole superframe,
// never split) is checked for the marker and the profile only.
inline bool accessUnit(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  Picture out;
  if (!p || !c.valid() || n < 4 || n > cap) return false;
  const uint32_t b0 = p[0];
  if ((b0 >> 6) != 2) return false;   // frame_marker == 2
  const uint32_t profile = ((b0 >> 4) & 1) * 2 | ((b0 >> 5) & 1);   // low at bit 5, high at bit 4
  if (profile != c.profile) return false;
  if (b0 & 0x08) return false;                       // the reserved bit is profile-3 only
  out.showExisting = (b0 & 0x04) != 0;
  out.idr = !out.showExisting && !(b0 & 0x02);       // frame_type 0 is the key frame
  out.reference = !out.showExisting;                 // key and inter frames both feed the DPB
  if (v) *v = out;
  return true;
}
inline bool normalized(const uint8_t *p, uint32_t n, const Config &c, Picture *v = nullptr, uint32_t cap = MaxAu) {
  return accessUnit(p, n, c, v, cap);
}
// No parameter prefix exists: the validated sample goes to the bitstream slot unchanged.
inline uint32_t normalize(const uint8_t *p, uint32_t n, uint8_t *out, uint32_t cap, const Config &c, bool) {
  if (!out || !accessUnit(p, n, c, nullptr, cap) || n > cap) return 0;
  memcpy(out, p, n);
  return n;
}
} }
