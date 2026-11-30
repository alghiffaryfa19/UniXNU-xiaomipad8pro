// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#include <cassert>
#include "HEVCFixture.h"
#include "../VideoEncodeHEVC.h"

#define CHECK(x) assert(x)
#include "VideoEncodePeer.h"

using namespace pianovideo;
using namespace pianovideo::enc;
using namespace hevcfixture;

static Fixture main8(const Vui *vui = nullptr, const Vui *vps = nullptr)
{
  return Fixture(8, false, 1920, 1088, 150, 8, 0, vui, vps);
}

static void annex(Bytes &out, const Bytes &nal, bool longPrefix = true)
{
  if (longPrefix) out.push_back(0);
  out.insert(out.end(), {0, 0, 1});
  out.insert(out.end(), nal.begin(), nal.end());
}

static Bytes joined(const Fixture &f)
{
  Bytes out;
  annex(out, f.vps);
  annex(out, f.sps, false);
  annex(out, f.pps);
  annex(out, f.slice(), false);
  return out;
}

static void hardware()
{
  const auto &g = kHevc1080p;
  assert(g.width == 1920 && g.height == 1080 && g.codedWidth == 1920 && g.codedHeight == 1088 && g.codedCrop() == 8);
  assert(g.stride == 1920 && g.scanlines == 1088 && g.uvScanlines == 544 && g.uvOffset == 2088960);
  assert(g.rawBytes == 3133440 && g.bitstreamBytes == 1568768);
  assert(g.internal.bin == 21661184 && g.internal.comv == 458752 && g.internal.nonComv == 345600);
  assert(g.internal.line == 973824 && g.internal.dpb == 12636160 && !g.internal.vpss);
  session::Layout layout;
  assert(buildLayout(layout, g) && layout.used == 14 && layout.bytes == 55443456 && !layout.hevc);
  for (unsigned i = 0; i < layout.used; ++i) {
    const auto &slot = layout.buf[i];
    const auto end = align(slot.off + slot.capacity, 16384) + 16384;
    assert(!(slot.off % 16384) && end == (i + 1 < layout.used ? layout.buf[i + 1].off : layout.bytes));
  }

  encfixture::Peer peer;
  EncodeSelfTest<encfixture::Peer> tx(peer, layout);
  tx.g = g;
  tx.set.codec = CodecEncodeHevc;
  tx.set.level = LevelHevc50;
  tx.streaming = peer.streaming = true;
  // Main10 stays refused while the 10-bit lane is off (machdep.piano_video_enc_10bit default 0);
  // AVC profiles and AVC's default level are refused for the HEVC session.
  for (uint32_t profile : {uint32_t(HevcMain10), uint32_t(AvcHigh)}) {
    tx.set.profile = profile;
    assert(!admitted(tx.set) && tx.startSession() == kErrArgument && peer.sent.empty());
    tx.r.error = 0;
  }
  tx.set.profile = HevcMain;
  tx.set.level = Level50;
  assert(!admitted(tx.set));   // AVC's default level is not the HEVC menu
  tx.set.level = LevelHevc50;
  tx.set.bitrate = maxHfiBitrate(CodecEncodeHevc, HevcMain);
  assert(admitted(tx.set));
  tx.set.bitrate = 2000000;
  // MainStill is admitted (CQ or VBR alike); the CQ quality rides HFI_PROP_QUALITY_MODE.
  tx.set.profile = HevcMainStill;
  assert(admitted(tx.set));
  tx.set.rc = RcCq;
  tx.set.quality = 80;
  assert(admitted(tx.set));
  const Script cq = capabilities(tx.set);
  unsigned qualityProps = 0;
  for (unsigned i = 0; i < cq.n; ++i)
    if (cq.p[i].id == PropQualityMode) {
      ++qualityProps;
      assert(cq.p[i].v[0] == 80 && cq.p[i].port == PortBitstream);
    }
  assert(qualityProps == 1);   // the session emits the script at both stages
  tx.set.rc = RcCbrCfr;
  tx.set.quality = 0;
  tx.set.peak = 2500000;
  assert(admitted(tx.set));
  const Script cbr = capabilities(tx.set);
  unsigned peaks = 0, stages1 = 0;
  for (unsigned i = 0; i < cbr.n; ++i) {
    if (cbr.p[i].id == PropPeakBitrate) {
      ++peaks;
      assert(cbr.p[i].v[0] == 2500000 && cbr.p[i].port == PortRaw);
    }
    if (cbr.p[i].id == PropStage) {
      ++stages1;
      assert(cbr.p[i].v[0] == Stage1);
    }
    if (cbr.p[i].id == PropQualityMode) assert(false);
  }
  assert(peaks == 1 && stages1 == 1);
  const uint32_t cbrBin = binSize(g.codedWidth, g.codedHeight, RcCbrCfr, Stage1, 32);
  assert(cbrBin == align(align(align(1920u * 1088u * 3u, 256) / 2, 256) + align(64u * ((1920u + 32) * (1088u + 32) >> 10) + 384, 256), 256) * 4u + 512u);
  tx.set.profile = HevcMain;
  tx.set.rc = RcVbrCfr;
  tx.set.peak = 0;
  assert(admitted(tx.set));
  peer.bind(g, layout);
  assert(!tx.startSession());
  const auto &s = peer.sent;
  assert(s[0].type == Open && s[1].type == 0x03000100 && s[1].port == 0 && s[1].payload == 9 && s[1].v0 == 4);
  assert(s[2].type == PropColorFormat && s[2].v0 == ColorNv12);
  assert(s[3].type == PropRawResolution && s[3].v0 == (1920u << 16 | 1080));
  assert(s[4].type == PropCrop && !s[4].v0 && !s[4].v1);
  assert(s[5].type == PropStride && s[5].v0 == (1920u << 16 | 1088) && s[5].v1 == (1920u << 16 | 544));
  assert(s[6].type == PropColorInfo && s[6].v0 == 0x34000003);
  const auto findProp = [&](uint32_t type, uint32_t port, uint32_t payload, uint32_t value, unsigned count) {
    for (const auto &p : s) if (p.type == type) {
      assert(count && p.port == port && p.payload == payload && p.v0 == value);
      --count;
    }
    assert(!count);
  };
  findProp(PropProfile, PortBitstream, PayloadEnum, 0, 2);
  findProp(PropLevel, PortBitstream, PayloadEnum, 7, 2);
  findProp(PropStage, PortNone, PayloadU32, 2, 2);
  findProp(PropRateControl, PortBitstream, PayloadEnum, 0, 2);
  findProp(PropDeblockingMode, PortBitstream, Payload32Packed, 0x60600, 2);
  findProp(PropMaxBFrames, PortBitstream, PayloadU32, 0, 2);
  findProp(PropCabac, 0, 0, 0, 0);
  findProp(PropFrameRate, PortBitstream, PayloadQ16, 30u << 16, 1);
  findProp(PropComvCount, PortBitstream, PayloadU32, 4, 1);
  const auto comv = std::find_if(s.begin(), s.end(), [](const auto &p) { return p.type == PropComvCount; });
  assert(comv != s.end() && (comv + 1)->type == Buffers && (comv + 1)->v0 == BufComv);
  assert(peer.internals.size() == 5 && peer.arp[5] == 204800);
  const uint32_t types[] = {BufBin, BufComv, BufNonComv, BufLine, BufDpb};
  const uint32_t capacities[] = {21661184, 458752, 345600, 973824, 12636160};
  for (unsigned i = 0; i < 5; ++i)
    assert(peer.internals[i][0] == types[i] && peer.internals[i][5] == capacities[i]);
  assert(!tx.drainStream() && !tx.pump() && tx.streamDrained() && !tx.resumeStream());
  assert(!tx.shutdown() && tx.r.closed && tx.r.stopRaw && tx.r.stopBitstream && !peer.activeSid);
  for (unsigned i = 0; i < layout.used; ++i) assert(!layout.buf[i].queued);

  EncodeSelfTest<encfixture::Peer> unconfirmed(peer, layout);
  unconfirmed.g = g;
  unconfirmed.set = tx.set;
  unconfirmed.streaming = peer.dropCloseAck = true;
  ++unconfirmed.sessionId;
  assert(!unconfirmed.startSession() && unconfirmed.shutdown() == kErrHfiTimeout);
  assert(!unconfirmed.r.closed && peer.activeSid == unconfirmed.sessionId && layout.find(BufArp, 0)->queued);
}

