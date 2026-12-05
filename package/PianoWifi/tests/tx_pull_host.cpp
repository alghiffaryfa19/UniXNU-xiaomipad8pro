// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoWifiEthernet's TX pull model (WifiTxPull.h, piano-wifi-tx-pull) against WifiNet.h's real 128-slot ring:
// the pull asks the boundary's room probe (piano_wifi_net_tx_room) before each dequeue, so a frame is never taken out of the
// family's classq to be dropped; no room (the ring full, or the link down) stops the pull with kIOReturnNoResources before
// a dequeue, a send that raced to a full ring keeps the push path's drop for that one frame (only ENOBUFS stops that way;
// ENETDOWN and EMSGSIZE do not stop), one transmit turn that freed slots is exactly one signalOutputThread, the restart
// drains what the stop left in the classq, and mode 0 never pulls — the push path answers ENOBUFS on a full ring exactly as
// before (the loop here mirrors PianoWifiEthernet::outputStart line for line).
//   c++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. tx_pull_host.cpp -o /tmp/tx_pull_host && /tmp/tx_pull_host
#include "WifiNet.h"
#include "WifiTxPull.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>

using namespace pianowifi;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// kIOReturnNoResources, the IOKit value outputStart answers when the ring has no room (the model's host test needs no IOKit).
constexpr uint32_t kIOReturnNoResources = 0xe00002c2u;
constexpr uint32_t kIOReturnSuccess = 0;

// The family's classq and the driver's outputStart, at the model's granularity: a frame is its length, dequeueOutputPackets
// hands one at a time, sendOutput is PianoWifiEthernet's send against the real ring.
struct FakeFamily {
  TxPullModel &pull;
  NetQueue &ring;
  std::deque<uint32_t> classq;   // frame lengths waiting for the pull
  uint64_t signals = 0;          // the driver's signalOutputThread calls
  uint64_t dropped = 0;          // frames the ring refused (ENOBUFS; with the room probe only a race produces one)
  int roomSkew = 0;              // the race's stale room: slots the probe still sees that the other writer is taking

  // piano_wifi_net_tx_room against the real ring: the ring's free slots while the link is up, 0 otherwise
  uint32_t room(bool linkUp)
  {
    if (!linkUp) return 0;
    return kNetQueueSlots - 1 - netQueueCount(ring) + uint32_t(roomSkew);
  }

  // sendOutput: 0 the ring took it, ENOBUFS full ring, ENETDOWN no link, EMSGSIZE bad length
  int send(bool linkUp, uint32_t length)
  {
    if (!linkUp) return ENETDOWN;
    if (length < 14 || length > PIANO_WIFI_NET_FRAME_MAX) return EMSGSIZE;
    uint8_t frame[64] = {};
    const int rc = netQueuePut(ring, frame, length, false) ? 0 : ENOBUFS;
    if (rc) ++dropped;
    return rc;
  }

  // PianoWifiEthernet::outputStart's loop, one frame at a time, the room probe before each dequeue
  uint32_t outputStart(bool linkUp)
  {
    ++pull.outputStartCalls;
    bool full = false;
    while (pull.wantFrame(full)) {
      if (room(linkUp) == 0) {   // the ring is full (or the link is down): stop before a dequeue
        ++pull.fullStops;
        full = true;
        break;
      }
      if (classq.empty()) break;   // dequeueOutputPackets: the classq is empty
      const uint32_t length = classq.front();
      classq.pop_front();
      ++pull.dequeued;
      if (send(linkUp, length) == kTxPullRingFull) {   // raced to a full ring: this one frame is dropped, as outputPacket would drop it
        ++pull.fullStops;
        full = true;
      }
    }
    return full ? kIOReturnNoResources : kIOReturnSuccess;
  }

