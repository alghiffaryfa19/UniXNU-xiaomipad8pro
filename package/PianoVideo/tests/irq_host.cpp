// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// K11 #32 host tests: the native HFI waits sleep on the modeled IRIS A2H interrupt (SPI 174 / INTID 206) instead of
// spinning sleepMs(1), through VideoIrq.h's duck-typed contract with the kernel Hw (PianoVideo.cpp owns the real
// attach, storm guard and miss guard; IrqModel.h is its host twin over PianoIrq.h's pure guards):
//   - an FBD the scripted firmware completes wakes the decode waiter through the ISR's kick (zero poll steps)
//   - the A2H-watchdog sticky fails the wait bounded (kErrWatchdog), also without a poll step
//   - a wait that runs out its whole budget is bounded and counted; three in a row retire the line, and the polled
//     path still delivers the held FBD (poll steps return, the answer still arrives, the wake word never moved)
//   - a storm of stray handler entries retires the line the same way
//   - attached=false (piano-video-irq=0) is the exact polled path from the first wait
//   - the encoder waiter wakes the same way against the shared scripted encoder firmware
// c++ -std=c++20 -O2 -Wall -Wextra -Werror -I .. -I ../../include irq_host.cpp -o /tmp/irq_host && /tmp/irq_host
#include <cstdio>
#include <cstdlib>
#include <vector>
#define CHECK(x)                                                                                                                           \
  do {                                                                                                                                     \
    if (!(x)) {                                                                                                                            \
      std::printf("FAIL line %u: %s\n", __LINE__, #x);                                                                                     \
      ++failures;                                                                                                                          \
    }                                                                                                                                      \
  } while (0)
static unsigned failures = 0;
#include "SessionPeer.h"
#include "VideoEncodePeer.h"

// One prepared streaming HEVC session over the shared peer, its FBDs held for the scheduled completion.
struct Decode {
  Peer p;
  Layout l;
  SelfTest<Peer> t;
  Decode() : t(p, l)
  {
    CHECK(p.hg.configure(320, 256, 10));
    CHECK(l.initHevc(320, 256, 10));
    p.hevc = true;
    p.depth = 10;
    p.firmwareMinimum = 6;
    p.deferFbd = true;
    t.streaming = true;
    t.activeWidth = 320;
    t.activeHeight = 256;
    t.expectedDepth = 10;
    t.expectedProfile = 2;
    t.expectedLevel = 4;
    t.expectedTier = 0;
    t.psc.resolution = 0x01400100;
    t.psc.depth = 0x000a000a;
    t.psc.profile = 2;
    t.psc.level = 4;
    t.psc.tier = 0;
    t.initialPsc = t.psc;
    t.sessionId = 0x5635abcd;
    t.checkGolden = false;
    t.accessUnit = nullptr;
    t.accessUnitBytes = 0;
  }
  void prepare()
  {
    CHECK(t.prepareInput() == 0 && p.inputCount == 0 && !p.raw && t.ledger.pending == 0);
    CHECK(t.nativeInput(0x5635abcd, kAccessUnit, sizeof kAccessUnit, kTimestamp));
    CHECK(t.transaction() == 0 && t.pump() == 0 && t.r.psc == 1 && t.r.decoded == 0);   // the FBDs are held
  }
};
static void deliver(void *peer) { static_cast<Peer *>(peer)->deliverDeferred(); }

// The decode waiter wakes through the ISR's kick when the firmware completes an FBD: zero sleepMs(1) poll steps.
static void decodeWake()
{
  Decode d;
  d.p.hw.attached = true;
  d.prepare();
  const unsigned spinsBefore = d.p.hw.sleepSpins;
  const uint32_t genBefore = d.p.hw.gen;
  const int rc = d.t.wait([&] { return d.t.r.decoded == 1; }, 1000);
  CHECK(rc == 0 && d.t.r.decoded == 1);
  CHECK(d.p.hw.sleepSpins == spinsBefore);   // woken, not spun
  CHECK(d.p.hw.gen > genBefore);             // the wake word moved exactly through the modeled ISR
  CHECK(d.p.hw.miss.run == 0);
  CHECK(d.t.shutdown() == 0 && d.t.r.closed);
}

// The ISR-recorded A2H-watchdog bit fails the wait through the same wake, bounded well inside the budget.
static void decodeWatchdog()
{
  Decode d;
  d.p.hw.attached = true;
  d.prepare();
  d.p.hw.disarmFire();   // the firmware stays quiet; only the watchdog fires
  d.p.hw.armWatchdog(d.p.hw.clock + 5000);
  const uint64_t begin = d.p.hw.clock;
  const unsigned spinsBefore = d.p.hw.sleepSpins;
  const int rc = d.t.wait([&] { return d.t.r.decoded == 1; }, 1000);
  CHECK(rc == kErrWatchdog && d.t.r.error == kErrWatchdog);
  CHECK(d.p.hw.clock - begin <= 6000000);      // the watchdog ended it, not the one-second budget
  CHECK(d.p.hw.sleepSpins == spinsBefore);     // woken, not spun
}

// A quiet firmware: every wait runs out its whole budget (bounded and counted); after three the guard retires the
// line. A latched timeout ends the session (receive refuses everything after one), which is the existing contract.
static void timeoutRetires()
{
  Decode d;
  d.p.hw.attached = true;
  d.prepare();
  d.p.hw.disarmFire();   // the firmware goes quiet: no completion, no interrupt
  const uint64_t begin = d.p.hw.clock;
  for (unsigned i = 1; i <= 3; ++i) {
    const int rc = d.t.wait([] { return false; }, 1000);
    CHECK(rc == kErrHfiTimeout && d.t.r.error == kErrHfiTimeout);
    CHECK(d.p.hw.clock - begin <= uint64_t(i) * 1100000);   // each wait bounded by its own budget
    CHECK(d.p.hw.miss.run == i);
  }
  CHECK(d.p.hw.miss.dead && !d.p.hw.live());   // the guard retired the line (the log says so)
}

// A session on a line an earlier session retired (its misses, a storm, or irq=0) polls and still decodes: poll steps
// return, the held FBD arrives, the wake word never moves.
static void polledAfterRetire()
{
  Decode d;
  d.prepare();   // the FBDs held
  d.p.hw.attached = true;
  while (!d.p.hw.miss.dead) d.p.hw.miss.miss();   // the retired line the earlier session left behind
  d.p.hw.armFire(d.p.hw.clock + 1000, deliver, &d.p);
  const unsigned spinsBefore = d.p.hw.sleepSpins;
  const int rc = d.t.wait([&] { return d.t.r.decoded == 1; }, 1000);
  CHECK(rc == 0 && d.t.r.decoded == 1);
  CHECK(d.p.hw.sleepSpins > spinsBefore);   // polled
  CHECK(d.p.hw.gen == 0);
}

// A storm of stray handler entries trips the storm guard; the line retires and the polled path delivers.
static void stormRetires()
{
  Decode d;
  d.p.hw.attached = true;
  d.prepare();
  d.p.hw.disarmFire();
  for (unsigned i = 0; i < 6; ++i) d.p.hw.irqStray();   // the guard trips at four strays in its window
  CHECK(d.p.hw.lineDown && !d.p.hw.live());
  d.p.hw.armFire(d.p.hw.clock + 1000, deliver, &d.p);
  const unsigned spinsBefore = d.p.hw.sleepSpins;
  const int rc = d.t.wait([&] { return d.t.r.decoded == 1; }, 1000);
  CHECK(rc == 0 && d.t.r.decoded == 1);
  CHECK(d.p.hw.sleepSpins > spinsBefore && d.p.hw.gen == 0);
  CHECK(d.p.hw.strays == 6);
}

// piano-video-irq=0: the exact polled path from the first wait - poll steps, a delivered FBD, a still word.
static void irq0KeepsPolled()
{
  Decode d;   // attached stays false
  d.prepare();
  const int rc = d.t.wait([&] { return d.t.r.decoded == 1; }, 1000);
  CHECK(rc == 0 && d.t.r.decoded == 1);
  CHECK(d.p.hw.gen == 0 && d.p.hw.sleepSpins > 0);
  CHECK(!d.p.hw.miss.dead);
}

// The encoder waiter wakes the same way: the scripted encoder firmware completes the held frame through the ISR.
static void encodeWake()
{
  encfixture::Peer peer;
  enc::Geometry g;
  session::Layout layout;
  CHECK(g.configure(640, 480));
  CHECK(enc::buildLayout(layout, g));
  peer.bind(g, layout);
  peer.hw.attached = true;
  enc::EncodeSelfTest<encfixture::Peer> t(peer, layout);
  t.g = g;
  t.streaming = peer.streaming = true;
  CHECK(!t.startSession());
  std::vector<uint8_t> raw(t.g.rawBytes);
  enc::pattern(t.g, 0, [&](uint32_t at, uint8_t v) { raw[at] = v; });
  peer.rawBatch = 99;   // hold the frame: no synchronous output
  CHECK(!t.submitStream(raw.data(), uint32_t(raw.size()), 0));
  CHECK(t.r.fbd == 0 && t.r.etb == 1);
  peer.hw.armFire(peer.hw.clock + 3000, [](void *c) { static_cast<encfixture::Peer *>(c)->flushRaw(); }, &peer);
  const unsigned spinsBefore = peer.hw.sleepSpins;
  const int rc = t.wait([&] { return t.r.fbd == 1; }, 1000);
  CHECK(rc == 0 && t.r.fbd == 1);
  CHECK(peer.hw.sleepSpins == spinsBefore);   // the encoder waiter woke on the ISR's kick, zero poll steps
  CHECK(!t.shutdown() && t.r.closed);
}

int main()
{
  decodeWake();
  decodeWatchdog();
  timeoutRetires();
  polledAfterRetire();
  stormRetires();
  irq0KeepsPolled();
  encodeWake();
  std::printf("IRIS wake host: %s (modeled SPI 174 line, scripted firmware; never hardware evidence)\n",
              failures ? "FAIL" : "PASS");
  return failures ? 1 : 0;
}