static void framing()
{
  const Vui color{.describe = true};
  const Vui vpsTiming{.scale = 60, .ticks = 2};
  const auto f = main8(&color, &vpsTiming);
  const auto good = joined(f);
  Bytes out(HevcFraming::MaxHvcc, 0xa5);
  uint8_t config[HevcFraming::MaxHvcC];
  HevcFraming framing;
  const auto convert = [&](const Bytes &data) { return framing.convert(data.data(), data.size(), out.data(), out.size()); };
  assert(!framing.writeHvcC(config, sizeof config));
  for (size_t n = 0; n < good.size(); ++n)
    assert(!framing.convert(good.data(), n, out.data(), out.size()).bytes);
  assert(!framing.writeHvcC(config, sizeof config) && out[0] == 0xa5);
  assert(!framing.convert(good.data(), good.size(), out.data(), 1).bytes && out[0] == 0xa5);
  auto bad = good;
  annex(bad, f.slice()); // a second picture invalidates initial header admission
  assert(!convert(bad).bytes && !framing.writeHvcC(config, sizeof config) && out[0] == 0xa5);
  assert(!framing.convert(bad.data(), bad.size(), bad.data(), bad.size()).bytes);

  Bytes access{0, 0};
  annex(access, {0x46, 1, 0x10}); // AUD
  annex(access, f.vps);
  annex(access, f.sps, false);
  annex(access, f.pps);
  const Bytes prefix{0x4e, 1, 4, 1, 0x22, 0x80}, suffix{0x50, 1, 4, 1, 0x22, 0x80};
  annex(access, prefix, false);
  annex(access, f.slice());
  annex(access, f.slice(19, 2, 0, 0, 1, 1));
  annex(access, suffix);
  annex(access, {0x4c, 1, 0xff, 0x80}, false); // filler
  access.insert(access.end(), {0, 0, 0});
  Bytes expected;
  append(expected, prefix);
  append(expected, f.slice());
  append(expected, f.slice(19, 2, 0, 0, 1, 1));
  append(expected, suffix);
  const auto first = convert(access);
  assert(first.sync && first.bytes == expected.size() && !memcmp(out.data(), expected.data(), first.bytes));
  const auto n = framing.writeHvcC(config, sizeof config);
  assert(n == f.hvcc.size() && !memcmp(config, f.hvcc.data(), n) && !framing.writeHvcC(config, n - 1));
  hevc::Config parsed;
  assert(hevc::config(config, n, parsed) && parsed.s.depth == 8 && parsed.s.bottom == 8);
  assert(parsed.s.timing.scale == 30 && parsed.v.timing.ticksPerPoc == 2);
  assert(hevc::accessUnit(out.data(), first.bytes, parsed));

  assert(convert(good).sync);
  Bytes inter;
  annex(inter, f.slice(1, 1));
  const auto p = convert(inter);
  assert(p.bytes == inter.size() && !p.sync && hevc::accessUnit(out.data(), p.bytes, parsed));
  assert(!convert(joined(main8())).bytes); // valid but changed parameter sets
  for (const Bytes &nal : {f.slice(1, 0), f.slice(19, 2, 1), f.slice(19, 2, 0, 0, 1, 511),
                          Bytes{0xa6, 1, 0x80}, Bytes{0x26, 0, 0x80}, Bytes{0x26, 9, 0x80},
                          Bytes{0x26, 1, 0, 0, 3, 4}, Bytes{0x4e, 1, 4, 12, 0x80}}) {
    Bytes data;
    annex(data, nal);
    assert(!convert(data).bytes);
  }
  Bytes duplicate;
  annex(duplicate, f.vps);
  duplicate.insert(duplicate.end(), good.begin(), good.end());
  assert(!convert(duplicate).bytes);
  duplicate.clear();
  annex(duplicate, f.vps);
  annex(duplicate, f.slice());
  assert(!convert(duplicate).bytes);
  for (unsigned i = 0; i < HevcFraming::MaxNals; ++i) annex(inter, {0x4c, 1, 0xff, 0x80});
  assert(!convert(inter).bytes && convert(good).sync);
  assert(!convert(Bytes(HevcFraming::MaxAnnexB + 1, 0x80)).bytes);

  const Vui full{.fullRange = true}, bt709{.describe = true, .color = 0x010101};
  const Vui badRate{.scale = 29}, zeroTime{.units = 0}, badTicks{.scale = 60, .ticks = UINT32_MAX};
  const Fixture denied[] = {Fixture(10, false, 1920, 1088, 150, 8, 0),
                            Fixture(8, false, 1920, 1080, 150, 0, 0),
                            Fixture(8, false, 1920, 1088, 150, 6, 0),
                            Fixture(8, false, 1920, 1088, 120, 8, 0),
                            Fixture(8, false, 1920, 1088, 150, 8, 2),
                            main8(&full), main8(&bt709), main8(&zeroTime), main8(&badTicks),
                            main8(&badRate), main8(nullptr, &badRate)};
  for (const auto &fixture : denied) {
    HevcFraming fresh;
    const auto data = joined(fixture);
    assert(!fresh.convert(data.data(), data.size(), out.data(), out.size()).bytes);
    assert(!fresh.writeHvcC(config, sizeof config));
  }
}

