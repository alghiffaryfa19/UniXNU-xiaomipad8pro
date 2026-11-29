// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the associated Wi-Fi loop's idle back-off (PianoWifi.cpp pollTurn/pollSleep around PianoPollBackoff.h) on a model
// of the loop in simulated time: base 2 ms, max 20 ms (the suggested setting). It checks the numbers the design note quotes: the
// idle wake-up rate falls from 500 to 50 a second; the first received frame after an idle stretch waits at most the max; a frame
// queued from above (the kick) waits no longer than a fast poll; a scan, a join or a key exchange never backs off; traffic keeps
// the loop fast; the switch changed mid-run takes effect at the next turn.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../include poll_backoff_wifi_host.cpp
#include "PianoPollBackoff.h"
#include <cstdio>
#include <vector>

static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

namespace {
struct Loop {
  PianoPollBackoff poll;
  uint32_t max = 20;
  bool hold = false;               // a scan, a join, a key exchange, a block-ack step ...
  uint64_t now = 0;                // ms
  uint64_t rxAt = ~0ull;           // when the chip puts a frame on the ring (the chip does not tell us)
  uint64_t kickAt = ~0ull;         // when en0 queues a frame and wakes the loop
  uint64_t rxSeen = ~0ull, kickSeen = ~0ull;
  Loop() { poll.init(2); }
  // One turn, then the sleep; returns when the turn ran. The loop sees a frame whose arrival time is <= now.
  void run(uint64_t until)
  {
    while (now < until) {
      const bool rx = rxAt <= now && rxSeen == ~0ull;
      if (rx) rxSeen = now;
      if (kickAt <= now && kickSeen == ~0ull) {
        poll.kick();
        kickSeen = now;
      }
      const uint32_t ms = poll.step(max, rx || (kickSeen == now), hold, now);
      // the sleep: ends early for a kick that arrives during it, only when backed off (the switch on)
      uint64_t wake = now + ms;
      if (max && kickAt > now && kickAt < wake && kickSeen == ~0ull) wake = kickAt;
      now = wake;
    }
  }
};
}  // namespace

int main()
{
  {
    // idle: 500 wake-ups a second fixed, 50 a second backed off
    Loop a;
    a.max = 0;
    a.run(10000);
    CHECK(a.poll.perSecond >= 480 && a.poll.perSecond <= 520);
    Loop b;
    b.run(10000);
    CHECK(b.poll.cur == 20);
    CHECK(b.poll.perSecond >= 45 && b.poll.perSecond <= 55);
    CHECK(b.poll.backoffs == 4 && b.poll.resets == 0);
  }
  {
    // the first received frame after an idle stretch: seen within the max, then the loop is fast again
    for (uint64_t offset = 0; offset < 40; ++offset) {
      Loop l;
      l.run(5000);
      l.rxAt = l.now + offset;
      l.run(l.now + 100);
      CHECK(l.rxSeen != ~0ull && l.rxSeen - l.rxAt <= 20);
      CHECK(l.poll.resets == 1);
    }
    Loop l;
    l.run(5000);
    l.rxAt = l.now + 3;
    l.run(l.now + 60);
    CHECK(l.poll.cur == 2 || l.poll.cur == 4);   // fast again at once, then the climb restarts
  }
  {
    // a frame queued from above: no delay beyond the kick (the sleep ends at once and the turn sees it)
    for (uint64_t offset = 1; offset < 60; offset += 3) {
      Loop l;
      l.run(5000);
      l.kickAt = l.now + offset;
      l.run(l.now + 100);
      CHECK(l.kickSeen == l.kickAt);
      CHECK(l.poll.resets == 1);
    }
  }
  {
    // a scan or a join in flight: held at 2 ms for as long as it lasts
    Loop l;
    l.hold = true;
    l.run(20000);
    CHECK(l.poll.cur == 2 && l.poll.backoffs == 0);
    l.hold = false;
    l.run(l.now + 5000);
    CHECK(l.poll.cur == 20);
    l.hold = true;   // a scan begins
    l.run(l.now + 10);
    CHECK(l.poll.cur == 2);
  }
  {
    // steady traffic (a frame every 5 ms): never backs off
    Loop l;
    for (uint64_t t = 0; t < 20000; t += 5) {
      l.rxAt = t;
      l.rxSeen = ~0ull;
      l.run(t + 5);
    }
    CHECK(l.poll.cur == 2 && l.poll.backoffs == 0);
  }
  {
    // the switch changed mid-run
    Loop l;
    l.run(5000);
    CHECK(l.poll.cur == 20);
    l.max = 0;
    l.run(l.now + 4);
    CHECK(l.poll.cur == 2);
    l.max = 8;
    l.run(l.now + 5000);
    CHECK(l.poll.cur == 8);
  }
  if (failures) {
    std::printf("poll_backoff_wifi_host: %d failure(s)\n", failures);
    return 1;
  }
  std::puts("poll_backoff_wifi_host: all passed");
  return 0;
}
