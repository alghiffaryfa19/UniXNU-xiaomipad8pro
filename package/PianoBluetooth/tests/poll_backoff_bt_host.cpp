// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the Bluetooth worker's idle back-off against the driver's own link trackers (HciH4.h's H4AudioStats and
// LeReadyAssist, which PianoBluetooth::linksLive() reads): an idle worker climbs the ladder (1 -> 2 -> 4 -> 8 -> 10 ms); a BR/EDR
// ACL link, a synchronous (SCO/eSCO, the A2DP/HFP carriers' companion) link and an LE link (HID over GATT) each keep it at 1 ms for
// as long as they exist; the disconnection lets it climb again after a quiet period; a controller reset forgets the links; the
// switch is read at every turn (0 puts the fixed 1 ms back at once); a command from above (kick) cuts a long interval to 1 ms.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include poll_backoff_bt_host.cpp -o /tmp/poll_backoff_bt_host && /tmp/poll_backoff_bt_host
#include "HciH4.h"
#include "BtIdleWait.h"
#include "PianoPollBackoff.h"
#include <cstdio>
#include <vector>

using namespace pianobt;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {
// The worker as run() builds it: the same hold expression as PianoBluetooth::linksLive().
struct Worker {
  H4AudioStats audio;
  LeReadyAssist le;
  PianoPollBackoff poll;
  uint32_t max = 10;
  uint64_t now = 100000;
  Worker() { poll.init(1); }
  bool linksLive() const { return audio.bredrLinks() || audio.syncLinks() || le.liveLinks(); }
  uint32_t turn(bool work = false)
  {
    const uint32_t ms = poll.step(max, work, linksLive(), now);
    now += ms;
    return ms;
  }
  uint32_t idle(unsigned n)
  {
    uint32_t ms = 0;
    for (unsigned i = 0; i < n; ++i) ms = turn();
    return ms;
  }
  // controller events (packet without the H4 indicator: code, length, parameters)
  void event(const std::vector<uint8_t> &ev)
  {
    audio.onController(kH4Event, ev.data(), ev.size());
    le.onEvent(ev.data(), ev.size(), now);
  }
  static std::vector<uint8_t> aclConnected(uint16_t h)
  {
    std::vector<uint8_t> e = {0x03, 11, 0, uint8_t(h), uint8_t(h >> 8), 1, 2, 3, 4, 5, 6, 0x01, 0};
    return e;
  }
  static std::vector<uint8_t> syncConnected(uint16_t h)
  {
    std::vector<uint8_t> e = {0x2c, 17, 0, uint8_t(h), uint8_t(h >> 8), 1, 2, 3, 4, 5, 6, 0x02, 6, 2, 60, 0, 60, 0, 0x03};
    return e;
  }
  static std::vector<uint8_t> leConnected(uint16_t h)
  {
    std::vector<uint8_t> e = {0x3e, 19, 0x01, 0, uint8_t(h), uint8_t(h >> 8), 1};
    e.resize(21, 0);
    return e;
  }
  static std::vector<uint8_t> disconnected(uint16_t h) { return {0x05, 4, 0, uint8_t(h), uint8_t(h >> 8), 0x13}; }
};

void idleLadder()
{
  Worker w;
  CHECK(!w.linksLive());
  CHECK(w.idle(49) == 1);
  CHECK(w.idle(1) == 2);
  CHECK(w.idle(50) == 4);
  CHECK(w.idle(50) == 8);
  CHECK(w.idle(50) == 10);
  CHECK(w.idle(1000) == 10);
  CHECK(w.poll.backoffs == 4);
}

void linkKeepsItFast(const char *what, const std::vector<uint8_t> &up, const std::vector<uint8_t> &down)
{
  Worker w;
  w.idle(250);
  CHECK(w.poll.cur == 10);
  w.event(up);
  CHECK(w.linksLive());
  CHECK(w.turn() == 1);   // the very next turn is fast again, with no packet found
  CHECK(w.poll.resets == 1);
  // as long as the link exists no quiet period backs it off, however long and however empty
  bool fast = true;
  for (unsigned i = 0; i < 20000; ++i) fast = fast && w.turn() == 1;
  CHECK(fast);
  CHECK(w.poll.backoffs == 4);   // no new transition up since the idle climb
  // the link goes: the quiet count starts from zero
  w.event(down);
  CHECK(!w.linksLive());
  CHECK(w.idle(49) == 1);
  CHECK(w.idle(1) == 2);
  if (failures) std::printf("(%s)\n", what);
}

void severalLinks()
{
  Worker w;
  w.event(Worker::aclConnected(0x10));
  w.event(Worker::syncConnected(0x10));   // a call or an A2DP-companion link on the same handle
  w.event(Worker::leConnected(0x21));
  CHECK(w.audio.bredrLinks() == 1 && w.audio.syncLinks() == 1 && w.le.liveLinks() == 1);
  w.event(Worker::disconnected(0x10));    // frees the ACL and the synchronous one on that handle
  CHECK(w.linksLive());                   // the LE link is still there
  CHECK(w.idle(10000) == 1);
  w.event(Worker::disconnected(0x21));
  CHECK(!w.linksLive());
  CHECK(w.idle(50) == 2);
}

void resetForgetsLinks()
{
  Worker w;
  w.event(Worker::leConnected(0x21));
  CHECK(w.linksLive());
  // HCI Reset complete (the driver calls fLeReady.reset(); the audio tracker resets itself on the same event)
  std::vector<uint8_t> resetDone = {0x0e, 4, 1, 0x03, 0x0c, 0};
  w.event(resetDone);
  w.le.reset();
  CHECK(!w.linksLive());
}

void workAndKick()
{
  Worker w;
  w.idle(250);
  CHECK(w.poll.cur == 10);
  // bytes on the wire (a packet found by the poll): fast at once
  CHECK(w.turn(true) == 1);
  CHECK(w.poll.cur == 1 && w.poll.resets == 1);
  // a write from above (transportWake): the sleep is skipped and the next turn is fast
  w.idle(250);
  CHECK(w.poll.cur == 10);
  w.poll.kick();
  CHECK(w.poll.kickedSince());
  CHECK(w.turn() == 1);
}

void sysctlMidRun()
{
  Worker w;
  w.idle(250);
  CHECK(w.poll.cur == 10);
  w.max = 0;                  // machdep.piano_bt_poll_backoff=0: today's fixed 1 ms, at once
  CHECK(w.turn() == 1);
  CHECK(w.idle(1000) == 1);
  w.max = 5;                  // on again, lower
  CHECK(w.idle(500) == 5);
  w.max = 10;
  CHECK(w.idle(100) == 10);
}

void darkIdleWake()
{
  Worker w;
  CHECK(idleWait(false, true, false, true, true, true) == IdleWait::poll);
  CHECK(idleWait(true, false, false, true, true, true) == IdleWait::poll);
  CHECK(idleWait(true, true, false, false, false, false) == IdleWait::host);
  CHECK(idleWait(true, true, false, true, false, false) == IdleWait::poll);
  CHECK(idleWait(true, true, false, true, true, false) == IdleWait::probe);
  CHECK(kRxWakeProbeMs == 50);
  CHECK(idleWait(true, true, false, true, true, true) == IdleWait::uart);
  // A host write makes the turn busy. A UART wake can bring a link, which
  // keeps the next turn fast even if it found no more bytes.
  w.poll.kick();
  CHECK(w.poll.kickedSince());
  CHECK(idleWait(true, true, true, true, true, true) == IdleWait::poll);
  CHECK(w.turn(true) == 1);
  const std::vector<uint8_t> links[] = {Worker::aclConnected(0x32), Worker::syncConnected(0x32), Worker::leConnected(0x32)};
  for (const auto &up : links) {
    w.event(up);
    CHECK(idleWait(true, true, w.linksLive(), true, true, true) == IdleWait::poll);
    CHECK(w.turn() == 1);
    w.event(Worker::disconnected(0x32));
    CHECK(idleWait(true, true, w.linksLive(), true, true, true) == IdleWait::uart);
  }
  CHECK(idleWait(false, true, w.linksLive(), true, true, true) == IdleWait::poll);
}
}  // namespace

int main()
{
  idleLadder();
  linkKeepsItFast("br/edr acl", Worker::aclConnected(0x10), Worker::disconnected(0x10));
  linkKeepsItFast("sync", Worker::syncConnected(0x11), Worker::disconnected(0x11));
  linkKeepsItFast("le", Worker::leConnected(0x22), Worker::disconnected(0x22));
  severalLinks();
  resetForgetsLinks();
  workAndKick();
  sysctlMidRun();
  darkIdleWake();
  if (failures) {
    std::printf("poll_backoff_bt_host: %d failure(s)\n", failures);
    return 1;
  }
  std::puts("poll_backoff_bt_host: all passed");
  return 0;
}
