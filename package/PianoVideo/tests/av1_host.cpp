// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// AV1 admission: the av1C records, the level table, the envelope (and its computed wide
// extension), and the bounded temporal-unit OBU walk.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../vt av1_host.cpp -o /tmp/av1_host && /tmp/av1_host
#include <cstdio>
#include <utility>
#include <vector>
#include "vt/PianoVideoVTWire.h"
#include "vt/PianoVideoCodec.h"
using namespace pianovideo;
using vtwire::cc;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)
static codec::Config admitted(uint32_t level, uint32_t width, uint32_t height, uint32_t csp = 0) {
  codec::Config c;
  const uint8_t av1C[4] = {0x81, uint8_t(level & 31), uint8_t(0x0c | csp), 0};   // 4:2:0: subs_x=1, subs_y=1
  CHECK(codec::parseAv1(av1C, sizeof av1C, c));
  c.av1.width = width; c.av1.height = height; c.s.width = width; c.s.height = height;
  c.s.codedWidth = width; c.s.codedHeight = height;
  CHECK(c.valid());
  return c;
}
// OBU builders. hdr: forbidden(1) type(4) ext(1) hasSize(1) reserved(1).
static std::vector<uint8_t> obu(uint32_t type, const std::vector<uint8_t> &body, bool hasSize = true, bool ext = false) {
  std::vector<uint8_t> o;
  o.push_back(uint8_t((type << 3) | (ext ? 4 : 0) | (hasSize ? 2 : 0)));
  if (ext) o.push_back(0);
  if (hasSize) {
    uint32_t size = uint32_t(body.size());
    for (;;) {
      if (size < 128) { o.push_back(uint8_t(size)); break; }
      o.push_back(uint8_t((size & 0x7f) | 0x80));
      size >>= 7;
    }
  }
  o.insert(o.end(), body.begin(), body.end());
  return o;
}
static std::vector<uint8_t> join(const std::vector<std::vector<uint8_t>> &parts) {
  std::vector<uint8_t> all;
  for (const auto &p : parts) all.insert(all.end(), p.begin(), p.end());
  return all;
}
int main() {
  // The av1C record: exactly the four header bytes (0x81 marker/version), Main profile 0,
  // 8-bit 4:2:0 monochrome-free, main tier. Levels 0..17 (2.0-6.1) admitted.
  codec::Config c;
  const uint8_t rec[4] = {0x81, 0x00, 0x0c, 0x00};   // level 0 (2.0), 4:2:0, csp unknown
  CHECK(codec::parseAv1(rec, sizeof rec, c) && c.av1.profile == 0 && c.av1.level == 0 && c.av1.bitDepth == 8);
  for (uint32_t n : {0u, 3u, 5u, 8u}) {
    uint8_t bad[8] = {};
    memcpy(bad, rec, n < sizeof rec ? n : sizeof rec);
    CHECK(!codec::parseAv1(bad, n, c));
  }
  { uint8_t bad[4] = {0x82, 0, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); }   // version 2
  { uint8_t bad[4] = {0x01, 0, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); }   // marker 0
  { uint8_t bad[4] = {0x81, 0x20, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // profile 1
  { uint8_t bad[4] = {0x81, 0x40, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // profile 2
  { uint8_t bad[4] = {0x81, 0xc0, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // profile 7
  { uint8_t bad[4] = {0x81, 0x12, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // level 18
  { uint8_t bad[4] = {0x81, 0x1f, 0, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // level 31
  { uint8_t bad[4] = {0x81, 0, 0x80, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // high tier
  { uint8_t bad[4] = {0x81, 0, 0x40, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // high_bitdepth
  { uint8_t bad[4] = {0x81, 0, 0x20, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // twelve_bit
  { uint8_t bad[4] = {0x81, 0, 0x10, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // monochrome
  { uint8_t bad[4] = {0x81, 0, 0x0c, 0}; CHECK(codec::parseAv1(bad, sizeof bad, c)); }   // 4:2:0 (x=y=1)
  { uint8_t bad[4] = {0x81, 0, 0x04, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // subs x=0 (4:2:2)
  { uint8_t bad[4] = {0x81, 0, 0x08, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // subs y=0
  { uint8_t bad[4] = {0x81, 0, 0x03, 0}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // csp 3 reserved
  { uint8_t bad[4] = {0x81, 0, 0x0e, 0}; CHECK(codec::parseAv1(bad, sizeof bad, c)); }   // csp colocated ok
  { uint8_t bad[4] = {0x81, 0, 0x0c, 0x20}; CHECK(!codec::parseAv1(bad, sizeof bad, c)); } // byte3 reserved
  { uint8_t bad[4] = {0x81, 0, 0x0c, 0x10}; CHECK(codec::parseAv1(bad, sizeof bad, c)); }   // ipd_present ok
  // The level table: the V4L2 av1_level menu index equals seq_level_idx (2.0 = 0 .. 6.1 = 17).
  for (auto [level, index] : {std::pair<uint32_t, uint32_t>{0u, 0u}, {12u, 12u}, {13u, 13u}, {17u, 17u}}) {
    const uint8_t r[4] = {0x81, uint8_t(level), 0x0c, 0};
    CHECK(codec::parseAv1(r, sizeof r, c) && c.av1.hfiLevel() == index && c.av1.hfiProfile() == 0 && c.av1.hfiTier() == 0);
  }
  // same() covers every admitted field; the format and pixel format follow av01/420v.
  const codec::Config a = admitted(0, 1280, 720), b = admitted(0, 1280, 720);
  CHECK(a.same(b) && a.format() == cc("av01") && a.pixelFormat() == cc("420v") && a.parameterBytes() == 0);
  const codec::Config t = admitted(8, 1280, 720);
  CHECK(!a.same(t) && t.hfiLevel() == 8);
  { codec::Config d = a; d.av1.chromaSamplePosition = 2; CHECK(!a.same(d)); }
  // The envelope: active 96..1920x96..1080 (coded 1088) without the wide reservation.
  CHECK(codec::nativeAdmitted(admitted(0, 1280, 720)));
  CHECK(codec::nativeAdmitted(admitted(0, 1920, 1080)));
  CHECK(codec::nativeAdmitted(admitted(17, 96, 96)));
  for (auto [w, h] : {std::pair<uint32_t, uint32_t>{1921u, 1080u}, {1920u, 1081u}, {95u, 720u}, {1280u, 95u}, {3840u, 2160u}})
    CHECK(!codec::nativeAdmitted(admitted(0, w, h)));
  // The wide reservation extends the envelope to 3840x2160 (coded 2176) only while the whole
  // reserved layout (two scratch generations, MaxN DPB/RAW pairs and their guards) fits the arena.
  CHECK(!codec::nativeAdmitted(admitted(0, 3840, 2160)));
  CHECK(!codec::nativeAdmitted(admitted(0, 3840, 2160), true));
  CHECK(codec::nativeAdmitted(admitted(0, 3840, 2160), true, true));
  CHECK(codec::nativeAdmitted(admitted(0, 2560, 1440), true, true));
  CHECK(!codec::nativeAdmitted(admitted(0, 4000, 2160), true, true));
  CHECK(!codec::nativeAdmitted(admitted(0, 3840, 2200), true, true));
  // The bounded temporal-unit walk. A key frame TU: TD, SEQ (profile byte 0), FRAME (show_existing 0, frame_type 0).
  const std::vector<uint8_t> td = obu(2, {}), seq = obu(1, {0x00, 1, 2, 3}), frameKey = obu(6, {0x00, 9, 9});
  const std::vector<uint8_t> keyTu = join({td, seq, frameKey});
  codec::Picture pic;
  CHECK(codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), a, &pic) && pic.idr && !pic.showExisting && pic.reference);
  // A multi-OBU temporal unit is one sample: frame-header + tile-group shapes parse the same way.
  const std::vector<uint8_t> fh = obu(3, {0x00, 1}), tiles = obu(4, {2, 3, 4, 5});
  const std::vector<uint8_t> fhTu = join({td, fh, tiles});
  CHECK(codec::accessUnit(fhTu.data(), uint32_t(fhTu.size()), a, &pic) && pic.idr);
  // Inter and show-existing frames: the first FRAME/FRAME_HEADER byte decides.
  const std::vector<uint8_t> inter = obu(6, {0x40, 9}), show = obu(6, {0x80, 9}), interNh = obu(6, {0x60, 9});
  const std::vector<uint8_t> interTu = join({td, inter});
  CHECK(codec::accessUnit(interTu.data(), uint32_t(interTu.size()), a, &pic) && !pic.idr && !pic.showExisting && pic.reference);
  const std::vector<uint8_t> showTu = join({td, show});
  CHECK(codec::accessUnit(showTu.data(), uint32_t(showTu.size()), a, &pic) && pic.showExisting && !pic.idr && !pic.reference);
  CHECK(codec::accessUnit(join({td, interNh}).data(), uint32_t(join({td, interNh}).size()), a, &pic) && !pic.idr);   // show_frame 0 (alt-ref shape)
  // Structural refusals.
  CHECK(!codec::accessUnit(keyTu.data(), uint32_t(keyTu.size()), a, &pic, 4));            // above the cap
  { auto bad = keyTu; bad.push_back(0);                                                 // trailing garbage byte
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = keyTu; bad[2] |= 0x80;                                                   // the SEQ OBU's forbidden bit
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = keyTu; bad[2] |= 1;                                                      // the OBU reserved bit
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = join({td, obu(9, {0})});                                                 // reserved OBU type 9
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = join({td, obu(0, {0})});                                                 // reserved OBU type 0
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto bad = join({td, obu(6, {0x00}, true, true)}); bad[3] |= 7;                     // the extension's reserved bits
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { auto good = obu(6, {0x00, 9});                                                      // obu_size past the sample
    good[1] = 0xff; good[2] = 0x7f;
    auto bad = join({td, good});
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { const std::vector<uint8_t> tilesOnly = join({obu(4, {2, 3}), obu(8, {4})});         // tile data alone: the
    CHECK(!codec::accessUnit(tilesOnly.data(), uint32_t(tilesOnly.size()), a, &pic)); }   // incomplete-TU refusal
  { const std::vector<uint8_t> padOnly = obu(15, {0});
    CHECK(!codec::accessUnit(padOnly.data(), uint32_t(padOnly.size()), a, &pic)); }
  { const std::vector<uint8_t> tdSeq = join({td, seq});                                 // no frame at all
    CHECK(!codec::accessUnit(tdSeq.data(), uint32_t(tdSeq.size()), a, &pic)); }
  { const std::vector<uint8_t> seq2 = obu(1, {0x20, 1});                                // SEQ profile 1 vs av1C 0
    auto bad = join({td, seq2, frameKey});
    CHECK(!codec::accessUnit(bad.data(), uint32_t(bad.size()), a, &pic)); }
  { const uint8_t open[] = {uint8_t(6 << 3 | 0), 0x00, 9};                              // an open OBU (no size) is
    CHECK(codec::accessUnit(open, sizeof open, a, &pic) && pic.idr); }                    // legal as the only, last OBU
  { const uint8_t openThen[] = {uint8_t(2 << 3 | 0), uint8_t(6 << 3 | 0), 0x00, 9};     // an open OBU must end the unit
    CHECK(!codec::accessUnit(openThen, sizeof openThen, a, &pic)); }
  { const uint8_t one[] = {0x02};                                                       // a one-byte tail is never a header
    CHECK(!codec::accessUnit(one, sizeof one, a, &pic)); }
  // normalize copies the validated temporal unit verbatim.
  CHECK(codec::normalized(keyTu.data(), uint32_t(keyTu.size()), a, &pic));
  std::vector<uint8_t> out(keyTu.size() + 8);
  CHECK(codec::normalize(keyTu.data(), uint32_t(keyTu.size()), out.data(), uint32_t(out.size()), a, true) == keyTu.size() &&
    !memcmp(out.data(), keyTu.data(), keyTu.size()));
  CHECK(!codec::normalize(keyTu.data(), uint32_t(keyTu.size()), out.data(), 4, a, true));
  std::printf("av1 admission: %s (%u failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
