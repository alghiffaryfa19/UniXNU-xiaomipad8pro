// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Two real SelfTest state machines on one HFI core and disjoint native arenas.
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../../include native_two_session_host.cpp -o /tmp/native_two_session_host && /tmp/native_two_session_host
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>
#include "VideoSession.h"
using namespace pianovideo;
using namespace pianovideo::session;
extern "C" volatile uint32_t piano_video_au_4m = 0;
static unsigned failures;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %u: %s\n", __LINE__, #x); ++failures; } } while (0)
struct Hardware {
  uint64_t clock = 0;
  void barrier() {}
  void cleanToPoc(const void *, uint64_t) {}
  void stage(int, const char *) {}
  void sleepMs(unsigned n) { clock += uint64_t(n) * 1000; }
  uint64_t nowUs() const { return clock; }
  void note(const char *, ...) {}
  void hashActive(const volatile uint8_t *, char text[65]) { text[0] = 0; }
};
struct Registers {
  uint32_t rd(uint64_t pa) { return pa == kIris + kWrapperIntrStatus ? 0 : 0; }
};
using Words = std::vector<uint32_t>;
struct Channel {
  uint32_t sid = 0;
  std::array<Words, 2> inputs;
  std::array<bool, 2> inputPending = {};
  std::array<Words, 64> raws;
  std::array<bool, 64> rawPending = {};
  unsigned etbs = 0, dpbs = 0, opens = 0, closes = 0, stops = 0, drains = 0;
};
struct MultiPeer {
  Hardware hw;
  Registers ops;
  vsmmu::Plan plan;
  hfi::Mem mem;
  hfi::Ids ids;
  uint32_t tx[hfi::kBufferWords] = {}, rx[hfi::kBufferWords] = {};
  struct {
    volatile uint8_t *arena = nullptr;
    bool mixedArena = false;
  } dma;
  struct { uint32_t fsr = 0; } rep;
  unsigned watchdogSamples = 0, watchdogSeen = 0, rxEvents = 0;
  std::unique_ptr<uint8_t[]> arena{new uint8_t[kWideReservationBytes]};
  std::vector<uint32_t> uc = std::vector<uint32_t>(kUcBytes / 4);
  std::array<Channel, 2> channels;
  bool lateClose = false;
  MultiPeer() {
    mem.uc = uc.data();
    dma.arena = arena.get();
    hfi::initQueues(mem);
    plan.bank = 3;
    plan.pages = 128;
  }
  static Words packet(uint32_t type, uint32_t flags, uint32_t port, uint32_t payload, const Words &data = {}) {
    Words p = {uint32_t(32 + 4 * data.size()), type, flags, payload, port, 0x1234, 0, 0};
    p.insert(p.end(), data.begin(), data.end());
    return p;
  }
  Channel &channel(uint32_t sid) {
    for (auto &c : channels) if (c.sid == sid) return c;
    CHECK(false);
    return channels[0];
  }
  Channel &freeChannel() {
    for (auto &c : channels) if (!c.sid) return c;
    CHECK(false);
    return channels[0];
  }
  void reply(const std::vector<Words> &parts, uint32_t sid) {
    Words b = {32, sid, 0xabc, 0, 0, 0, 0, uint32_t(parts.size())};
    for (const auto &p : parts) b.insert(b.end(), p.begin(), p.end());
    b[0] = uint32_t(4 * b.size());
    CHECK(hfi::write(mem, hfi::kMsgq, b.data(), b[0], [] {}) == 0);
  }
  void psc(Channel &c) {
    reply({packet(Settings, 0, 1, 0), packet(0x03000103, 0, 1, 1, {0x014000f0}),
           packet(0x03000105, 0, 1, 13, {0, 0}), packet(0x0300010f, 0, 1, 1, {0x00080008}),
           packet(0x03000120, 0, 1, 1, {1}), packet(0x03000124, 0, 1, 1, {4}),
           packet(0x03000128, 0, 1, 1, {0}), packet(0x03000107, 0, 1, 1, {2}),
           packet(0x03000108, 0, 1, 1, {4}), packet(0x03000155, 0, 1, 1, {0x14000003})}, c.sid);
  }
  void ebd(Channel &c, unsigned index) {
    CHECK(index < 2 && c.inputPending[index]);
    auto b = c.inputs[index];
    c.inputPending[index] = false;
    b[7] = b[8] = b[9] = 0;
    b[10] = 0;
    reply({packet(Buffers, 0, 1, 5, b)}, c.sid);
  }
  void output(uint32_t sid, uint64_t token) {
    auto &c = channel(sid);
    unsigned index = 0;
    while (index < 4 && !c.rawPending[index]) ++index;
    CHECK(index < 4);
    if (index == 4) return;
    auto b = c.raws[index];
    c.rawPending[index] = false;
    b[7] = b[5];
    b[8] = uint32_t(token);
    b[9] = uint32_t(token >> 32);
    b[10] = 0;
    reply({packet(Buffers, 0, 2, 5, b), packet(0x03000162, 0, 2, 1, {2})}, sid);
  }
  void invalidOutput(uint32_t sid, uint64_t token) {
    auto &c = channel(sid);
    unsigned index = 0;
    while (index < 4 && !c.rawPending[index]) ++index;
    CHECK(index < 4);
    if (index == 4) return;
    auto b = c.raws[index];
    c.rawPending[index] = false;
    ++b[2];   // not the queued RAW buffer's IOVA: a session-local HFI error
    b[7] = b[5];
    b[8] = uint32_t(token);
    b[9] = uint32_t(token >> 32);
    b[10] = 0;
    reply({packet(Buffers, 0, 2, 5, b)}, sid);
  }
  void emptyLast(Channel &c) {
    unsigned index = 0;
    while (index < 4 && !c.rawPending[index]) ++index;
    CHECK(index < 4);
    if (index == 4) return;
    auto b = c.raws[index];
    c.rawPending[index] = false;
    b[7] = b[8] = b[9] = 0;
    b[10] = 0x10000000;
    reply({packet(Buffers, 0, 2, 5, b)}, c.sid);
  }
  void packetTrace(const char *, unsigned, const uint32_t *, unsigned) {}
  void drainDebug() {}
  int send(unsigned bytes, const char *) {
    CHECK(hfi::write(mem, hfi::kCmdq, tx, bytes, [] {}) == 0);
    uint32_t data[hfi::kBufferWords], got = 0;
    CHECK(hfi::read(mem, hfi::kCmdq, data, sizeof data, &got, [] {}) == 0);
    CHECK(got == bytes && data[7] == 1);
    const auto *p = data + 8;
    const uint32_t type = p[1], flags = p[2], port = p[4], payload = p[3];
    if (type == Open) {
      CHECK(!data[1] && flags == 3 && payload == 1);
      auto &c = freeChannel();
      c.sid = p[8];
      ++c.opens;
      return 0;
    }
    auto &c = channel(data[1]);
    CHECK(c.sid == data[1]);
    if (type == Start) {
      CHECK(flags == 3 && payload == 0 && (port == 1 || port == 2));
      return 0;
    }
    if (type == Resume) return 0;
    if (type == Buffers) {
      CHECK(payload == 5 && p[0] == 96);
      Words b(p + 8, p + 24);
      CHECK((b[10] & 0x200) && !b[3] && !b[4] && !b[6]);
      if (b[10] & 1) {
        CHECK(flags == 3);
        b[10] = 1;
        reply({packet(Buffers, 0, 1, 5, b)}, c.sid);
        return 0;
      }
      CHECK(flags == 1);
      if (b[0] == Bitstream) {
        CHECK(b[1] < 2 && !c.inputPending[b[1]] && b[7]);
        c.inputs[b[1]] = b;
        c.inputPending[b[1]] = true;
        ++c.etbs;
        ebd(c, b[1]);
        if (c.etbs == 1) psc(c);
      } else if (b[0] == Raw) {
        CHECK(b[1] < 64 && !c.rawPending[b[1]] && !b[7]);
        c.raws[b[1]] = b;
        c.rawPending[b[1]] = true;
      } else if (b[0] == Dpb) {
        CHECK(b[1] < 4);
        ++c.dpbs;
      }
      return 0;
    }
    if (type == Drain) {
      CHECK(flags == 7 && port == 1 && !payload);
      ++c.drains;
      reply({packet(Drain, 1, 1, 0)}, c.sid);
      emptyLast(c);
      return 0;
    }
    if (type == Stop) {
      CHECK(flags == 7);
      ++c.stops;
      reply({packet(Stop, 1, port, 0)}, c.sid);
      return 0;
    }
    if (type == Close) {
      CHECK(flags == 7 && !port);
      ++c.closes;
      reply({packet(Close, 1, 0, 0)}, c.sid);
      if (lateClose && !c.raws[0].empty()) {
        auto stale = c.raws[0];
        stale[7] = stale[5];
        stale[8] = 998;
        stale[9] = 0;
        stale[10] = 0;
        reply({packet(Buffers, 0, 2, 5, stale)}, c.sid);
      }
      return 0;
    }
    if (type == kStageProperty && flags) {
      auto ack = packet(type, kHfiFwSuccess, 0, 1, {0});
      ack[5] = p[5];
      reply({ack}, c.sid);
    }
    return 0;
  }
};
static void configure(SelfTest<MultiPeer> &tx, MultiPeer &peer, uint32_t sid, bool second) {
  tx.streaming = true;
  tx.checkGolden = false;
  tx.expectedPoc = tx.psc.poc = 0;
  tx.expectedProfile = tx.psc.profile = 2;
  tx.expectedLevel = tx.psc.level = 4;
  tx.psc.depth = 0x00080008;
  tx.initialPsc = tx.psc;
  tx.sessionId = sid;
  tx.dmaArena = peer.dma.arena + (second ? kDualSessionBytes : 0);
  tx.dmaMixedArena = false;
}
static void start(SelfTest<MultiPeer> &tx, uint32_t sid, const uint8_t *au, uint32_t bytes, uint64_t token) {
  CHECK(tx.prepareInput() == 0);
  CHECK(tx.nativeInput(sid, au, bytes, token));
  CHECK(tx.transaction() == 0 && tx.rawStarted && tx.psc.n == 4);
}
static void release(SelfTest<MultiPeer> &tx, uint64_t token) {
  SelfTest<MultiPeer>::OutputFrame f;
  CHECK(tx.popOutput(f) && f.token == token);
  CHECK(tx.releaseOutput(f.index, f.token) == 0);
}
int main() {
  MultiPeer peer;
  Layout first, second;
  CHECK(first.init(320, 240) && second.init(320, 240));
  first.apertureBytes = second.apertureBytes = kDualSessionBytes;
  CHECK(second.setBase(kSecondArenaBase));
  CHECK(first.find(Raw, 0)->iova() != second.find(Raw, 0)->iova());
  SelfTest<MultiPeer> a(peer, first), b(peer, second);
  ResponseDispatcher<MultiPeer> dispatcher;
  configure(a, peer, 0x56360001, false);
  configure(b, peer, 0x56370001, true);
  CHECK(dispatcher.attach(0, a) && dispatcher.attach(1, b));
  start(a, a.sessionId, kAccessUnit, sizeof kAccessUnit, 101);
  start(b, b.sessionId, kAccessUnit, sizeof kAccessUnit, 202);
  CHECK(peer.channels[0].dpbs == 4 && peer.channels[1].dpbs == 4);
  // Both FBDs enter one queue. The first worker consumes its own and routes the
  // other session's packet through the production dispatcher.
  peer.output(a.sessionId, 101);
  peer.output(b.sessionId, 202);
  CHECK(a.pump() == 0 && a.r.decoded == 1 && b.r.decoded == 1);
  CHECK(a.outputCount == 1 && b.outputCount == 1);
  release(a, 101);
  release(b, 202);
  // Closing one owner leaves the other session's HFI and arena state live.
  // A late FBD queued behind CLOSE is already stale while shutdown drains the
  // queue; it must not fail the close or the other owner.
  peer.lateClose = true;
  CHECK(a.shutdown() == 0 && a.r.closed && !b.r.closed && dispatcher.stale == 1);
  CHECK(peer.channels[0].closes == 1 && peer.channels[1].closes == 0);
  dispatcher.detach(a);
  // A late FBD for the detached session must not retire or fail the survivor.
  auto stale = peer.channels[0].raws[0];
  CHECK(!stale.empty());
  stale[7] = stale[5];
  stale[8] = 999;
  stale[9] = 0;
  stale[10] = 0;
  peer.reply({MultiPeer::packet(Buffers, 0, 2, 5, stale)}, a.sessionId);
  CHECK(b.pump() == 0 && dispatcher.stale == 2 && b.r.decoded == 1 && !b.r.error);
  CHECK(b.streamSubmit(kAccessUnit, sizeof kAccessUnit, 303) == 0);
  peer.output(b.sessionId, 303);
  CHECK(b.pump() == 0 && b.r.decoded == 2);
  release(b, 303);
  CHECK(b.shutdown() == 0 && b.r.closed && peer.channels[1].closes == 1);
  dispatcher.detach(b);

  // A reads B's malformed FBD from the shared queue. The dispatcher mutates B,
  // but must not return B's session-local error from A's poll.
  MultiPeer routedPeer;
  Layout routedFirst, routedSecond;
  CHECK(routedFirst.init(320, 240) && routedSecond.init(320, 240));
  routedFirst.apertureBytes = routedSecond.apertureBytes = kDualSessionBytes;
  CHECK(routedSecond.setBase(kSecondArenaBase));
  SelfTest<MultiPeer> healthy(routedPeer, routedFirst), failed(routedPeer, routedSecond);
  ResponseDispatcher<MultiPeer> routedDispatcher;
  configure(healthy, routedPeer, 0x56380001, false);
  configure(failed, routedPeer, 0x56390001, true);
  CHECK(routedDispatcher.attach(0, healthy) && routedDispatcher.attach(1, failed));
  start(healthy, healthy.sessionId, kAccessUnit, sizeof kAccessUnit, 401);
  start(failed, failed.sessionId, kAccessUnit, sizeof kAccessUnit, 402);
  CHECK(failed.streamSubmit(kAccessUnit, sizeof kAccessUnit, 403) == 0);
  routedPeer.invalidOutput(failed.sessionId, 403);
  CHECK(healthy.pump() == 0);
  CHECK(healthy.r.error == 0 && healthy.r.decoded == 0 && healthy.outputCount == 0);
  CHECK(failed.r.error == kErrHfi && failed.r.decoded == 0 && failed.outputCount == 0);
  CHECK(healthy.shutdown() == 0 && healthy.r.closed && healthy.r.error == 0);
  routedDispatcher.detach(healthy);
  routedDispatcher.detach(failed);
  std::printf("native two-session host %s: independent decode/close, stale dropped, routed error isolated\n",
              failures ? "FAIL" : "PASS");
  return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
