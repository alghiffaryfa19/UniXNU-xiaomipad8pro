// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Scripted Iris decoder firmware shared by the V4 protocol tests (session_host.cpp) and the IRIS-wake tests
// (irq_host.cpp), as VideoEncodePeer.h is by the encoder tests. The including test supplies CHECK so peer failures
// use its harness. deferFbd holds the FBD replies and schedules them through IrqModel's completion instead.
#pragma once
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>
#include <CommonCrypto/CommonDigest.h>
#include "../VideoSession.h"
#include "../VideoArena.h"
#include "../VideoNativeState.h"
#include "../vt/PianoVideoVTContract.h"
#include "IrqModel.h"
using namespace pianovideo;
using namespace pianovideo::session;

struct TestHw : IrqModel<TestHw> {
  uint64_t clock = 0;
  unsigned sleepSpins = 0;   // sleepMs poll steps (K11 #32's audited metric; the wake path never calls it)
  unsigned cacheTransfers = 0;
  std::string log;
  // The firmware's completion runs off its own schedule whenever time passes, independent of the interrupt path.
  void runDue()
  {
    if (fireWork && clock >= fireAtUs) {
      const auto work = fireWork;
      auto *context = fireContext;
      disarmFire();
      work(context);
    }
  }
  void sleepMs(unsigned n)
  {
    clock += uint64_t(n) * 1000;
    ++sleepSpins;
    runDue();
  }
  uint64_t nowUs() { return clock; }
  void barrier() {}
  void cleanToPoc(const void *, uint64_t) { ++cacheTransfers; }
  void stage(int, const char *) {}
  void note(const char *fmt, ...)
  {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    log += "PianoVideo: ";
    log += b;
    log += '\n';
    if (std::getenv("VIDEO_SESSION_ECHO")) std::printf("PianoVideo: %s\n", b);
  }
  void hashActive(const volatile uint8_t *base, char hash[65])
  {
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    activeRows(base, [&](const uint8_t *p, unsigned n) { CC_SHA256_Update(&ctx, p, n); });
    uint8_t h[32];
    CC_SHA256_Final(h, &ctx);
    hexDigest(h, hash);
  }
};
struct TestOps {
  bool fault = false, watchdog = false;
  uint32_t rd(uint64_t pa) { return pa == kIris + kWrapperIntrStatus ? (watchdog ? 8 : 0) : (fault && (pa & 4095) == vsmmu::kFsr ? 2 : 0); }
};
struct Peer {
  TestHw hw;
  TestOps ops;
  vsmmu::Plan plan;
  hfi::Mem mem;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
  struct {
    volatile uint8_t *arena = nullptr;
    bool mixedArena = false;
  } dma;
  struct {
    uint32_t fsr = 0;
  } rep;
  unsigned watchdogSamples = 0, watchdogSeen = 0, rxEvents = 0;
  unsigned n = 4, inputCount = 0, dpbs = 0, partial = 0, releaseCount = 0, stops = 0, closes = 0, hostErrors = 0;
  uint32_t activeSid = 0;
  uint64_t expectedToken = kTimestamp;
  std::vector<uint8_t> expectedInput = std::vector<uint8_t>(kAccessUnit, kAccessUnit + sizeof kAccessUnit);
  bool dropPsc = false, badPixels = false, badPsc = false, badRelease = false, dropClose = false, dropStop = false, dropLast = false,
       dropDrainAck = false;
  bool wrongTimestamp = false, wrongIova = false, corrupt = false, sessionError = false, readonly = false, late = false,
       systemError = false;
  bool opened = false, input = false, raw = false, resumed = false;
  bool hevc = false, everyRaw = false;   // everyRaw: an FBD for each queued RAW (direct output queues one at a time)
  bool vp9 = false;
  bool av1 = false, drc = false;   // drc marks Resume after a midstream SETTINGS_CHANGE
  bool deferFbd = false;   // hold the FBD replies for IrqModel's scheduled completion (K11 #32)
  uint32_t depth = 8, firmwareMinimum = 4, hevcPicture = 1;
  uint32_t vp9Level = 3, av1Level = 0, av1CropBottom = 16, filmGrain = 0, superBlock = 0, drcResumes = 0;
  HevcGeometry hg;
  Vp9Geometry vg;
  Av1Geometry ag;
  std::vector<uint32_t> partialSizes;
  std::vector<std::vector<uint32_t>> properties, subscriptions;
  std::vector<uint32_t> uc;
  std::vector<uint8_t> arena;
  std::vector<std::vector<uint32_t>> raws, pendingReleases;
  std::vector<std::vector<std::vector<uint32_t>>> deferredMessages;   // held FBD messages (deferFbd)
  std::vector<uint32_t> traceTypes, comvSizes, comvCounts, headers, packets;
  Peer() : uc(kUcBytes / 4), arena(kAvcArenaBytes, 0)
  {
    mem.uc = uc.data();
    dma.arena = arena.data();
    hfi::initQueues(mem);
    plan.bank = 3;
    plan.pages = 128;
  }
  static std::vector<uint32_t> packet(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const std::vector<uint32_t> &v = {})
  {
    std::vector<uint32_t> p = {uint32_t(32 + 4 * v.size()), type, flags, payload, port, 0xeeee, 0, 0};
    p.insert(p.end(), v.begin(), v.end());
    return p;
  }
  // One message now, or (deferFbd) held for the scheduled completion; the completion is armed once.
  void post(std::vector<std::vector<uint32_t>> packets, uint32_t sid = 0)
  {
    if (deferFbd) {
      deferredMessages.push_back(std::move(packets));
      hw.armFire(hw.clock + 3000, [](void *c) { static_cast<Peer *>(c)->deliverDeferred(); }, this);
      return;
    }
    reply(std::move(packets), sid);
  }
  void deliverDeferred()
  {
    while (!deferredMessages.empty()) {
      reply(std::move(deferredMessages.front()));
      deferredMessages.erase(deferredMessages.begin());
    }
  }
  void reply(std::vector<std::vector<uint32_t>> packets, uint32_t sid = 0)
  {
    std::vector<uint32_t> b = {32, sid ? sid : activeSid, 0xdddd, 0, 0, 0, 0, uint32_t(packets.size())};
    for (const auto &p : packets)
      b.insert(b.end(), p.begin(), p.end());
    b[0] = uint32_t(4 * b.size());
    CHECK(hfi::write(mem, hfi::kMsgq, b.data(), b[0], [] {}) == 0);
  }
  void packetTrace(const char *, unsigned, const uint32_t *, unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes, const char *)
  {
    // Exercise the real ring, including wrap. The peer consumes it before responding, like the firmware owner.
    CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
    uint32_t data[hfi::kBufferWords], size = 0;
    CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &size, [] {}) == 0);
    CHECK(size == bytes);
    CHECK(data[7] == 1 && data[0] == bytes);
    const uint32_t *p = data + 8;
    const uint32_t type = p[1], flags = p[2], port = p[4], payload = p[3];
    headers.push_back(data[2]);
    packets.push_back(p[5]);
    traceTypes.push_back(type);
    if (type == 0x01000003) {
      CHECK(!data[1] && port == 0 && flags == 3 && payload == 1 && p[8] != 0);
      activeSid = p[8];
      opened = true;
      return 0;
    }
    CHECK(opened && data[1] == activeSid);
    if (type == 0x01000005) {
      CHECK(flags == 3 && payload == 0);
      if (port == 1)
        input = true;
      else
        raw = true;
      return 0;
    }
    if (type == 0x01000008) {
      CHECK(port == 1 && flags == 3 && payload == 1 && p[8] == 0x0100000c);
      if (drc)
        ++drcResumes;
      else
        CHECK(releaseCount == (vp9 ? 2u : (hevc || av1) ? 4u : 5u));
      resumed = true;
      for (const auto &b : pendingReleases)
        reply({packet(0x01000009, 0, 1, 5, b)});
      pendingReleases.clear();
      return 0;
    }
    if (type == 0x03000193) {
      if (av1)
        CHECK(port == 1 && payload == 1 && !flags);
      comvCounts.push_back(p[8]);
    }
    if (type == 0x01000009) {
      CHECK(payload == 5 && p[0] == 96);
      std::vector<uint32_t> b(p + 8, p + 24);
      const uint32_t bt = b[0];
      CHECK((b[10] & 0x200) != 0 && b[3] == 0 && b[4] == 0 && b[6] == 0);
      CHECK(b[2] >= kArenaBase && uint64_t(b[2]) + b[5] <= kArenaBase + (hevc || vp9 || av1 ? kArenaBytes : 64*1024*1024));
      if (av1 && (bt == Comv || bt == Partial))
        CHECK(port == 1);
      if (b[10] & 1) {
        CHECK(flags == 3);
        ++releaseCount;
        b[10] = badRelease ? 0 : 1;
        reply({packet(0x01000009, 0, 1, 5, b)});
        return 0;
      }
      CHECK(flags == 1);
      if (bt == 10) {
        if (av1)
          CHECK(comvCounts.size() == comvSizes.size() + 1);
        comvSizes.push_back(b[5]);
      }
      if (bt == 5) {
        if (av1)
          partialSizes.push_back(b[5]);
        else
          CHECK(b[5] == 196608);
        ++partial;
      }
      if (bt == 6) {
        CHECK(raw && resumed && b[5] == (av1 ? ag.dpb : vp9 ? vg.dpb : hevc ? hg.dpb : 155648));
        ++dpbs;
      }
      if (bt == 2) {
        const uint32_t rawBytes = av1 ? ag.raw : vp9 ? vg.raw : hevc ? hg.raw : 147456;
        CHECK(raw && resumed && b[5] == rawBytes && b[7] == 0);
        raws.push_back(b);
        if ((hevc || vp9 || av1) && (everyRaw || raws.size() == firmwareMinimum)) {
          b[7]=(hevcPicture&0x40)?0:rawBytes;b[8]=uint32_t(expectedToken);b[9]=uint32_t(expectedToken>>32);b[10]=0;
          post({packet(0x01000009,0,2,5,b),packet(0x03000162,0,2,1,{hevcPicture})});
        }
      }
      if (bt == 1) {
        CHECK(input && (!raw || (av1 && inputCount)) && b[5] == (vp9 ? 14155776 : 7077888) &&
              b[7] == expectedInput.size() && b[8] == uint32_t(expectedToken) && b[9] == uint32_t(expectedToken >> 32));
        CHECK(std::memcmp(arena.data() + b[2] - kArenaBase, expectedInput.data(), expectedInput.size()) == 0);
        ++inputCount;
        b[7] = 0;
        b[8] = b[9] = 0; // input completion metadata is not an echoed-timestamp contract; RAW is correlated strictly
        reply({packet(type, 0, 1, 5, b)});
        if (!dropPsc && av1)
          // AV1 reports TIER and SIGNAL_COLOR_INFO with its volatile caps.
          reply({packet(0x0100000c,0,1,0),packet(0x03000103,0,1,1,{(ag.width<<16)|ag.height}),
            packet(0x03000105,0,1,13,{0,av1CropBottom}),packet(0x0300010f,0,1,1,{(depth<<16)|depth}),
            packet(0x03000124,0,1,1,{firmwareMinimum}),packet(0x03000107,0,1,9,{0}),
            packet(0x03000108,0,1,9,{av1Level}),packet(kHevcTier,0,1,9,{0}),
            packet(0x03000155,0,1,10,{0x14000003}),packet(0x03000180,0,1,9,{filmGrain}),
            packet(0x03000181,0,1,9,{superBlock})});
        else if (!dropPsc && vp9)
          // The VP9 PSC: BITSTREAM_RESOLUTION, CROP_OFFSETS, LUMA_CHROMA_BIT_DEPTH, BUFFER_FW_MIN_OUTPUT_COUNT,
          // PROFILE and LEVEL. No CODED_FRAMES, no POC, no color, no tier. The coded 736 frame crops 16 bottom rows
          // to the session's active 720.
          reply({packet(0x0100000c,0,1,0),packet(0x03000103,0,1,1,{(vg.width<<16)|vg.height}),
            packet(0x03000105,0,1,13,{0,16}),packet(0x0300010f,0,1,1,{(depth<<16)|depth}),
            packet(0x03000124,0,1,1,{firmwareMinimum}),packet(0x03000107,0,1,9,{depth==10?2u:0u}),
            packet(0x03000108,0,1,9,{vp9Level})});
        else if (!dropPsc && hevc)
          reply({packet(0x0100000c,0,1,0),packet(0x03000103,0,1,1,{(hg.width<<16)|hg.height}),
            packet(0x03000105,0,1,13,{0,0}),packet(0x0300010f,0,1,1,{(depth<<16)|depth}),
            packet(0x03000124,0,1,1,{firmwareMinimum}),packet(0x03000107,0,1,9,{depth==10?2u:0u}),
            packet(0x03000108,0,1,9,{4}),packet(kHevcTier,0,1,9,{0}),packet(0x03000155,0,1,10,{0x14000003})});
        else if (!dropPsc)
          reply({packet(0x0100000c, 0, 1, 0), packet(0x03000103, 0, 1, 1, {badPsc ? 0x01400100u : 0x014000f0u}),
                 packet(0x03000105, 0, 1, 13, {0, 0}), packet(0x0300010f, 0, 1, 1, {0x00080008}), packet(0x03000120, 0, 1, 1, {1}),
                 packet(0x03000124, 0, 1, 1, {n}), packet(0x03000128, 0, 1, 1, {2}), packet(0x03000107, 0, 1, 1, {0}),
                 packet(0x03000108, 0, 1, 1, {4}), packet(0x03000155, 0, 1, 1, {0x14000003})});
      }
      return 0;
    }
    if (type == 0x01000007) {
      CHECK(port == 1 && flags == 7 && raw && resumed && inputCount == 1 && dpbs == n && raws.size() == (n < 2 ? 2 : n));
      if (!dropDrainAck)
        reply({packet(type, 1, 1, 0)});
      auto b = raws.back();
      b[7] = 147456;
      b[8] = wrongTimestamp ? 42 : uint32_t(expectedToken);
      b[9] = uint32_t(expectedToken >> 32);
      b[10] = readonly ? 0x10 : 0;
      uint8_t *base = arena.data() + b[2] - kArenaBase;
      for (unsigned y = 0; y < 240; ++y)
        for (unsigned x = 0; x < 320; ++x)
          base[y * 384 + x] = 64;
      for (unsigned y = 0; y < 120; ++y)
        for (unsigned x = 0; x < 320; x += 2) {
          base[98304 + y * 384 + x] = 96;
          base[98304 + y * 384 + x + 1] = 160;
        }
      if (badPixels)
        base[0] = 0;
      if (wrongIova)
        b[2] += 4096;
      std::vector<std::vector<uint32_t>> ps = {packet(0x01000009, 0, 2, 5, b), packet(0x03000162, 0, 2, 1, {1})};
      if (corrupt)
        ps.push_back(packet(0x06000002, 2, 2, 0));
      if (sessionError)
        ps.push_back(packet(0x04000001, 4, 0, 0));
      if (systemError)
        ps.push_back(packet(0x05000001, 8, 0, 0));
      post(ps);
      if (!dropLast) {
        b = raws.front();
        b[10] = 0x10000000;
        post({packet(0x01000009, 0, 2, 5, b)});
      }
      return 0;
    }
    if (type == 0x01000006) {
      CHECK(flags == 7);
      ++stops;
      if (!dropStop)
        reply({packet(type, 1, port, 0)});
      return 0;
    }
    if (type == 0x01000004) {
      CHECK(flags == 7 && !port);
      ++closes;
      if (!dropClose) {
        reply({packet(type, 1, 0, 0)});
        if (late)
          reply({packet(0x03000162, 0, 2, 1, {1})});
      }
      return 0;
    }
    // Verify every payload category of the pinned property/subscription contract independently of the implementation's builder.
    if (type == 0x0100000b) {
      CHECK(flags == 3 && payload == 11 && (p[8] == 1 || p[8] == 2));
      subscriptions.emplace_back(p+8,p+p[0]/4);
    } else {
      CHECK(type > 0x03000000 && type < 0x03ffffff);
      if (type == 0x0300010a && flags == 3) {
        auto ack = packet(type, 1, 0, 0);
        ack[5] = p[5];
        reply({ack});
      } else CHECK(flags == 0);
      properties.push_back({type,port,payload,p[8],p[0]>=40?p[9]:0,p[0]>=44?p[10]:0,p[0]>=48?p[11]:0});
    }
    return 0;
  }
};
