// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests of CriticalBattery.h: the orderly shutdown at critical battery. Thresholds (charge, pack voltage, either), the 60 s and
// three-reading confirmation, the band above a limit (no count, no reset), resets (above, a missing reading), never on external
// power (and a cancel of a request still in its grace), duplicate readings in one cycle, the hold for the dark wake, the battery
// check's period, the live limits' bounds.
#include <cstdio>
#include "CriticalBattery.h"

using namespace pianopower;

static int failures, checks;
#define CHECK(cond, ...) do { ++checks; if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); \
  std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

static CritReading rd(uint64_t t, unsigned pct, unsigned mv, bool external = false, bool known = true)
{
  CritReading r;
  r.known = known; r.external = external; r.pct = pct; r.mv = mv; r.nowMs = t;
  return r;
}

// Feed readings every PERIOD ms from T0 for N readings; returns the step at which shutdown came (-1 none).
static int feed(CritWatch &w, const CritLimits &l, uint64_t t0, uint64_t period, int n, unsigned pct, unsigned mv,
                bool external = false)
{
  const char *why = "";
  for (int i = 0; i < n; ++i)
    if (w.step(l, true, rd(t0 + uint64_t(i) * period, pct, mv, external), &why) == CritAction::shutdown) return i;
  return -1;
}

static void testAboveNever()
{
  CritLimits l;
  CritWatch w;
  CHECK(feed(w, l, 0, 30000, 200, 50, 3800) == -1, "50 %% shut down");
  CHECK(feed(w, l, 0, 30000, 200, 4, 3600) == -1, "4 %% shut down (above 3)");
  CHECK(w.phase() == CritPhase::idle && !w.holding(), "idle");
}

static void testChargeLimit()
{
  CritLimits l;
  CritWatch w;
  const char *why = "";
  CHECK(w.step(l, true, rd(0, 3, 3600), &why) == CritAction::hold, "first below: hold");
  CHECK(w.step(l, true, rd(30000, 3, 3600), &why) == CritAction::none, "30 s: confirming");
  CHECK(w.step(l, true, rd(59999, 3, 3600), &why) == CritAction::none, "59.999 s: not yet");
  CHECK(w.step(l, true, rd(60000, 3, 3600), &why) == CritAction::shutdown, "60 s, 4 readings: shutdown (%s)", why);
  CHECK(w.phase() == CritPhase::asked && w.holding(), "asked, still held");
  CHECK(w.step(l, true, rd(90000, 2, 3600), &why) == CritAction::none, "asked once only");
  CHECK(w.asks() == 1, "asks %u", w.asks());
}

static void testVoltageLimit()
{
  CritLimits l;
  CritWatch w;
  // a gauge that still says 12 % while the lower pack sits at 3.33 V
  CHECK(feed(w, l, 0, 30000, 3, 12, 3330) == 2, "voltage: shutdown at the third reading (60 s)");
  CritWatch v;
  CHECK(feed(v, l, 0, 30000, 10, 12, 3351) == -1, "3351 mV: none");
  CritWatch u;
  CHECK(feed(u, l, 0, 30000, 10, 12, 0) == -1, "voltage unknown: no voltage criterion");
  CritLimits nomv; nomv.mv = 0;
  CritWatch z;
  CHECK(feed(z, nomv, 0, 30000, 10, 12, 3100) == -1, "voltage criterion off");
  CritLimits nopct; nopct.pct = 0;
  CritWatch y;
  CHECK(feed(y, nopct, 0, 30000, 10, 0, 3700) == -1, "charge criterion off: 0 %% but 3.7 V");
}

static void testMinReadings()
{
  CritLimits l;
  CritWatch w;
  // only two readings 60 s apart: the time is there, the third reading is not
  const char *why = "";
  w.step(l, true, rd(0, 2, 3300), &why);
  CHECK(w.step(l, true, rd(60000, 2, 3300), &why) == CritAction::none, "two readings: no shutdown");
  CHECK(w.step(l, true, rd(70000, 2, 3300), &why) == CritAction::shutdown, "third: shutdown");
  // duplicates inside one cycle count once
  CritWatch d;
  d.step(l, true, rd(0, 2, 3300), &why);
  d.step(l, true, rd(10, 2, 3300), &why);
  d.step(l, true, rd(20, 2, 3300), &why);
  CHECK(d.readings() == 1, "duplicates counted: %u", d.readings());
  CHECK(d.step(l, true, rd(60000, 2, 3300), &why) == CritAction::none, "dups + one: still 2 readings");
}

static void testResetAbove()
{
  CritLimits l;
  CritWatch w;
  const char *why = "";
  w.step(l, true, rd(0, 3, 3600), &why);
  w.step(l, true, rd(30000, 3, 3600), &why);
  CHECK(w.step(l, true, rd(45000, 10, 3800), &why) == CritAction::release, "clearly above: release");
  CHECK(w.phase() == CritPhase::idle && !w.holding(), "reset");
  CHECK(w.step(l, true, rd(60000, 3, 3600), &why) == CritAction::hold, "a new episode holds again");
  CHECK(w.step(l, true, rd(90000, 3, 3600), &why) == CritAction::none && w.step(l, true, rd(119999, 3, 3600), &why) ==
        CritAction::none, "the new episode's 60 s count from its start");
  CHECK(w.step(l, true, rd(120000, 3, 3600), &why) == CritAction::shutdown, "then shutdown");
  CHECK(w.episodes() == 2, "episodes %u", w.episodes());
}