  // PianoWifi's level8Transmit turn: at most 16 frames, every pop (sent, or dropped when the station is not ready) frees a
  // slot; one completions callback per turn with pops — the driver signals when the model says so.
  void transmitTurn(bool linkUp, bool txReady)
  {
    for (unsigned budget = 0; budget < 16; ++budget) {
      const NetFrame *f = netQueuePeek(ring);
      if (!f) break;
      (void)linkUp;
      netQueuePop(ring, txReady);
    }
    if (pull.completionTurn()) ++signals;
  }
};

static void testFullStop(uint32_t mode)
{
  TxPullModel pull;
  pull.configure(mode);
  NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  for (unsigned i = 0; i < 300; ++i) family.classq.push_back(60);
  const uint32_t rc = family.outputStart(true);
  if (mode) {
    // the ring filled at 127 held frames; the room said 0 before the 128th dequeue, so the classq keeps 173 and nothing
    // was dequeued to be dropped — one full stop is counted
    CHECK(rc == kIOReturnNoResources);
    CHECK(pull.outputStartCalls == 1 && pull.dequeued == 127 && pull.fullStops == 1);
    CHECK(family.dropped == 0 && netQueueCount(ring) == kNetQueueSlots - 1);
    CHECK(family.classq.size() == 173);
    CHECK(pull.signals == 0);
  } else {
    // mode 0: nothing pulled at all (the family stays push; outputPacket answers the errno per frame)
    CHECK(rc == kIOReturnSuccess);
    CHECK(pull.outputStartCalls == 1 && pull.dequeued == 0 && pull.fullStops == 0);
    CHECK(family.classq.size() == 300 && netQueueCount(ring) == 0);
  }
}

static void testPushRefusal()
{
  TxPullModel pull;
  pull.configure(0);
  CHECK(!pull.active());
  NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  for (unsigned i = 0; i < kNetQueueSlots - 1; ++i) CHECK(family.send(true, 60) == 0);   // the ring fills
  CHECK(family.send(true, 60) == ENOBUFS);   // the push path's answer for the 128th frame (outputPacket returns 55)
  CHECK(family.classq.empty() && netQueueCount(ring) == kNetQueueSlots - 1);
  // a push boot's completions never signal: the model says so whatever the ring freed
  ring.slot[ring.tail].length = 60;
  ring.tail = (ring.tail + 1) % kNetQueueSlots;
  CHECK(!pull.completionTurn() && pull.signals == 0 && pull.turns == 1);
}

static void testSustainedLoad()
{
  // Sustained upload (the loss this fix answers): the classq always has work, the completions come in turns of at most
  // 16 freed slots (level8Transmit's budget), and every dequeued frame finds room — not one frame is dequeued to be
  // dropped (the old dequeue-then-send lost one frame per turn, about 1 in 17).
  TxPullModel pull;
  pull.configure(1);
  CHECK(pull.active());
  NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  const unsigned total = 4000;   // some 250 completion turns of 16
  for (unsigned i = 0; i < total; ++i) family.classq.push_back(60);
  while (family.classq.size() + netQueueCount(ring) > 0) {
    family.outputStart(true);          // drains exactly the room the last turn freed; a full ring stops it (nothing dequeued)
    family.transmitTurn(true, true);   // the firmware's turn: at most 16 slots freed, one signalOutputThread
  }
  CHECK(pull.dequeued == total);
  CHECK(ring.sent == total);     // every frame made the ring and every one went out
  CHECK(ring.full == 0);         // not one send was refused: the room probe took the drop out of the path
  CHECK(family.dropped == 0);
  CHECK(family.signals == pull.signals && pull.signals == pull.turns);
  CHECK(pull.fullStops > 0);     // the pull was stopped by the full ring (never by a lost frame)
}

