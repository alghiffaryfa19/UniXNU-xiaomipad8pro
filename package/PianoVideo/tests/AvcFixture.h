// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Original synthetic AVC (H.264) syntax builder for host admission tests: SPS/PPS/avcC at any size, level, reference count and
// VUI max_dec_frame_buffering, and an IDR slice. Progressive 8-bit 4:2:0, POC type 0, CABAC.
#pragma once
#include <stdint.h>
#include <vector>
#include "HEVCFixture.h"
namespace avcfixture {
using Bytes = std::vector<uint8_t>;
// Emulation prevention and the one-byte AVC NAL header.
inline Bytes nal(uint8_t header, const Bytes &rbsp) {
  Bytes out{header}; unsigned zeros = 0;
  for (uint8_t value : rbsp) { if (zeros >= 2 && value <= 3) { out.push_back(3); zeros = 0; } out.push_back(value); zeros = value ? 0 : zeros + 1; }
  return out;
}
struct Stream {
  uint32_t width, height, codedWidth, codedHeight, profile, level, refs;
  int dpb;            // VUI max_dec_frame_buffering; < 0: no bitstream_restriction
  Bytes sps, pps, avcc;
  Stream(uint32_t w, uint32_t h, uint32_t lvl, uint32_t references = 4, int maxDpb = -1, uint32_t prof = 100, uint32_t coded = 0,
         uint32_t scale = 60000, uint32_t tick = 1001, bool fixed = true)
      : width(w), height(h), codedWidth((w + 15) & ~15u), codedHeight(coded ? coded : (h + 15) & ~15u), profile(prof), level(lvl),
        refs(references), dpb(maxDpb) {
    hevcfixture::Writer s;
    s.put(profile, 8); s.put(0, 8); s.put(level, 8); s.ue(0);
    if (profile == 100) { s.ue(1); s.ue(0); s.ue(0); s.put(0, 1); s.put(0, 1); }
    s.ue(0);                  // log2_max_frame_num_minus4: four frame_num bits
    s.ue(0); s.ue(2);         // POC type 0, six POC LSB bits
    s.ue(refs); s.put(0, 1);
    s.ue(codedWidth / 16 - 1); s.ue(codedHeight / 16 - 1); s.put(1, 1); s.put(1, 1);
    const uint32_t right = codedWidth - width, bottom = codedHeight - height;
    s.put(right || bottom, 1);
    if (right || bottom) { s.ue(0); s.ue(right / 2); s.ue(0); s.ue(bottom / 2); }
    s.put(1, 1);              // VUI
    s.put(0, 1); s.put(0, 1); // aspect ratio, overscan
    s.put(1, 1); s.put(5, 3); s.put(0, 1); s.put(1, 1); s.put(1, 8); s.put(1, 8); s.put(1, 8);  // BT.709 limited range
    s.put(0, 1);              // chroma location
    s.put(scale != 0, 1);
    if (scale) { s.put(tick, 32); s.put(scale, 32); s.put(fixed, 1); }
    s.put(0, 1); s.put(0, 1); s.put(0, 1);  // NAL HRD, VCL HRD, pic_struct
    s.put(dpb >= 0, 1);
    if (dpb >= 0) { s.put(1, 1); s.ue(2); s.ue(1); s.ue(16); s.ue(16); s.ue(dpb < 2 ? uint32_t(dpb) : 2); s.ue(uint32_t(dpb)); }
    s.end(); sps = nal(0x67, s.data);
    hevcfixture::Writer p;
    p.ue(0); p.ue(0); p.put(profile != 66, 1); p.put(0, 1); p.ue(0); p.ue(0); p.ue(0); p.put(0, 1); p.put(0, 2);
    p.se(0); p.se(0); p.se(0); p.put(1, 1); p.put(0, 1); p.put(0, 1);
    if (profile == 100) { p.put(1, 1); p.put(0, 1); p.se(0); }
    p.end(); pps = nal(0x68, p.data);
    avcc = {1, uint8_t(profile), 0, uint8_t(level), 0xff, 0xe1, uint8_t(sps.size() >> 8), uint8_t(sps.size())};
    avcc.insert(avcc.end(), sps.begin(), sps.end());
    avcc.insert(avcc.end(), {1, uint8_t(pps.size() >> 8), uint8_t(pps.size())});
    avcc.insert(avcc.end(), pps.begin(), pps.end());
    if (profile == 100) avcc.insert(avcc.end(), {0xfd, 0xf8, 0xf8, 0});
  }
  uint32_t macroblocks() const { return (codedWidth / 16) * (codedHeight / 16); }
  // An IDR I slice starting at macroblock `first`, with `payload` bytes of slice data.
  Bytes idr(uint32_t first = 0, unsigned payload = 16) const {
    hevcfixture::Writer w; w.ue(first); w.ue(7); w.ue(0); w.put(0, 4); w.ue(0); w.put(0, 6);
    for (unsigned i = 0; i < payload; ++i) w.put(0x80, 8);
    w.end(); return nal(0x65, w.data);
  }
};
// Four-byte length-prefixed access unit.
inline Bytes lengthPrefixed(const std::vector<Bytes> &nals) {
  Bytes out;
  for (const auto &n : nals) {
    const uint32_t size = uint32_t(n.size());
    out.insert(out.end(), {uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)});
    out.insert(out.end(), n.begin(), n.end());
  }
  return out;
}
} // namespace avcfixture
