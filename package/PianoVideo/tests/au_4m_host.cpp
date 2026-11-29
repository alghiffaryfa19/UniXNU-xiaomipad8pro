// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// G16 (AVC-4K.md section 1.7): piano-video-au-4m raises the one-access-unit bound from 1 MiB to 4 MiB; the default 0 keeps
// today's narrow path exactly. c++ -std=c++20 -O2 -Wall -Wextra -Werror -I ../vt au_4m_host.cpp -o /tmp/au_4m_host && /tmp/au_4m_host
#include "PianoVideoVTContract.h"
#include "AvcFixture.h"
#include "HEVCFixture.h"
#include <cstdio>
#include <cstring>
#include <vector>
using namespace pianovideo;
using namespace vtwire;
using Bytes = std::vector<uint8_t>;
static int checks, failures;
#define CHECK(x) do { if(!(x)){std::printf("FAIL line %d: %s\n",__LINE__,#x); ++failures;} else ++checks; } while(0)
extern "C" volatile uint32_t piano_video_au_4m = 0;   // the host stand-in for vt/PianoVideoVTHost.cpp's definition

static_assert(vtcontract::kMaxAuBytes == 1048576 && avc::MaxAu == vtcontract::kMaxAuBytes && hevc::MaxAu == vtcontract::kMaxAuBytes &&
              vtcontract::kMaxAuBytesWide == 4194304 && avc::kAuWide == 4194304 && hevc::kAuWide == 4194304);

// dfrm message carrying one sample, as in main8_4k_contract_host.cpp (header + para/sbuf with nsmp/ssiz/stia/sdat).
static size_t appendAtom(Bytes &out, uint32_t type, uint32_t size) {
  const auto at = out.size();
  out.resize(at + 8 + size);
  put32(out.data() + at, 8 + size);
  put32(out.data() + at + 4, type);
  return at + 8;
}

static Bytes frameMessage(const Bytes &sample) {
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

// The NAL size grows one byte per payload byte (0x80 never needs emulation prevention), so the small probe gives the offset.
static unsigned payloadFor(unsigned target, size_t headBytes) {
  return unsigned(target - headBytes);
}

static void avcCase() {
  const avcfixture::Stream stream(1920, 1080, 42);
  codec::Config cfg;
  CHECK(codec::parseAvc(stream.avcc.data(), uint32_t(stream.avcc.size()), cfg));
  const Bytes idr = stream.idr(0, 1400000);
  const Bytes au = avcfixture::lengthPrefixed({stream.sps, stream.pps, idr});
  CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
  codec::Picture picture;
  CHECK(!codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture));   // today's 1 MiB bound refuses the realistic IDR
  CHECK(codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture, vtcontract::kMaxAuBytesWide) && picture.idr);
  Bytes wide(vtcontract::kMaxAuBytesWide, 0xa5);
  const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true);
  CHECK(bytes == cfg.parameterBytes() + au.size());
  CHECK(avc::normalized(wide.data(), bytes, cfg.avc, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(!avc::normalized(wide.data(), bytes, cfg.avc));   // the narrow default refuses the same normalized AU
  Bytes narrow(vtcontract::kMaxAuBytes, 0xa5);
  CHECK(codec::normalize(au.data(), uint32_t(au.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);   // today's refusal
  // Exactly 4 MiB + 1 is refused with both caps, in the walk and in the normalize.
  const Bytes probe = stream.idr(0, 0);
  const Bytes over = avcfixture::lengthPrefixed({stream.sps, stream.pps,
      stream.idr(0, payloadFor(vtcontract::kMaxAuBytesWide + 1, 4 + stream.sps.size() + 4 + stream.pps.size() + 4 + probe.size()))});
  CHECK(over.size() == vtcontract::kMaxAuBytesWide + 1);
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg));
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true) == 0);
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);
  // The wire path: the message bound is 4 MiB either way, so the larger message arrives whole; the sample bound gates it.
  const Bytes message = frameMessage(au);
  CHECK(vtcontract::message(message.data(), uint32_t(message.size())));
  piano_video_au_4m = 1;
  CHECK(vtcontract::message(message.data(), uint32_t(message.size())));   // the message bound does not move with the switch
  piano_video_au_4m = 0;
  vtcontract::InputReport report;
  CHECK(!vtcontract::inputRequest(message.data(), uint32_t(message.size()), report, &cfg));
  CHECK(!strcmp(report.decision, "sample-not-qualified") && !report.transportReject);
  CHECK(vtcontract::inputRequest(message.data(), uint32_t(message.size()), report, &cfg, nullptr, vtcontract::kMaxAuBytesWide) &&
        report.bytes == uint32_t(au.size()) && report.picture.idr);
  const Bytes overMessage = frameMessage(over);
  CHECK(!vtcontract::message(overMessage.data(), uint32_t(overMessage.size())));   // the message itself is above 4 MiB
  CHECK(!vtcontract::inputRequest(overMessage.data(), uint32_t(overMessage.size()), report, &cfg));
  CHECK(!vtcontract::inputRequest(overMessage.data(), uint32_t(overMessage.size()), report, &cfg, nullptr, vtcontract::kMaxAuBytesWide));
  // The no-config wire form (the sample contract) threads the same bound through sample/normalize/normalizedAu.
  const Bytes wire = avcfixture::lengthPrefixed({stream.idr(0, 1400000)});
  CHECK(!vtcontract::sample(wire.data(), uint32_t(wire.size())));   // today's 1 MiB sample bound
  CHECK(vtcontract::sample(wire.data(), uint32_t(wire.size()), vtcontract::kMaxAuBytesWide));
  CHECK(vtcontract::normalize(wire.data(), uint32_t(wire.size()), wide.data(), vtcontract::kMaxAuBytesWide) ==
        wire.size() + vtcontract::kParameterBytes);
  CHECK(vtcontract::normalize(wire.data(), uint32_t(wire.size()), narrow.data(), vtcontract::kMaxAuBytes) == 0);
  const uint32_t wireBytes = uint32_t(wire.size()) + vtcontract::kParameterBytes;
  CHECK(vtcontract::normalizedAu(wide.data(), wireBytes, vtcontract::kMaxAuBytesWide));
  CHECK(!vtcontract::normalizedAu(wide.data(), wireBytes));   // the narrow default still refuses the same bytes
}