static void testSignalAndDrain()
{
  TxPullModel pull;
  pull.configure(1);
  CHECK(pull.active());
  NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  for (unsigned i = 0; i < 300; ++i) family.classq.push_back(60);
  CHECK(family.outputStart(true) == kIOReturnNoResources);
  CHECK(pull.fullStops == 1 && family.dropped == 0 && pull.dequeued == 127);
  // one transmit turn that freed slots: exactly one signalOutputThread, then the pull runs again and stops again
  family.transmitTurn(true, true);
  CHECK(family.signals == 1 && pull.signals == 1 && pull.turns == 1);
  CHECK(family.outputStart(true) == kIOReturnNoResources);
  CHECK(pull.fullStops == 2 && pull.dequeued == 127 + 16);
  // the whole exchange: a signal per freed turn, each restart drains the room the turn freed, until the classq is empty
  while (!family.classq.empty()) {
    family.transmitTurn(true, true);
    CHECK(family.signals == pull.signals);
    family.outputStart(true);
  }
  CHECK(pull.dequeued == 300);
  CHECK(family.signals == pull.signals && pull.signals == pull.turns);
  CHECK(family.dropped == 0);
  // the ring drains the same way (turns only; the classq has nothing left to pull)
  while (netQueueCount(ring)) family.transmitTurn(true, true);
  CHECK(netQueueCount(ring) == 0);
  // the classq is empty and the ring has room: the pull asks, finds nothing, succeeds — nothing dequeued, nothing counted
  const uint64_t stops = pull.fullStops, outs = pull.outputStartCalls, dq = pull.dequeued;
  CHECK(family.outputStart(true) == kIOReturnSuccess);
  CHECK(pull.fullStops == stops && pull.outputStartCalls == outs + 1 && pull.dequeued == dq);
}

static void testRoomRace()
{
  // The race: the room probe said a slot was free, but the ring's other writer (the 802.1X port's EAPOL) took it before
  // our send: today's push accounting for that one packet — dropped and counted — and kIOReturnNoResources with nothing
  // else dequeued.
  TxPullModel pull;
  pull.configure(1);
  NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  for (unsigned i = 0; i < kNetQueueSlots - 1; ++i) CHECK(family.send(true, 60) == 0);   // the ring fills
  family.classq.push_back(60);
  family.roomSkew = 1;   // the stale room: one slot the probe still sees, which the other writer is about to take
  CHECK(family.outputStart(true) == kIOReturnNoResources);
  family.roomSkew = 0;
  CHECK(pull.dequeued == 1 && pull.fullStops == 1 && family.dropped == 1);
  CHECK(netQueueCount(ring) == kNetQueueSlots - 1 && family.classq.empty() && family.signals == 0);
}

static void testReservedRoom()
{
  TxPullModel pull;
  pull.configure(1);
  CHECK(!pull.reserveBeforeDequeue());
  pull.configure(0, 1);
  CHECK(!pull.reserveBeforeDequeue());
  pull.configure(1, 1);
  CHECK(pull.reserveBeforeDequeue());
  char state[192];
  pull.format(state, sizeof state);
  CHECK(strstr(state, " reserve=1"));

  const uint8_t frame[60] = {};
  NetQueue ring;
  for (unsigned i = 0; i < kNetQueueSlots - 3; ++i) CHECK(netQueuePut(ring, frame, sizeof frame, false));
  CHECK(netQueueRoom(ring) == 2);
  CHECK(netQueueReserve(ring, 1));
  CHECK(!netQueueReserve(ring, 2));
  CHECK(netQueuePut(ring, frame, sizeof frame, true));   // EAPOL claims the unreserved slot during dequeue
  CHECK(netQueueRoom(ring) == 0 && !netQueuePut(ring, frame, sizeof frame, true));
  CHECK(netQueueRelease(ring, 1) && netQueuePut(ring, frame, sizeof frame, false));
  CHECK(netQueueCount(ring) == kNetQueueSlots - 1 && !netQueueReserve(ring, 3));
  netQueuePop(ring, true);
  CHECK(!netQueueReserve(ring, 4) && netQueueRoom(ring) == 1);   // the final slot remains open for 802.1X
  netQueuePop(ring, true);
  CHECK(netQueueReserve(ring, 4));
  CHECK(netQueueRelease(ring, 4) && netQueueRoom(ring) == 2);   // empty or invalid dequeue gives its slot back

  CHECK(netQueueReserve(ring, 5));
  netQueueClear(ring);   // link loss invalidates a dequeue in flight
  CHECK(netQueueRoom(ring) == kNetQueueSlots - 1);
  CHECK(netQueueReserve(ring, 6));
  CHECK(!netQueueRelease(ring, 5));   // stale output cannot send over a rejoin or cancel its credit
  CHECK(netQueueRoom(ring) == kNetQueueSlots - 2 && netQueueRelease(ring, 6));
}

