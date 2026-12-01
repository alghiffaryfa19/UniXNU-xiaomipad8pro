// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, Leo Zhang. All rights reserved.
// Host test of PianoPollBackoff.h: the ladder, the resets, the holds, the switch changed mid-run, the counters.
#include <stdio.h>
#include <stdlib.h>
#include <thread>
#include "PianoPollBackoff.h"

static int failures;
#define CHECK(c) do { if (!(c)) { ++failures; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// n idle turns at the interval the loop is told; returns the last interval given. Time advances by the interval slept.
static uint64_t gNow = 1000;
static uint32_t idle(PianoPollBackoff &b, uint32_t max, unsigned n)
{
  uint32_t ms = b.cur;
  for (unsigned i = 0; i < n; ++i) {
    ms = b.step(max, false, false, gNow);
    gNow += ms;
  }
  return ms;
}

static void ladder()
{
  PianoPollBackoff b;
  b.init(2);
  CHECK(b.cur == 2 && !b.backedOff());
  // the first 49 quiet turns stay at 2; the 50th doubles
  CHECK(idle(b, 20, 49) == 2);
  CHECK(idle(b, 20, 1) == 4);
  CHECK(b.backoffs == 1);
  CHECK(idle(b, 20, 49) == 4);
  CHECK(idle(b, 20, 1) == 8);
  CHECK(idle(b, 20, 50) == 16);
  CHECK(idle(b, 20, 50) == 20);   // 32 would pass the max: capped
  CHECK(b.backoffs == 4);
  CHECK(idle(b, 20, 5000) == 20);   // stays; no further transitions
  CHECK(b.backoffs == 4 && b.resets == 0);
  CHECK(b.backedOff());
}

static void ladderBt()
{
  PianoPollBackoff b;
  b.init(1);
  CHECK(idle(b, 10, 50) == 2);
  CHECK(idle(b, 10, 50) == 4);
  CHECK(idle(b, 10, 50) == 8);
  CHECK(idle(b, 10, 50) == 10);
  CHECK(idle(b, 10, 500) == 10);
}

static void resets()
{
  PianoPollBackoff b;
  b.init(2);
  idle(b, 20, 250);
  CHECK(b.cur == 20);
  // work found: back to fast at once, one transition
  CHECK(b.step(20, true, false, gNow) == 2);
  CHECK(b.resets == 1 && b.quiet == 0);
  // and the climb starts again from the beginning
  CHECK(idle(b, 20, 49) == 2);
  CHECK(idle(b, 20, 1) == 4);
  // a work turn at the fast rate is not a transition
  PianoPollBackoff c;
  c.init(2);
  CHECK(c.step(20, true, false, gNow) == 2);
  CHECK(c.resets == 0);
  // work in the middle of a quiet stretch restarts the count
  idle(c, 20, 40);
  c.step(20, true, false, gNow);
  CHECK(idle(c, 20, 49) == 2);
  CHECK(idle(c, 20, 1) == 4);
}

static void kicks()
{
  PianoPollBackoff b;
  b.init(1);
  idle(b, 10, 200);
  CHECK(b.cur == 10);
  b.kick();                      // a frame or command from above
  CHECK(b.kickedSince());        // the loop skips its sleep
  CHECK(b.step(10, false, false, gNow) == 1);
  CHECK(!b.kickedSince());
  CHECK(b.resets == 1);
  // a kick between step() and the sleep is still seen by the next step
  b.kick();
  CHECK(b.kickedSince());
  CHECK(b.step(10, false, false, gNow) == 1);
  // kicks from another thread are all counted
  PianoPollBackoff c;
  c.init(2);
  std::thread t1([&] { for (int i = 0; i < 1000; ++i) c.kick(); });
  std::thread t2([&] { for (int i = 0; i < 1000; ++i) c.kick(); });
  t1.join();
  t2.join();
  CHECK(c.kicks() == 2000);
}

static void holds()
{
  PianoPollBackoff b;
  b.init(2);
  // a hold (scan, join, key exchange, live link) never lets the interval leave the base, however long it lasts
  for (unsigned i = 0; i < 10000; ++i) CHECK(b.step(20, false, true, gNow += 2) == 2);
  CHECK(b.backoffs == 0 && b.resets == 0);
  // backed off, then a hold starts: fast at once
  idle(b, 20, 250);
  CHECK(b.cur == 20);
  CHECK(b.step(20, false, true, gNow) == 2);
  CHECK(b.resets == 1);
  // the hold ends: the quiet count starts from zero, not from where it was
  CHECK(idle(b, 20, 49) == 2);
  CHECK(idle(b, 20, 1) == 4);
}

static void liveSwitch()
{
  PianoPollBackoff b;
  b.init(2);
  // off: today's fixed interval, however quiet
  CHECK(idle(b, 0, 1000) == 2);
  CHECK(b.backoffs == 0);
  // turned on mid-run
  CHECK(idle(b, 20, 200) == 20);
  // lowered mid-run: cut down to the new max at once, no work needed
  CHECK(b.step(8, false, false, gNow) == 8);
  CHECK(b.resets == 1);
  CHECK(idle(b, 8, 100) == 8);
  // raised mid-run: the next quiet stretch climbs
  CHECK(idle(b, 20, 49) == 8);
  CHECK(idle(b, 20, 1) == 16);
  // turned off while backed off: back to the fast interval at once
  CHECK(b.step(0, false, false, gNow) == 2);
  CHECK(b.cur == 2 && b.resets == 2);
  CHECK(idle(b, 0, 500) == 2);
  // a max below the base never goes below the base; a huge one is capped
  PianoPollBackoff c;
  c.init(2);
  CHECK(idle(c, 1, 500) == 2);
  PianoPollBackoff d;
  d.init(1);
  CHECK(idle(d, 100000, 100000) == PianoPollBackoff::kCapMs);
}

static void rate()
{
  PianoPollBackoff b;
  b.init(1);
  uint64_t t = 5000;
  for (unsigned i = 0; i < 3000; ++i) b.step(0, false, false, t += 1);   // 1000 turns a second
  CHECK(b.perSecond >= 900 && b.perSecond <= 1100);
  PianoPollBackoff c;
  c.init(2);
  t = 5000;
  for (unsigned i = 0; i < 20000; ++i) t += c.step(20, false, false, t);
  CHECK(c.perSecond >= 45 && c.perSecond <= 55);   // 20 ms: 50 a second
  CHECK(c.turns == 20000);
}

int main()
{
  ladder();
  ladderBt();
  resets();
  kicks();
  holds();
  liveSwitch();
  rate();
  if (failures) {
    fprintf(stderr, "poll_backoff_host: %d failure(s)\n", failures);
    return 1;
  }
  puts("poll_backoff_host: ok");
  return 0;
}