static void hevcCase() {
  const hevcfixture::Fixture fixture(8, true, 1920, 1080, 120);
  codec::Config cfg;
  CHECK(codec::parseHevc(fixture.hvcc.data(), uint32_t(fixture.hvcc.size()), cfg));
  const Bytes idr = fixture.slice(20, 2, 0, 0, 1400000);
  Bytes au;
  for (const auto &nal : {fixture.vps, fixture.sps, fixture.pps, idr}) hevcfixture::append(au, nal);
  CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
  codec::Picture picture;
  CHECK(!codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture));
  CHECK(codec::accessUnit(au.data(), uint32_t(au.size()), cfg, &picture, vtcontract::kMaxAuBytesWide) && picture.idr);
  Bytes wide(vtcontract::kMaxAuBytesWide, 0xa5);
  const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true);
  CHECK(bytes == cfg.parameterBytes() + au.size());
  CHECK(hevc::normalized(wide.data(), bytes, cfg.hevc, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(!hevc::normalized(wide.data(), bytes, cfg.hevc));
  Bytes narrow(vtcontract::kMaxAuBytes, 0xa5);
  CHECK(codec::normalize(au.data(), uint32_t(au.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);
  const Bytes probe = fixture.slice(20, 2, 0, 0, 0);
  Bytes over;
  for (const auto &nal : {fixture.vps, fixture.sps, fixture.pps}) hevcfixture::append(over, nal);
  hevcfixture::append(over, fixture.slice(20, 2, 0, 0,
      payloadFor(vtcontract::kMaxAuBytesWide + 1, 4 + fixture.vps.size() + 4 + fixture.sps.size() + 4 + fixture.pps.size() + 4 + probe.size())));
  CHECK(over.size() == vtcontract::kMaxAuBytesWide + 1);
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg));
  CHECK(!codec::accessUnit(over.data(), uint32_t(over.size()), cfg, nullptr, vtcontract::kMaxAuBytesWide));
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), wide.data(), vtcontract::kMaxAuBytesWide, cfg, true) == 0);
  CHECK(codec::normalize(over.data(), uint32_t(over.size()), narrow.data(), vtcontract::kMaxAuBytes, cfg, true) == 0);
}