static void testNonFullRefusalsKeepPulling()
{
  TxPullModel pull;
  pull.configure(1);
  NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  // the link is down: the room probe says 0 and the pull stops before a dequeue — the classq keeps all three frames
  family.classq.push_back(13);   // EMSGSIZE (too short) once the link is up
  family.classq.push_back(60);
  family.classq.push_back(60);
  CHECK(family.outputStart(false) == kIOReturnNoResources);
  CHECK(pull.dequeued == 0 && pull.fullStops == 1 && family.dropped == 0);
  CHECK(family.classq.size() == 3 && netQueueCount(ring) == 0);
  // the link's up (netLink signaled the restart): the pull runs; a bad length drops its frame (the same accounting as the
  // push path) but never stops the pull, and the ring never refuses one
  CHECK(family.outputStart(true) == kIOReturnSuccess);
  CHECK(pull.dequeued == 3);
  CHECK(pull.fullStops == 1);
  CHECK(family.dropped == 0 && netQueueCount(ring) == 2);
}

static void testNotConfigured()
{
  TxPullModel pull;
  pull.configure(1);
  pull.configured = false;   // the family refused configureOutputPullModel: outputPacket as before
  CHECK(!pull.active());
  NetQueue ring;
  FakeFamily family{pull, ring, {}, 0};
  for (unsigned i = 0; i < 8; ++i) family.classq.push_back(60);
  CHECK(family.outputStart(true) == kIOReturnSuccess && pull.dequeued == 0);
  ring.slot[ring.tail].length = 60;
  ring.tail = (ring.tail + 1) % kNetQueueSlots;
  CHECK(!pull.completionTurn() && family.signals == 0 && pull.turns == 1);
}

static void testFormat()
{
  TxPullModel pull;
  pull.configure(1);
  ++pull.outputStartCalls;
  pull.dequeued = 128;
  pull.fullStops = 1;
  pull.signals = 3;
  pull.turns = 12;
  char line[192];
  size_t n = pull.format(line, sizeof line);
  CHECK(n == strlen(line));
  CHECK(strstr(line, "PianoWifiTxPullV1 mode=1 pull=1") == line);
  CHECK(strstr(line, "outstart=1 dequeued=128 fullstops=1 signals=3 turns=12"));
  CHECK(!strchr(line, ':'));
  pull.configure(0);
  n = pull.format(line, sizeof line);
  CHECK(strstr(line, "PianoWifiTxPullV1 mode=0 pull=0") == line);
  // a short buffer: truncated, NUL-terminated, never past capacity
  char small[24];
  memset(small, 'x', sizeof small);
  n = pull.format(small, sizeof small);
  CHECK(n == sizeof small - 1 && small[sizeof small - 1] == 0 && strncmp(small, "PianoWifiTxPullV1 mode=", 23) == 0);
  char one[1] = {'x'};
  CHECK(pull.format(one, 1) == 0 && one[0] == 0);
  CHECK(pull.format(nullptr, 0) == 0);
}

int main()
{
  testFullStop(1);
  testFullStop(0);
  testPushRefusal();
  testSustainedLoad();
  testSignalAndDrain();
  testRoomRace();
  testReservedRoom();
  testNonFullRefusalsKeepPulling();
  testNotConfigured();
  testFormat();
  if (failures) {
    std::printf("tx_pull_host: %d check(s) failed\n", failures);
    return 1;
  }
  std::printf("tx_pull_host: all checks passed\n");
  return 0;
}