static void geometryFraming()
{
  // The generalized framer at other admitted geometries, profiles and depths: the session's
  // shape, level and rate replace the former 1080p/30 constants.
  Bytes out(HevcFraming::MaxHvcc, 0xa5);
  const struct {
    uint32_t width, activeHeight, codedHeight, fps;
    unsigned bottomCrop;
    uint32_t profile;
  } cases[] = {
      {1280, 720, 736, 30, 16, HevcMain},     // 720p: coded 736, bottom crop 16
      {3840, 2160, 2176, 60, 16, HevcMain},   // 4K60: coded 2176
      {1920, 1080, 1088, 30, 8, HevcMainStill}, // MainStill is profile_idc 3
  };
  for (const auto &c : cases) {
    Geometry g;
    CHECK(g.configure(c.width, c.activeHeight, CodecEncodeHevc));
    const hevcfixture::Fixture f(8, false, c.width, c.codedHeight, 150, c.bottomCrop, 0,
                                 nullptr, nullptr, c.profile == HevcMainStill ? 3u : 1u);
    HevcFraming framing;
    framing.expect(c.profile, LevelHevc50, c.fps, g);
    Bytes annex;
    auto join = [&](const Bytes &nal, bool longPrefix = true) {
      if (longPrefix) annex.push_back(0);
      const uint8_t pre[3] = {0, 0, 1};
      annex.insert(annex.end(), pre, pre + 3);
      annex.insert(annex.end(), nal.begin(), nal.end());
    };
    join(f.vps);
    join(f.sps, false);
    join(f.pps);
    join(f.slice());
    const auto r = framing.convert(annex.data(), annex.size(), out.data(), out.size());
    CHECK(r.sync && r.bytes);
    uint8_t config[HevcFraming::MaxHvcC];
    const auto n = framing.writeHvcC(config, sizeof config);
    CHECK(n == uint32_t(f.hvcc.size()) && !memcmp(config, f.hvcc.data(), n));
    // A different session shape refuses this stream.
    Geometry other;
    CHECK(other.configure(c.width == 1280 ? 1920u : 1280u, c.width == 1280 ? 1080u : 720u, CodecEncodeHevc));
    HevcFraming wrong;
    wrong.expect(HevcMain, LevelHevc50, c.fps, other);
    CHECK(!wrong.convert(annex.data(), annex.size(), out.data(), out.size()).bytes);
  }
  // 4K at 30 fps with a 60 fps VUI is refused; 4K at 60 with a 60 VUI is not (rate is the session's).
  {
    Geometry g4k;
    CHECK(g4k.configure(3840, 2160, CodecEncodeHevc));
    const hevcfixture::Vui rate60{.units = 1, .scale = 60, .ticks = 1};
    const hevcfixture::Fixture f60(8, false, 3840, 2176, 150, 16, 0, nullptr, &rate60);
    HevcFraming framing60;
    framing60.expect(HevcMain, LevelHevc50, 60, g4k);
    Bytes annex;
    auto join = [&](const Bytes &nal, bool longPrefix = true) {
      if (longPrefix) annex.push_back(0);
      const uint8_t pre[3] = {0, 0, 1};
      annex.insert(annex.end(), pre, pre + 3);
      annex.insert(annex.end(), nal.begin(), nal.end());
    };
    join(f60.vps);
    join(f60.sps, false);
    join(f60.pps);
    join(f60.slice());
    CHECK(framing60.convert(annex.data(), annex.size(), out.data(), out.size()).sync);
    HevcFraming framing30;
    framing30.expect(HevcMain, LevelHevc50, 30, g4k);
    CHECK(!framing30.convert(annex.data(), annex.size(), out.data(), out.size()).bytes);
  }
}

int main()
{
  hardware();
  framing();
  geometryFraming();
  puts("enc_hevc_host: Main8 Iris sizing and HFI, bounded Annex B, hvcC and format rejection PASS");
}