static void testBand()
{
  CritLimits l;
  CritWatch w;
  const char *why = "";
  w.step(l, true, rd(0, 3, 3600), &why);
  // 4-5 % (band): neither counts nor resets
  CHECK(w.step(l, true, rd(30000, 4, 3600), &why) == CritAction::none && w.phase() == CritPhase::below, "band kept the episode");
  CHECK(w.step(l, true, rd(60000, 5, 3600), &why) == CritAction::none, "band at 60 s: no shutdown (last reading not below)");
  CHECK(w.readings() == 1, "band counted: %u", w.readings());
  CHECK(w.step(l, true, rd(70000, 3, 3600), &why) == CritAction::none, "below again: 2 readings");
  CHECK(w.step(l, true, rd(80000, 3, 3600), &why) == CritAction::shutdown, "third below reading after 60 s: shutdown");
  // the band alone never starts an episode
  CritWatch b;
  CHECK(feed(b, l, 0, 30000, 50, 5, 3440) == -1 && b.phase() == CritPhase::idle && !b.holding(), "band only");
  // 6 % is above the band (3 + 2): reset
  CritWatch c;
  c.step(l, true, rd(0, 3, 3600), &why);
  CHECK(c.step(l, true, rd(30000, 6, 3600), &why) == CritAction::release, "6 %%: reset");
  // voltage band 3351..3450
  CritWatch v;
  v.step(l, true, rd(0, 30, 3340), &why);
  CHECK(v.step(l, true, rd(30000, 30, 3450), &why) == CritAction::none && v.phase() == CritPhase::below, "mv band kept");
  CHECK(v.step(l, true, rd(60000, 30, 3451), &why) == CritAction::release, "3451 mV: reset");
}

static void testUnknownResets()
{
  CritLimits l;
  CritWatch w;
  const char *why = "";
  w.step(l, true, rd(0, 2, 3300), &why);
  w.step(l, true, rd(30000, 2, 3300), &why);
  CHECK(w.step(l, true, rd(45000, 0, 0, false, false), &why) == CritAction::release, "missing reading: reset");
  CHECK(feed(w, l, 50000, 30000, 2, 2, 3300) == -1, "restarted: not yet");
  // a 0 % glitch (implausible, so unknown) never shuts down alone
  CritWatch g;
  for (int i = 0; i < 20; ++i) {
    CHECK(g.step(l, true, rd(uint64_t(i) * 30000, 0, 0, false, i % 2 == 0), &why) != CritAction::shutdown, "glitches %d", i);
  }
}

static void testNeverOnExternal()
{
  CritLimits l;
  CritWatch w;
  CHECK(feed(w, l, 0, 30000, 100, 0, 3000, true) == -1, "0 %%, 3.0 V on external power: shut down");
  CHECK(w.phase() == CritPhase::idle && !w.holding(), "external: idle");
  // plugged in during the confirmation: released
  CritWatch c;
  const char *why = "";
  c.step(l, true, rd(0, 2, 3300), &why);
  CHECK(c.step(l, true, rd(30000, 2, 3300, true), &why) == CritAction::release, "plugged: release");
  // plugged in after the request: cancel (the kernel's grace)
  CritWatch a;
  feed(a, l, 0, 30000, 3, 2, 3300);
  CHECK(a.phase() == CritPhase::asked, "asked");
  CHECK(a.step(l, true, rd(100000, 2, 3300, true), &why) == CritAction::cancel && !a.holding(), "plugged after: cancel");
  CHECK(a.cancels() == 1, "cancels");
  // unplugged again, still empty: a new request after a new confirmation
  CHECK(feed(a, l, 200000, 30000, 3, 2, 3300) == 2 && a.asks() == 2, "a second request after the cancel");
}

static void testOff()
{
  CritLimits l;
  CritWatch w;
  const char *why = "";
  w.step(l, true, rd(0, 2, 3300), &why);
  CHECK(w.holding(), "held");
  CHECK(w.step(l, false, rd(30000, 2, 3300), &why) == CritAction::release && !w.holding(), "switched off: release");
  for (int i = 0; i < 10; ++i) CHECK(w.step(l, false, rd(uint64_t(i) * 30000, 0, 3000), &why) == CritAction::none, "off %d", i);
  // switched off after the request: cancel
  CritWatch a;
  feed(a, l, 0, 30000, 3, 2, 3300);
  CHECK(a.phase() == CritPhase::asked, "asked before the switch-off");
  CHECK(a.step(l, false, rd(100000, 2, 3300), &why) == CritAction::cancel && !a.holding() && a.phase() == CritPhase::idle,
        "switched off after the request: cancel");
}

static void testPeriodAndBounds()
{
  CHECK(critCheckPeriod(true, false, 1800) == 1800, "battery: 1800");
  CHECK(critCheckPeriod(true, true, 1800) == 0, "external: none");
  CHECK(critCheckPeriod(false, false, 1800) == 0, "off: none");
  CHECK(critPctValid(0) && critPctValid(3) && critPctValid(20) && !critPctValid(21) && !critPctValid(-1), "pct bounds");
  CHECK(critMvValid(0) && critMvValid(3000) && critMvValid(3350) && critMvValid(3700) && !critMvValid(2999) &&
        !critMvValid(3701), "mv bounds");
  CritLimits l;
  CHECK(l.pct == 3 && l.mv == 3350 && l.confirmMs == 60000 && l.minReadings == 3, "defaults");
  for (unsigned a = 0; a <= 4; ++a) CHECK(critActionName(CritAction(a))[0] != '?', "name %u", a);
}

int main()
{
  testAboveNever();
  testChargeLimit();
  testVoltageLimit();
  testMinReadings();
  testResetAbove();
  testBand();
  testUnknownResets();
  testNeverOnExternal();
  testOff();
  testPeriodAndBounds();
  std::printf("critical_host: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
