// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Host admission only: synthetic syntax is not a firmware decode fixture.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror hevc_host.cpp -o /tmp/hevc_host && /tmp/hevc_host
#include "../vt/PianoVideoCodec.h"
#include <algorithm>
#include <assert.h>
#include <fstream>
#include <iostream>
#include <iterator>
#include <vector>
#include "HEVCFixture.h"
using namespace hevcfixture;
namespace h = pianovideo::hevc;
namespace c = pianovideo::codec;
static Bytes readFile(const char *path) { std::ifstream in(path, std::ios::binary); assert(in); return Bytes(std::istreambuf_iterator<char>(in), {}); }
static Bytes withArray(Bytes hvcc, uint8_t header, const Bytes &nal) {
  ++hvcc[22];
  appendConfigArray(hvcc, header, nal);
  return hvcc;
}
static void sameConfig(const c::Config &cfg, const c::Config &control) {
  assert(cfg.same(control) && cfg.parameterBytes() == control.parameterBytes());
  assert(cfg.depth == control.depth && cfg.hevc.s.pt.same(control.hevc.s.pt));
  assert(cfg.s.width == control.s.width && cfg.s.height == control.s.height &&
         cfg.s.codedWidth == control.s.codedWidth && cfg.s.codedHeight == control.s.codedHeight &&
         cfg.s.color == control.s.color && cfg.s.maxDpb == control.s.maxDpb && cfg.s.maxReorder == control.s.maxReorder);
}
static void configSeiUnit() {
  const Fixture f(8, true, 3840, 2160, 153);
  const Bytes sei = encoderInfoSei();
  assert(sei.size() == 2324); // The measured UHD x265 NAL and RBSP payload lengths.
  const Bytes hvcc = withArray(f.hvcc, 0x27, sei);
  c::Config control, cfg;
  assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), control));
  const auto accept = [&](const Bytes &bytes) {
    assert(c::parseHevc(bytes.data(), bytes.size(), cfg));
    sameConfig(cfg, control);
  };
  const auto reject = [&](const Bytes &bytes) {
    cfg = control;
    assert(!c::parseHevc(bytes.data(), bytes.size(), cfg) && !cfg.valid());
  };
  const auto rejectSei = [&](const Bytes &nal) { reject(withArray(f.hvcc, 0x27, nal)); };
  accept(hvcc);
  assert(cfg.s.width == 3840 && cfg.s.height == 2160 && cfg.s.level == 153);
  for (const auto &nal : {f.slice(20), f.slice(1, 0)}) {
    Bytes au;
    append(au, nal);
    for (bool prepend : {false, true}) {
      const uint32_t size = au.size() + (prepend ? control.parameterBytes() : 0);
      Bytes expected(size), output(size + 16, 0xa5);
      assert(c::normalize(au.data(), au.size(), expected.data(), size, control, prepend) == size);
      assert(!c::normalize(au.data(), au.size(), output.data(), size - 1, cfg, prepend));
      assert(c::normalize(au.data(), au.size(), output.data(), size, cfg, prepend) == size);
      assert(std::equal(expected.begin(), expected.end(), output.begin()));
      assert(c::normalized(output.data(), size, cfg));
      assert(std::all_of(output.begin() + size, output.end(), [](uint8_t byte) { return byte == 0xa5; }));
    }
  }
  const Bytes nals[] = {f.vps, f.sps, f.pps, sei};
  const uint8_t headers[] = {0xa0, 0xa1, 0xa2, 0x27};
  unsigned order[] = {0, 1, 2, 3};
  do {
    Bytes reordered(hvcc.begin(), hvcc.begin() + 23);
    for (unsigned index : order) appendConfigArray(reordered, headers[index], nals[index]);
    accept(reordered);
  } while (std::next_permutation(order, order + 4));
  accept(withArray(f.hvcc, 0xa7, encoderInfoSei(2309)));

  for (unsigned size = 0; size < hvcc.size(); ++size) reject(Bytes(hvcc.begin(), hvcc.begin() + size));
  for (uint8_t count : {0, 2, 3, 5, 255}) {
    Bytes bad = hvcc; bad[22] = count; reject(bad);
  }
  reject(withArray(hvcc, 0x27, sei));
  for (unsigned index = 0; index < 3; ++index) {
    reject(withArray(f.hvcc, headers[index], nals[index]));
    Bytes missing(hvcc.begin(), hvcc.begin() + 23);
    for (unsigned j = 0; j < 4; ++j) if (j != index) appendConfigArray(missing, headers[j], nals[j]);
    reject(withArray(missing, 0x27, sei)); // Two SEI arrays in a four-array record.
    missing[22] = 3;
    reject(missing);
  }
  reject(withArray(f.hvcc, 35, {70, 1, 0x10}));
  Bytes suffix = sei; suffix[0] = 80;
  reject(withArray(f.hvcc, 40, suffix));
  rejectSei(suffix); // Array/NAL type mismatch.
  reject(withArray(f.hvcc, 0x67, sei));
  Bytes twoNals = hvcc;
  twoNals[f.hvcc.size() + 2] = 2;
  twoNals.insert(twoNals.end(), {uint8_t(sei.size() >> 8), uint8_t(sei.size())});
  twoNals.insert(twoNals.end(), sei.begin(), sei.end());
  reject(twoNals);
  rejectSei({});
  rejectSei({78, 1});
  for (const auto &header : {Bytes{0xcf, 1}, Bytes{79, 1}, Bytes{78, 9}, Bytes{78, 0}, Bytes{78, 2}}) {
    Bytes bad = sei; std::copy(header.begin(), header.end(), bad.begin()); rejectSei(bad);
  }

  const Bytes uuidOnly = encoderInfoSei(16);
  accept(withArray(f.hvcc, 0x27, uuidOnly));
  for (uint8_t type : {4, 6, 137, 144}) {
    Bytes bad = uuidOnly; bad[2] = type; rejectSei(bad);
  }
  for (uint8_t size : {15, 17, 255}) {
    Bytes bad = uuidOnly; bad[3] = size; rejectSei(bad);
  }
  rejectSei({78, 1, 255});
  rejectSei({78, 1, 5, 255, 255});
  Bytes bad = uuidOnly; bad[4] ^= 1; rejectSei(bad);
  bad = uuidOnly; bad.pop_back(); rejectSei(bad);
  bad = uuidOnly; bad.back() = 0x81; rejectSei(bad);
  bad = uuidOnly; bad.push_back(0x80); rejectSei(bad);
  bad = uuidOnly; bad.insert(bad.end() - 1, {144, 4, 0x01, 0xf4, 0, 0x64}); rejectSei(bad);
  bad = hvcc; bad.push_back(0); reject(bad);

  Bytes escaped = uuidOnly;
  escaped[3] += 3;
  escaped.insert(escaped.end() - 1, {0, 0, 3, 0});
  accept(withArray(f.hvcc, 0x27, escaped));
  bad = escaped; bad.erase(bad.end() - 3); rejectSei(bad);
  bad = escaped; bad[bad.size() - 2] = 4; rejectSei(bad);
  bad = escaped; bad.resize(bad.size() - 2); rejectSei(bad);

  const Bytes maxSei = encoderInfoSei(2546), oversizedSei = encoderInfoSei(2547);
  assert(maxSei.size() == 2560 && oversizedSei.size() == 2561);
  accept(withArray(f.hvcc, 0x27, maxSei));
  rejectSei(oversizedSei);
  const Fixture scaled(8, true, 3840, 2160, 153, 0, 2, nullptr, nullptr, 0, true);
  const unsigned payloadAtRecordCap = 3110 - scaled.hvcc.size() - 5 - (sei.size() - 2310);
  const Bytes maxRecord = withArray(scaled.hvcc, 0x27, encoderInfoSei(payloadAtRecordCap));
  const Bytes oversizedRecord = withArray(scaled.hvcc, 0x27, encoderInfoSei(payloadAtRecordCap + 1));
  assert(maxRecord.size() == 3110 && oversizedRecord.size() == 3111);
  assert(c::parseHevc(maxRecord.data(), maxRecord.size(), cfg));
  reject(oversizedRecord);

  Bytes mutated = hvcc;
  for (size_t bit = f.hvcc.size() * 8; bit < hvcc.size() * 8; ++bit) {
    mutated[bit / 8] ^= 1u << (bit & 7);
    if (c::parseHevc(mutated.data(), mutated.size(), cfg)) sameConfig(cfg, control);
    else assert(!cfg.valid());
    mutated[bit / 8] ^= 1u << (bit & 7);
  }
  std::cout << "HEVC_CONFIG_SEI_PASS permutations=24 record_cap=3110 sei_cap=2560 byte_identical=1\n";
}
static void unit() {
  configSeiUnit();
  for (unsigned depth : {8u, 10u}) for (bool wave : {false, true}) {
    Fixture f(depth, wave); c::Config cfg; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
    assert(cfg.valid() && cfg.isHevc() && cfg.depth == depth && cfg.s.width == 1920 && cfg.s.height == 1080 && cfg.s.maxDpb == 6 && cfg.s.maxReorder == 2);
    assert(cfg.hfiProfile() == (depth == 10 ? 2u : 0u) && cfg.hfiLevel() == 5 && !cfg.hfiTier());
    assert(cfg.pixelFormat() == (depth == 10 ? 0x78343230u : 0x34323076u) && cfg.format() == 0x68766331u);
    c::Config same; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), same) && cfg.same(same));
    Bytes temporalVps = f.vps, temporalSps = f.sps, temporalPps = f.pps;
    temporalVps[1] = temporalSps[1] = temporalPps[1] = 2;
    h::Vps v; h::Sps s; h::Pps p;
    assert(!h::vps(temporalVps.data(), temporalVps.size(), v));
    assert(!h::sps(temporalSps.data(), temporalSps.size(), cfg.hevc.v, s));
    assert(!h::pps(temporalPps.data(), temporalPps.size(), cfg.hevc.s, p));
    for (unsigned size = 0; size < f.hvcc.size(); ++size) { c::Config bad; assert(!c::parseHevc(f.hvcc.data(), size, bad) && !bad.valid()); }
    for (unsigned at : {0u, 13u, 15u, 16u, 17u, 18u, 21u, 22u, 23u}) {
      Bytes bad = f.hvcc; bad[at] ^= at == 23 ? 0x40 : at == 21 ? 1 : 0x80; c::Config out; assert(!c::parseHevc(bad.data(), bad.size(), out));
    }
    for (unsigned kind : {0u, 1u, 2u}) {
      Bytes au; append(au, f.slice(kind == 2 ? 19 : 1, kind)); c::Picture picture;
      assert(c::accessUnit(au.data(), au.size(), cfg, &picture) && picture.idr == (kind == 2));
      Bytes normalized(h::MaxAu); const uint32_t size = c::normalize(au.data(), au.size(), normalized.data(), normalized.size(), cfg, true);
      assert(size == au.size() + cfg.parameterBytes() && c::normalized(normalized.data(), size, cfg));
      assert(!c::normalize(au.data(), au.size(), normalized.data(), size - 1, cfg, true));
      Bytes bad = au; bad[4] |= 0x80; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[5] = 0; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[5] |= 8; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[5] = 2; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[6] &= 0x7f; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; append(bad, f.slice()); assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad[3] = 255; assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; bad.push_back(0); assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad = au; append(bad, Bytes{80, 1, 0x80}); assert(c::accessUnit(bad.data(), bad.size(), cfg)); // suffix SEI
      bad = au; append(bad, f.sps); assert(!c::accessUnit(bad.data(), bad.size(), cfg));
      bad.clear(); append(bad, Bytes{78, 1, 5, 1, 0, 0x80}); bad.insert(bad.end(), au.begin(), au.end()); assert(c::accessUnit(bad.data(), bad.size(), cfg)); // opaque prefix SEI
      bad = au; append(bad, Bytes{80, 1, 5, 10, 0, 0x80}); assert(!c::accessUnit(bad.data(), bad.size(), cfg));
    }
  }
  for (auto size : {std::pair<unsigned, unsigned>{3848, 2160}, {3840, 2184}, {3840, 2176}, {1920, 1081}}) {
    Fixture f(10, true, size.first, size.second); c::Config cfg; assert(!c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
  }
  Fixture f; c::Config cfg; assert(c::parseHevc(f.hvcc.data(), f.hvcc.size(), cfg));
  for (unsigned payload : {0u, 1u, 2u}) {
    Bytes au; append(au, f.slice(19, 2, 0, 1, payload));
    assert(c::accessUnit(au.data(), au.size(), cfg) == (payload == 2));
  }
  Bytes enormous; append(enormous, f.slice(19, 2, 0, UINT32_MAX, 2));
  assert(!c::accessUnit(enormous.data(), enormous.size(), cfg));
  Bytes excessive(h::MaxAu + 1); assert(!c::accessUnit(excessive.data(), excessive.size(), cfg));
  Bytes many;
  for (unsigned i = 0; i < 64; ++i) append(many, Bytes{78, 1, 5, 1, 0, 0x80});
  append(many, f.slice()); assert(!c::accessUnit(many.data(), many.size(), cfg));
  // Mutations cover every bit of independently constructed parameter/slice
  // syntax. Accepted variants must still satisfy the allocation and complete
  // normalization contract; ASan/UBSan watch every rejected parse as well.
  for (size_t bit = 0; bit < f.hvcc.size() * 8; ++bit) {
    Bytes bytes = f.hvcc; bytes[bit / 8] ^= 1u << (bit & 7); c::Config candidate;
    if (c::parseHevc(bytes.data(), bytes.size(), candidate)) {
      assert(candidate.valid() && (candidate.depth == 8 || candidate.depth == 10));
      assert(candidate.s.width <= 3840 && candidate.s.height <= 2160 && candidate.s.codedHeight <= 2176 && candidate.s.maxDpb <= h::MaxDpb);
    } else assert(!candidate.valid());
  }
  Bytes original; append(original, f.slice(1, 0));
  for (size_t bit = 0; bit < original.size() * 8; ++bit) {
    Bytes bytes = original; bytes[bit / 8] ^= 1u << (bit & 7);
    Bytes output(bytes.size() + cfg.parameterBytes() + 16, 0xa5); const uint32_t cap = output.size() - 16;
    const bool valid = c::accessUnit(bytes.data(), bytes.size(), cfg);
    const uint32_t written = c::normalize(bytes.data(), bytes.size(), output.data(), cap, cfg, true);
    assert(bool(written) == valid); if (valid) assert(c::normalized(output.data(), written, cfg));
    for (size_t i = cap; i < output.size(); ++i) assert(output[i] == 0xa5);
  }
  const uint8_t illegal[][7] = {{2,1,0,0,0,0x80,0x80},{2,1,0,0,1,0x80,0x80},{2,1,0,0,3,4,0x80},{2,1,0,0,3,0x80,0x80}};
  for (const auto &nal : illegal) assert(!h::ebsp(nal, sizeof(nal)));
  const uint8_t valid[] = {2,1,0,0,3,0,0x80}; assert(h::ebsp(valid, sizeof(valid)));
  const uint8_t overflow[] = {0,0,3,0,0,3,0,0,3,0}; h::Bits bits{overflow, sizeof(overflow)}; bits.ue(); assert(!bits.good);
  assert(h::level(183) == 11 && h::level(186) == UINT32_MAX);
  std::cout << "HEVC_UNIT_PASS main8=1 main10=1 WPP_B_RPS=1 malformed_rejected=1 config_bytes=" << sizeof(c::Config) << "\n";
}
static void corpus(const char *configPath, const char *samplesPath) {
  const Bytes hvcc = readFile(configPath), samples = readFile(samplesPath); c::Config cfg;
  assert(c::parseHevc(hvcc.data(), hvcc.size(), cfg));
  c::Config control;
  Bytes controlOut;
  if (hvcc[22] == 4) {
    Bytes threeArrays(hvcc.begin(), hvcc.begin() + 23);
    threeArrays[22] = 3;
    for (size_t at = 23; at < hvcc.size();) {
      const size_t end = at + 5 + (uint32_t(hvcc[at + 3]) << 8) + hvcc[at + 4];
      if ((hvcc[at] & 63) != 39) threeArrays.insert(threeArrays.end(), hvcc.begin() + at, hvcc.begin() + end);
      at = end;
    }
    assert(c::parseHevc(threeArrays.data(), threeArrays.size(), control));
    sameConfig(cfg, control);
    controlOut.resize(h::MaxAu);
  }
  Bytes out(h::MaxAu); uint32_t count = 0, idrs = 0, maxAu = 0, tids = 0, types = 0; size_t at = 0;
  while (at < samples.size()) {
    assert(samples.size() - at >= 4); const uint32_t size = uint32_t(samples[at]) << 24 | uint32_t(samples[at + 1]) << 16 | uint32_t(samples[at + 2]) << 8 | samples[at + 3]; at += 4;
    assert(size <= samples.size() - at); c::Picture p;
    if (!c::accessUnit(samples.data() + at, size, cfg, &p)) { std::cerr << "rejected AU " << count << " bytes=" << size << "\n"; std::abort(); }
    const uint32_t written = c::normalize(samples.data() + at, size, out.data(), out.size(), cfg, true);
    assert(written == size + cfg.parameterBytes() && c::normalized(out.data(), written, cfg));
    if (control.valid()) {
      assert(c::normalize(samples.data() + at, size, controlOut.data(), controlOut.size(), control, true) == written);
      assert(!memcmp(out.data(), controlOut.data(), written));
    }
    const uint32_t without = c::normalize(samples.data() + at, size, out.data(), out.size(), cfg, false);
    assert(without == size && c::normalized(out.data(), without, cfg));
    if (control.valid()) {
      assert(c::normalize(samples.data() + at, size, controlOut.data(), controlOut.size(), control, false) == without);
      assert(!memcmp(out.data(), controlOut.data(), without));
    }
    size_t source = at; uint32_t dest = 0;
    while (source < at + size) {
      const uint32_t length = uint32_t(samples[source]) << 24 | uint32_t(samples[source + 1]) << 16 | uint32_t(samples[source + 2]) << 8 | samples[source + 3]; source += 4;
      assert(!out[dest] && !out[dest + 1] && !out[dest + 2] && out[dest + 3] == 1 && !memcmp(samples.data() + source, out.data() + dest + 4, length));
      source += length; dest += length + 4;
    }
    if (!count) assert(p.idr); ++count; if (p.idr) ++idrs; tids |= 1u << p.temporalId; types |= 1u << p.nalType;
    if (size > maxAu) maxAu = size; at += size;
  }
  std::cout << "HEVC_CORPUS_PASS samples=" << count << " idrs=" << idrs << " max_au=" << maxAu << " temporal_mask=" << tids << " nal_mask=" << types
    << " width=" << cfg.s.width << " height=" << cfg.s.height << " depth=" << cfg.depth << " profile=" << cfg.s.profile << " level=" << cfg.s.level
    << " tier=" << cfg.hfiTier() << " RPS=" << cfg.hevc.s.numRps << " WPP=" << cfg.hevc.p.wpp << " dpb=" << cfg.s.maxDpb << " reorder=" << cfg.s.maxReorder
    << " hvcc_arrays=" << unsigned(hvcc[22]) << " byte_identical_control_samples=" << (control.valid() ? count : 0) << "\n";
}
int main(int argc, char **argv) { unit(); if (argc == 3) corpus(argv[1], argv[2]); else assert(argc == 1); }
