// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// VP9 admission: the vpcC records, the level table, the envelope and the bounded
// byte-0 sample walk. c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../vt vp9_host.cpp -o /tmp/vp9_host && /tmp/vp9_host
#include <cstdio>
#include <initializer_list>
#include <utility>
#include "vt/PianoVideoVTWire.h"
#include "vt/PianoVideoVTContract.h"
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
    {0, 51, 8, 0x00, true}, {0, 52, 8, 0x00, true}, {0, 62, 8, 0x00, true}, {0, 99, 8, 0x00, false}, // syntax includes levels declined at admission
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
  unsigned matrix = 0;
  for (bool wide : {false,true}) for (unsigned profile : {0u,2u})
    for (auto [w,h] : {std::pair{1920u,1080u},{3840u,2160u},{4096u,2160u},{7680u,4320u}})
      for (auto [num,den] : {std::pair{0u,0u},{30u,1u},{60000u,1001u},{60u,1u},{60001u,1000u},{120u,1u}}) {
        using A = codec::Admission;
        const auto stream = admitted(profile,w==1920?41:51,profile?10:8,w,h);
        codec::Rate rate;
        rate.add(num,den,"matrix");
        const A want = w==1920 ? A::Narrow : !wide || profile || w>4096 ? A::Envelope :
                       num>60*den ? A::RateLimit : A::Wide;
        CHECK(codec::vp9Admission(stream.vp9,wide,rate)==want);
        CHECK(codec::nativeAdmitted(stream,wide)==(w==1920 || (wide && !profile && w<=4096)));
        ++matrix;
      }
  codec::Rate sixty;
  sixty.add(60,1,"matrix");
  CHECK(codec::vp9Admission(admitted(0,50,8,3840,2160).vp9,true,sixty)==codec::Admission::Workload);
  CHECK(!codec::nativeAdmitted(admitted(0,41,8,3840,2160),true));
  CHECK(codec::vp9Admission(admitted(0,52,8,3840,2160).vp9,true,sixty)==codec::Admission::Level);
  CHECK(!codec::nativeAdmitted(admitted(0,51,8,4095,2160),true));
  CHECK(!codec::nativeAdmitted(admitted(0,51,8,4096,2176),true));
  for (unsigned placeholder : {0u,10u}) {
    const auto webm=admitted(0,placeholder,8,3840,2160);
    CHECK(codec::nativeAdmitted(webm,true) && webm.hfiLevel()==9);
  }
  for (unsigned w : {3840u,4096u}) {
    session::Layout slots;
    CHECK(slots.initVp9(w,2176,8));
    const auto &g = slots.vp9Geometry;
    const bool dci=w==4096;
    CHECK(g.bin==(dci?53477376u:50135040u) && g.line==(dci?969472u:938240u));
    CHECK(g.dpb==(dci?13426688u:12591104u) && g.raw==(dci?13369344u:12533760u));
    CHECK(slots.arenaBytes()==(dci?335544320u:316669952u));
    CHECK(session::Vp9Geometry::arenaBytes(w,2176,9)==slots.arenaBytes());
    native::Layout out;
    out.codec=cc("vp09"); out.width=out.codedWidth=w; out.height=2160; out.codedHeight=2176;
    out.bytes=g.raw; out.stride=g.stride; out.scanlines=g.scanlines; out.uvOffset=g.uvOffset;
    CHECK(vtcontract::layout(out,g.raw));
    CHECK(!vtcontract::layout(out,g.raw-1));
    out.bitdepth=10; out.format=cc("x420");
    CHECK(!vtcontract::layout(out,g.raw));
  }
  CHECK(!session::Vp9Geometry::arenaBytes(4098,2176,9) && !session::Vp9Geometry::arenaBytes(4096,2176,10));
  std::printf("VP9 admission matrix: %u rows, 2 wide layouts passed through VT output checks\n",matrix);
  // Published key/inter frame prefixes and the one-byte show-existing header.
  const codec::Config cfg = admitted(0, 21, 8, 1280, 720);
  const uint8_t key[8] = {0x82, 1, 2, 3, 4, 5, 6, 7}, inter[8] = {0x86, 1, 2, 3, 4, 5, 6, 7};
  const uint8_t show[8] = {0x88, 1, 2, 3, 4, 5, 6, 7};
  codec::Picture pic;
  CHECK(codec::accessUnit(key, sizeof key, cfg, &pic) && pic.idr && !pic.showExisting && pic.reference);
  CHECK(!codec::accessUnit(key, sizeof key, cfg, &pic, 4));   // above the cap
  CHECK(!codec::accessUnit(key, 3, cfg, &pic));               // the four-byte floor
  CHECK(codec::accessUnit(inter, sizeof inter, cfg, &pic) && !pic.idr && !pic.showExisting);
  CHECK(codec::accessUnit(show, sizeof show, cfg, &pic) && pic.showExisting && !pic.idr);
  { uint8_t again = 0x8f; CHECK(codec::accessUnit(&again, 1, cfg, &pic) && pic.showExisting && !pic.decodeFrames); }
  { uint8_t bad[8] = {0xc0, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // marker 3
  { uint8_t bad[8] = {0x40, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // marker 1
  { uint8_t bad[8] = {0xa0, 0, 0, 0}; CHECK(!codec::accessUnit(bad, sizeof bad, cfg, &pic)); }   // profile 1 vs vpcC 0
  { uint8_t hidden[8] = {0x84, 0, 0, 0}; CHECK(codec::accessUnit(hidden, sizeof hidden, cfg, &pic) && !pic.showExisting && !pic.idr); }
  // A superframe is one sample: the first frame's header decides, the marker bytes never split.
  const uint8_t super[12] = {0x80,9,9,9, 0x86,7,7,7, 0xc1,4,4,0xc1};
  CHECK(codec::accessUnit(super, sizeof super, cfg, &pic) && pic.idr && pic.decodeFrames==2);
  CHECK(codec::normalized(key, sizeof key, cfg, &pic));
  uint8_t out[16];
  CHECK(codec::normalize(super,sizeof super,out,sizeof out,cfg,true)==sizeof super && !memcmp(super,out,sizeof super));
  for (unsigned index : {4u,8u,9u,10u}) {
    uint8_t bad[sizeof super]; memcpy(bad,super,sizeof super); bad[index]=0xff;
    CHECK(!codec::accessUnit(bad,sizeof bad,cfg,&pic));
  }
  CHECK(codec::normalize(key, sizeof key, out, sizeof out, cfg, true) == sizeof key && !memcmp(out, key, sizeof key));
  CHECK(!codec::normalize(key, sizeof key, out, 4, cfg, true));
  const codec::Config cfg2 = admitted(2, 41, 10, 1920, 1080);
  CHECK(!codec::accessUnit(key, sizeof key, cfg2, &pic));     // profile disagreement with vpcC
  const uint8_t key10[8] = {0x90, 1, 2, 3, 4, 5, 6, 7};       // profile high bit: 2
  CHECK(codec::accessUnit(key10, sizeof key10, cfg2, &pic) && pic.idr);
  std::printf("vp9 admission: %s (%u failures)\n", failures ? "FAIL" : "PASS", failures);
  return failures ? 1 : 0;
}
