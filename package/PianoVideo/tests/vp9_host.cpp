// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// VP9 admission: the vpcC records, the level table, the envelope and the bounded
// byte-0 sample walk. c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../vt vp9_host.cpp -o /tmp/vp9_host && /tmp/vp9_host
#include <cstdio>
#include <initializer_list>
#include <utility>
#include "vt/PianoVideoVTWire.h"
#include "vt/PianoVideoCodec.h"
using namespace pianovideo;
using vtwire::cc;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL %u: %s\n", __LINE__, #x); ++failures; } } while (0)
static codec::Config admitted(uint32_t profile, uint32_t levelByte, uint32_t depth, uint32_t width, uint32_t height) {
  codec::Config c;
  const uint8_t vpcC[20] = {1, uint8_t(profile), uint8_t(levelByte), uint8_t(depth), 0, 1, 6, 6, 0, 0};
  CHECK(codec::parseVp9(vpcC, sizeof vpcC, c));
  c.vp9.width = width; c.vp9.height = height; c.s.width = width; c.s.height = height;
  CHECK(c.valid());
  return c;
}
int main() {
  // The vpcC records: v1 is 20 bytes, v0 is 12, nothing else is admitted.
  codec::Config c;
  const uint8_t v1[20] = {1, 0, 21, 8, 0, 1, 6, 6, 0, 0};
  const uint8_t v0[12] = {0, 0, 21, 8, 0, 1, 6, 6};
  CHECK(codec::parseVp9(v1, sizeof v1, c) && c.vp9.profile == 0 && c.vp9.levelByte == 21 && c.vp9.bitDepth == 8);
  CHECK(codec::parseVp9(v0, sizeof v0, c) && c.vp9.profile == 0 && c.vp9.bitDepth == 8);
  for (uint32_t n : {0u, 11u, 13u, 19u, 21u, 24u, 40u}) {
    uint8_t bad[40] = {};
    memcpy(bad, v1, n < sizeof v1 ? n : sizeof v1);
    CHECK(!codec::parseVp9(bad, n, c));
  }
  { uint8_t bad[20] = {2, 0, 21, 8, 0, 0, 0, 0, 0, 0}; CHECK(!codec::parseVp9(bad, sizeof bad, c)); }   // wrong version
  { uint8_t bad[12] = {1, 0, 21, 8, 0, 0, 0, 0}; CHECK(!codec::parseVp9(bad, sizeof bad, c)); }         // v1 shape in 12 bytes
  // The admission table: profile 0 8-bit then profile 2 10-bit, limited-range 4:2:0 only.
  struct V { uint32_t profile, level, depth, sub; bool ok; };
  const V table[] = {
    {0, 21, 8, 0x00, true}, {0, 0, 8, 0x00, true},    // level 0 (unspecified) admitted
    {2, 41, 10, 0x00, true}, {2, 0, 10, 0x00, true},
    {0, 10, 8, 0x00, true}, {0, 50, 8, 0x00, true},
    {1, 21, 8, 0x00, false}, {3, 21, 8, 0x00, false}, // profiles 1/3 refused
    {0, 21, 12, 0x00, false}, {0, 21, 10, 0x00, false}, {2, 41, 8, 0x00, false},   // wrong depths
    {0, 21, 8, 0x01, false},                          // full range
    {0, 21, 8, 0x02, false}, {0, 21, 8, 0x04, false}, {0, 21, 8, 0x06, false},     // 4:2:2/4:4:4
    {0, 51, 8, 0x00, false}, {0, 99, 8, 0x00, false}, // above 5.0
  };
  for (const V &v : table) {
    const uint8_t rec[20] = {1, uint8_t(v.profile), uint8_t(v.level), uint8_t(v.depth), uint8_t(v.sub), 0, 0, 0, 0, 0};
    CHECK(codec::parseVp9(rec, sizeof rec, c) == v.ok);
  }
  { uint8_t init[20] = {1, 0, 21, 8, 0, 0, 0, 0, 0, 4}; CHECK(!codec::parseVp9(init, sizeof init, c)); }   // codecInit
  // The level table: the nine defined bytes map to the V4L2 menu index; 0 maps to 0.
  for (auto [byte, index] : {std::pair<uint32_t, uint32_t>{10u, 0u}, {11u, 1u}, {20u, 2u}, {21u, 3u}, {30u, 4u}, {31u, 5u}, {40u, 6u}, {41u, 7u}, {50u, 8u}, {0u, 0u}}) {
    const uint8_t rec[20] = {1, 0, uint8_t(byte), 8, 0, 0, 0, 0, 0, 0};
    CHECK(codec::parseVp9(rec, sizeof rec, c) && c.vp9.hfiLevel() == index);
  }
  // The envelope: active 96..1920x96..1080, profile 0 8-bit.
  CHECK(codec::nativeAdmitted(admitted(0, 21, 8, 1280, 720)));
  CHECK(codec::nativeAdmitted(admitted(0, 21, 8, 1920, 1080)));
  CHECK(codec::nativeAdmitted(admitted(0, 0, 8, 96, 96)));
  CHECK(codec::nativeAdmitted(admitted(2, 41, 10, 1920, 1080)));
  for (auto [w, h] : {std::pair<uint32_t, uint32_t>{1921u, 1080u}, {1920u, 1081u}, {95u, 720u}, {1280u, 95u}, {3840u, 2160u}})
    CHECK(!codec::nativeAdmitted(admitted(0, 21, 8, w, h)));
  // same() covers every admitted field; format/pixel-format follow the depth.
  const codec::Config a = admitted(0, 21, 8, 1280, 720), b = admitted(0, 21, 8, 1280, 720);
  CHECK(a.same(b) && a.format() == cc("vp09") && a.pixelFormat() == cc("420v") && a.parameterBytes() == 0);
  const codec::Config t = admitted(2, 41, 10, 1920, 1080);
  CHECK(!a.same(t) && t.pixelFormat() == cc("x420") && t.hfiProfile() == 2 && t.hfiLevel() == 7);
  CHECK(a.hfiProfile() == 0);
  { codec::Config d = a; d.vp9.levelByte = 20; CHECK(!a.same(d)); }
  { codec::Config d = a; d.vp9.chromaSubsampling = 1; CHECK(!a.same(d)); }
  // The bounded byte-0 walk, in the uncompressed_header's bit order: marker(2) low(1) high(1) reserved(1)
  // show_existing(1) frame_type(1). 0x80 key, 0x82 inter, 0x84 show-existing; the reserved bit 3 refuses.
  const codec::Config cfg = admitted(0, 21, 8, 1280, 720);
  const uint8_t key[8] = {0x80, 1, 2, 3, 4, 5, 6, 7}, inter[8] = {0x82, 1, 2, 3, 4, 5, 6, 7};
  const uint8_t show[8] = {0x84, 1, 2, 3, 4, 5, 6, 7};
  codec::Picture pic;
  CHECK(codec::accessUnit(key, sizeof key, cfg, &pic) && pic.idr && !pic.showExisting && pic.reference);
  CHECK(!codec::accessUnit(key, sizeof key, cfg, &pic, 4));   // above the cap
  CHECK(!codec::accessUnit(key, 3, cfg, &pic));               // the four-byte floor
  CHECK(codec::accessUnit(inter, sizeof inter, cfg, &pic) && !pic.idr && !pic.showExisting);
  CHECK(codec::accessUnit(show, sizeof show, cfg, &pic) && pic.showExisting && !pic.idr);
  { uint8_t bad[8] = {0x88, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // the reserved bit
  { uint8_t bad[8] = {0xc0, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // marker 3
  { uint8_t bad[8] = {0x40, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // marker 1
  { uint8_t bad[8] = {0xa0, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // profile 1 vs vpcC 0
  { uint8_t ok6[8] = {0x86, 0, 0, 0}; CHECK(codec::accessUnit(ok6, sizeof ok6, cfg, &pic) && pic.showExisting); }   // bit 1 is payload there
  // A superframe is one sample: the first frame's header decides, the marker bytes never split.
  const uint8_t super[12] = {0x80, 9, 9, 9, 9, 9, 9, 9, 9, 0x2e, 0x00, 0x80};
  CHECK(codec::accessUnit(super, sizeof super, cfg, &pic) && pic.idr);
  CHECK(codec::normalized(key, sizeof key, cfg, &pic));
  uint8_t out[16];
  CHECK(codec::normalize(key, sizeof key, out, sizeof out, cfg, true) == sizeof key && !memcmp(out, key, sizeof key));
  CHECK(!codec::normalize(key, sizeof key, out, 4, cfg, true));
  const codec::Config cfg2 = admitted(2, 41, 10, 1920, 1080);
  CHECK(!codec::accessUnit(key, sizeof key, cfg2, &pic));     // profile disagreement with vpcC
  const uint8_t key10[8] = {0x90, 1, 2, 3, 4, 5, 6, 7};       // profile high bit: 2
  CHECK(codec::accessUnit(key10, sizeof key10, cfg2, &pic) && pic.idr);
  std::printf("vp9 admission: %s (%u failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