// The kernel's native submit path, end to end: the VT host's staging walk (contract::normalize with the cap, which
// prepends the parameter sets) feeding piano_video_native_submit's admission sequence (nativeAdmitted, then the
// normalized walk). The c14t 4K boot ran with piano-video-au-4m=1, but the submit's walk kept the narrow default, so
// the 1394590 B IDR that staging had accepted died at stage 70 (-22) and every later frame fell over with the session
// dead. This is not only the parser: the same bytes the kernel submits are re-walked the way the kernel walks them.
static void submitGate() {
  piano_video_au_4m = 1;   // the arg on, as the c14t boots ran
  CHECK(vtcontract::auCapBytes() == vtcontract::kMaxAuBytesWide);
  {
    const avcfixture::Stream stream(3840, 2160, 51);   // avc4k30-l51, the c14t stream's shape
    codec::Config cfg;
    CHECK(codec::parseAvc(stream.avcc.data(), uint32_t(stream.avcc.size()), cfg, true));   // the wide envelope parses 4K
    const Bytes idr = stream.idr(0, 1400000);
    const Bytes au = avcfixture::lengthPrefixed({stream.sps, stream.pps, idr});
    CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
    CHECK(codec::nativeAdmitted(cfg, true));   // the 4K wide admission the submit gate requires first
    Bytes staging(vtcontract::kMaxAuBytesWide, 0xa5);
    const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), staging.data(),
                                            vtcontract::auCapBytes(), cfg, true);   // the staging walk, cap in force
    CHECK(bytes == cfg.parameterBytes() + au.size());
    codec::Picture picture;
    CHECK(!codec::normalized(staging.data(), bytes, cfg, &picture));   // the c14t walk (narrow default): stage 70 -22
    CHECK(codec::normalized(staging.data(), bytes, cfg, &picture, vtcontract::auCapBytes()) && picture.idr);
  }
  {
    const hevcfixture::Fixture fixture(8, true, 1920, 1080, 120);
    codec::Config cfg;
    CHECK(codec::parseHevc(fixture.hvcc.data(), uint32_t(fixture.hvcc.size()), cfg));
    const Bytes idr = fixture.slice(20, 2, 0, 0, 1400000);
    Bytes au;
    for (const auto &nal : {fixture.vps, fixture.sps, fixture.pps, idr}) hevcfixture::append(au, nal);
    CHECK(au.size() > vtcontract::kMaxAuBytes && au.size() < vtcontract::kMaxAuBytesWide);
    CHECK(codec::nativeAdmitted(cfg, true));
    Bytes staging(vtcontract::kMaxAuBytesWide, 0xa5);
    const uint32_t bytes = codec::normalize(au.data(), uint32_t(au.size()), staging.data(),
                                            vtcontract::auCapBytes(), cfg, true);
    CHECK(bytes == cfg.parameterBytes() + au.size());
    codec::Picture picture;
    CHECK(!codec::normalized(staging.data(), bytes, cfg, &picture));
    CHECK(codec::normalized(staging.data(), bytes, cfg, &picture, vtcontract::auCapBytes()) && picture.idr);
  }
  piano_video_au_4m = 0;
  CHECK(vtcontract::auCapBytes() == vtcontract::kMaxAuBytes);
}

int main() {
  CHECK(piano_video_au_4m == 0 && vtcontract::auCapBytes() == vtcontract::kMaxAuBytes);   // the default is today's path
  piano_video_au_4m = 1;
  CHECK(vtcontract::auCapBytes() == vtcontract::kMaxAuBytesWide);
  piano_video_au_4m = 0;
  avcCase();
  hevcCase();
  submitGate();
  if (failures) { std::printf("PianoVideo G16 au-4m host FAIL (%d failures)\n", failures); return 1; }
  std::printf("PianoVideo G16 au-4m host PASS (%d checks)\n", checks);
  return 0;
}
