// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of PianoDpu's idle refresh (DpuIdle.h): the decision engine (idle -> low -> frame/burst -> 120, input wake, display
// off -> dark -> on before the backlight, live setting changes mid-state, deep idle, failure), the rate clock, M3's runtime
// transaction over the 120 Hz VFP family on the timed register model (DpuModeSwitch.h vfpFamily), and the flip latch timeout.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. dpu_idle_host.cpp -o /tmp/dpu_idle_host && /tmp/dpu_idle_host
#include "DpuIdle.h"
#include "DpuModeSwitch.h"
#include "DpuFlip.h"
#include "dpu_model.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

using namespace pianodpu;
using namespace pianodpu::slices;
namespace m = pianodpu::modes;
using idle::Controller;
using idle::Reason;

namespace {

unsigned checks, failures;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; std::printf("FAIL line %d: %s\n", __LINE__, #expr); } } while (0)

idle::Settings settings(unsigned bits, unsigned idleHz = 60, unsigned darkHz = 30, uint32_t idleMs = 1100, uint32_t deepMs = 0)
{
  idle::Settings s;
  s.bits = bits;
  s.idleHz = idleHz;
  s.darkHz = darkHz;
  s.idleMs = idleMs;
  s.deepMs = deepMs;
  return s;
}

void family()
{
  const unsigned good[] = {120, 110, 100, 80, 60, 50, 48, 40, 30, 25, 24, 20, 15, 12, 10};
  for (unsigned hz : good) {
    CHECK(m::vfpRate(hz) && idle::validRate(hz));
    const Mode fm = m::familyMode(hz);
    CHECK(fm.hz == hz && modeHtotal(fm) == modeHtotal(kModes[1]) && fm.b2 == 0x91 && fm.b3 == 0x40);
    CHECK(uint64_t(modeVtotal(fm)) * hz == m::kFamilyLinesPerSecond);
  }
  for (unsigned hz : {0u, 9u, 29u, 90u, 121u, 144u, 1000u}) CHECK(!m::vfpRate(hz) && !m::familyMode(hz).hz);
  CHECK(idle::valid(settings(7)) && idle::valid(settings(15)) && !idle::valid(settings(16)) && !idle::valid(settings(3, 90)) && !idle::valid(settings(3, 60, 29)));
  CHECK(!idle::valid(settings(3, 60, 30, 99)) && idle::valid(settings(3, 60, 30, 100)) && !idle::valid(settings(3, 60, 30, 1100, 600001)));
}

// ------------------------------------------------------------------------------------------------- the decision engine
void unarmedAndOff()
{
  Controller c;
  c.configure(settings(3));
  CHECK(c.decide(5000).hz == 120 && c.decide(5000).why == Reason::off);   // not armed: nothing lowered before the mode contract
  c.arm(1000);
  CHECK(c.decide(1500).hz == 120 && c.decide(1500).nextMs == 2100);
  CHECK(c.decide(2100).hz == 60 && c.decide(2100).why == Reason::idle);
  c.configure(settings(0));
  CHECK(c.decide(2100).hz == 120 && c.decide(2100).nextMs == 0);
}

void idleLowBurstHigh()
{
  Controller c;
  c.configure(settings(2));
  c.arm(0);
  CHECK(!c.frame(500));            // at 120 a frame raises nothing; it restarts the timer
  CHECK(c.decide(1500).hz == 120 && c.decide(1500).nextMs == 1600 && c.decide(1500).why == Reason::frame);
  CHECK(c.decide(1600).hz == 60);
  c.applied(60);
  CHECK(c.frame(3000));            // the first new frame at 60: raise now
  auto d = c.decide(3000);
  CHECK(d.hz == 120 && d.why == Reason::frame && d.nextMs == 4100);
  c.applied(120);
  CHECK(c.decide(4100).hz == 60);
  c.applied(60);
  CHECK(c.input(5000));            // an input report at 60: raise
  d = c.decide(5000);
  CHECK(d.hz == 120 && d.why == Reason::input && d.nextMs == 6100);
  c.applied(120);
  CHECK(!c.input(5500) && c.decide(6100).hz == 120 && c.decide(6600).hz == 60);
  CHECK(c.frames() == 2 && c.inputs() == 2);
}

void burstRule()
{
  Controller c;
  c.configure(settings(2 | 4));
  c.arm(0);
  CHECK(c.decide(1100).hz == 60);
  c.applied(60);
  CHECK(!c.frame(2000));                       // a lone frame (a cursor blink) keeps the low rate
  CHECK(c.decide(2000).hz == 60);
  CHECK(!c.frame(2600));                       // 600 ms later: still no burst
  CHECK(c.frame(2700));                        // two frames within 250 ms: a burst
  CHECK(c.decide(2700).hz == 120 && c.decide(2700).nextMs == 3800);
  c.applied(120);
  CHECK(!c.frame(3300) && c.decide(3800).hz == 60);   // lone frames at 120 do not hold it either
}

void deepIdle()
{
  Controller c;
  c.configure(settings(2, 20, 30, 1100, 5000));
  c.arm(0);
  CHECK(c.decide(1099).hz == 120);
  auto d = c.decide(1100);
  CHECK(d.hz == 60 && d.nextMs == 6100);
  CHECK(c.decide(6100).hz == 20 && c.decide(6100).why == Reason::deep);
  c.configure(settings(2, 60, 30, 1100, 5000));   // deep with a target of 60 or more: straight to it
  CHECK(c.decide(1100).hz == 60 && c.decide(1100).nextMs == 0);
}

void darkThenOnBeforeBacklight()
{
  Controller c;
  c.configure(settings(1));
  c.arm(0);
  CHECK(c.decide(10000).hz == 120);    // bit 0 alone: lit static stays at 120
  CHECK(c.display(false, 20000));      // display off: wake the worker
  CHECK(c.decide(20000).hz == 30 && c.decide(20000).why == Reason::dark);
  c.applied(30);
  CHECK(!c.frame(20500) && c.decide(20500).hz == 30);   // a frame while dark does not raise
  CHECK(c.input(21000));               // a key while dark (it will wake the display): 120 for idleMs
  CHECK(c.decide(21000).hz == 120 && c.decide(21000).nextMs == 22100);
  c.applied(120);
  CHECK(c.decide(22100).hz == 30);
  c.applied(30);
  CHECK(c.display(true, 30000));       // display on: raise, the caller waits for it before the backlight
  CHECK(c.decide(30000).hz == 120 && c.decide(30000).why == Reason::displayOn);
  c.applied(120);
  CHECK(!c.display(true, 30001) && c.decide(60000).hz == 120);

  Controller both;
  both.configure(settings(3, 48, 20));
  both.arm(0);
  CHECK(both.decide(1100).hz == 48);
  both.applied(48);
  CHECK(both.display(false, 2000) && both.decide(2000).hz == 20);
  both.applied(20);
  CHECK(both.display(true, 9000) && both.decide(9000).hz == 120 && both.decide(9000).nextMs == 10100);
  both.applied(120);
  CHECK(both.decide(10100).hz == 48);

  Controller staticOnly;   // bit 1 alone: dark is just static (no frames), display on is activity
  staticOnly.configure(settings(2));
  staticOnly.arm(0);
  staticOnly.applied(60);
  CHECK(!staticOnly.display(false, 5000) && staticOnly.decide(5000).hz == 60);
  CHECK(staticOnly.display(true, 8000) && staticOnly.decide(8000).hz == 120);
}

void darkIdleMode()
{
  // piano-dark-idle bit 0: with the user's bits 0 the dark state runs at the family floor, input while dark does not raise, the
  // display coming on does (before the backlight); the user's settings stay as they were.
  Controller c;
  c.configure(settings(0));
  c.arm(0);
  CHECK(c.decide(1000).hz == 120 && c.decide(1000).why == Reason::off);
  c.setDarkIdle(true);
  CHECK(c.darkIdle() && c.bits() == idle::kBitDark && c.darkHz() == idle::kDarkIdleHz && idle::validRate(idle::kDarkIdleHz));
  CHECK(c.decide(1000).hz == 120);      // lit: the mode changes nothing
  CHECK(c.display(false, 2000));        // display off: wake the worker
  CHECK(c.decide(2000).hz == 10 && c.decide(2000).why == Reason::dark);
  c.applied(10);
  CHECK(!c.frame(2100) && c.decide(2100).hz == 10);
  c.input(2200);                        // a key while dark: no raise in the mode (the display-on call raises)
  CHECK(c.decide(2200).hz == 10);
  CHECK(c.display(true, 3000));         // display on: raise, before the backlight
  CHECK(c.decide(3000).hz == 120 && c.decide(3000).why == Reason::displayOn);
  c.applied(120);
  c.setDarkIdle(false);                 // the slot's lit report
  CHECK(c.settings().bits == 0 && c.settings().darkHz == 30 && c.bits() == 0 && c.darkHz() == 30);
  CHECK(c.decide(4000).hz == 120 && c.decide(4000).why == Reason::off);

  // the mode on top of the user's dark bit: 10 Hz instead of 30; cleared while dark: back to the user's 30 Hz
  Controller u;
  u.configure(settings(1));
  u.arm(0);
  u.display(false, 1000);
  CHECK(u.decide(1000).hz == 30);
  u.setDarkIdle(true);
  CHECK(u.decide(1100).hz == 10);
  u.applied(10);
  u.setDarkIdle(false);
  CHECK(u.decide(1200).hz == 30);
  u.input(1300);                        // the user's input rule again
  CHECK(u.decide(1300).hz == 120);

  // a failure still wins: 120 and off
  Controller f;
  f.configure(settings(0));
  f.arm(0);
  f.setDarkIdle(true);
  f.display(false, 10);
  f.disable();
  CHECK(f.decide(20).hz == 120 && f.decide(20).why == Reason::off);
  // unarmed: nothing lowered
  Controller n;
  n.setDarkIdle(true);
  n.display(false, 10);
  CHECK(n.decide(20).hz == 120);
}

void settingsMidState()
{
  Controller c;
  c.configure(settings(3));
  c.arm(0);
  c.applied(60);
  c.configure(settings(3, 30));                 // a lower floor while low: the next decision moves to it
  CHECK(c.decide(2000).hz == 30);
  c.configure(settings(3, 30, 30, 5000));       // a longer timer: back to 120 until the new deadline
  CHECK(c.decide(2000).hz == 120 && c.decide(2000).nextMs == 5000);
  c.display(false, 2500);
  c.configure(settings(3, 30, 10));             // a lower dark rate while dark
  CHECK(c.decide(2600).hz == 10);
  c.configure(settings(2, 30, 10));             // bit 0 cleared while dark: static rules
  CHECK(c.decide(2600).hz == 30);             // (the timer ran from the arm: display off is no activity)
  c.disable();                                  // a failure: 120 and off for the boot
  CHECK(c.broken() && c.decide(99999).hz == 120 && c.decide(99999).why == Reason::off);
}

void displayOnBound()
{
  // The display-on wait covers the up-switch's worst case from every family rate (checked against the model's below).
  CHECK(idle::displayOnWaitMs(120) == 150 && idle::displayOnWaitMs(60) == 150 && idle::displayOnWaitMs(30) == 150);
  CHECK(idle::displayOnWaitMs(10) >= 2 * m::frameBudgetUs(10) / 1000 + 2 * m::frameBudgetUs(120) / 1000);
  for (unsigned hz = 10; hz <= 120; ++hz)
    if (m::vfpRate(hz)) CHECK(idle::displayOnWaitMs(hz) * 1000 >= 2 * m::frameBudgetUs(hz) + 2 * m::frameBudgetUs(120) + 1200);
}

void failureRecordAndRearm()
{
  idle::Stats st;
  idle::Failure f;
  f.why = "frame counters disagree with the target cadence";
  f.outcome = idle::Outcome::rolledBack;
  f.from = 120;
  f.to = 30;
  f.milliHz = 29210;
  st.failed(f);
  static const char copy[] = "frame counters disagree with the target cadence";   // another pointer, the same reason
  f.why = copy;
  st.failed(f);
  f.why = "DSI TOTAL";
  f.outcome = idle::Outcome::unverified;
  st.failed(f);
  CHECK(st.failures == 3 && st.countsUsed == 2 && st.counts[0].n == 2 && st.counts[1].n == 1 && st.fail.outcome == idle::Outcome::unverified);
  CHECK(!strcmp(st.lastWhy, "DSI TOTAL") && st.fail.milliHz == 29210 && st.fail.to == 30);
  for (unsigned k = 0; k < 10; ++k) {
    static char names[10][8];
    snprintf(names[k], sizeof names[k], "r%u", k);
    f.why = names[k];
    st.failed(f);
  }
  CHECK(st.countsUsed == idle::Stats::kReasons && st.otherFailures == 4);
  CHECK(!strcmp(idle::outcomeName(idle::Outcome::rolledBack), "rolled-back"));

  Controller c;   // a failure, then a re-arm (the sysctl write) resumes the policy at once
  c.configure(settings(2, 30));
  c.arm(0);
  CHECK(c.decide(1100).hz == 30);
  c.disable();
  CHECK(c.decide(2000).hz == 120 && c.broken());
  c.rearm();
  CHECK(!c.broken() && c.decide(2000).hz == 30);
}

// The display-sleep transition with bits=3 (pw10-1723's step): a display-off notification while a lit idle down-switch is in
// flight, and a display-on while a dark down-switch is in flight. The controller only records the event; the worker finishes its
// transaction and the next decision moves on.
void displayDuringTransaction()
{
  Controller c;
  c.configure(settings(3, 30, 20));
  c.arm(0);
  auto d = c.decide(1100);
  CHECK(d.hz == 30 && d.why == Reason::idle);            // the worker starts 120 -> 30 (idle) ...
  CHECK(c.display(false, 1150));                         // ... the display goes off meanwhile: wake the worker again
  c.applied(30);                                         // the transaction commits
  d = c.decide(1210);
  CHECK(d.hz == 20 && d.why == Reason::dark);            // the next decision: the dark rate
  c.applied(20);
  CHECK(c.display(true, 5000));                          // display on while at the dark rate: raise
  CHECK(c.decide(5000).hz == 120 && c.decide(5000).why == Reason::displayOn);
  // display on while a dark down-switch is still in flight: when it commits the rate is low, the next decision raises
  Controller e;
  e.configure(settings(3, 30, 30));
  e.arm(0);
  e.applied(120);
  CHECK(e.display(false, 100) && e.decide(100).hz == 30);
  CHECK(!e.display(true, 120));                          // at 120 still (the switch not applied yet): nothing to raise
  e.applied(30);                                         // the dark switch commits after display-on
  CHECK(e.decide(130).hz == 120 && e.decide(130).why == Reason::displayOn);
}

void rateClock()
{
  idle::RateClock k;
  k.start(120, 1000);
  k.change(60, 3000);
  k.change(120, 3500);
  k.change(30, 4000);
  CHECK(k.ms(120, 5000) == 2500 && k.ms(60, 5000) == 500 && k.ms(30, 5000) == 1000);
  unsigned r[9];
  CHECK(k.rates(r, 9) == 3 && r[0] == 120 && r[1] == 60 && r[2] == 30);
  for (unsigned hz : {10u, 12u, 15u, 20u, 24u, 25u, 40u}) k.change(hz, 6000);
  CHECK(k.used() == 8 && k.otherMs() == 0);
  k.change(120, 7000);
  CHECK(k.otherMs() == 1000 && k.ms(40, 7000) == 0);
}

// ------------------------------------------------------------------------------------------------- the transaction
struct RuntimeIo : model::Dpu {
  uint64_t longestUs = 0;
  explicit RuntimeIo(unsigned fetchLines = 67) : model::Dpu(model::modeSwitchFixture())
  {
    for (unsigned i = 1; i <= 2; ++i) {
      intf[i].fetch = regs[intfReg(i, kIntfProgFetch)] = (2310 - fetchLines) * 576 + 1;
      intf[i].counting = true;
      regs[intfReg(i, kIntfCountEn)] = 3;
    }
  }
};

template <class Io>
bool atRate(Io &io, unsigned hz, unsigned fetchLines)
{
  const unsigned vt = m::familyVtotal(hz);
  bool ok = vt != 0;
  for (unsigned l = 0; l < 2; ++l) {
    ok &= io.intf[l + 1].cur == vt * 576 && io.intf[l + 1].fetch == (vt - fetchLines) * 576 + 1;
    ok &= io.dsi[l].total == ((vt - 1) << 16 | 575) && !io.dsi[l].db && !io.dsi[l].armed;
  }
  return ok;
}

template <class Io>
m::Result familySwitch(Io &io, unsigned from, unsigned hz, unsigned &replays, unsigned &invalidations)
{
  m::Options o{.fixedHz = 120, .runtime = true, .previousHz = from, .vfpFamily = true};
  return m::switchRuntime(io, hz, o, [&] { ++invalidations; }, [&] {
    ++replays;
    return m::ColorReplay::verified;
  });
}

void familyTransactions()
{
  for (unsigned fetchLines : {67u, 24u}) {
    RuntimeIo io(fetchLines);
    unsigned replays = 0, invalidations = 0, from = 120, switches = 0;
    const unsigned path[] = {60, 120, 30, 120, 20, 60, 10, 48, 120, 50, 24, 120, 10, 120};
    for (unsigned trip = 0; trip < 3; ++trip)
      for (unsigned hz : path) {
        io.delayUs((trip * 7919 + hz * 131) % (1000000 / from));   // enter anywhere in the (long) frame
        io.stores.clear();
        const uint64_t t0 = io.nowUs();
        const auto r = familySwitch(io, from, hz, replays, invalidations);
        const uint64_t us = io.nowUs() - t0;
        if (r.why) std::printf("family %u -> %u: %s (restore %s)\n", from, hz, r.why, r.restoreWhy ? r.restoreWhy : "none");
        CHECK(!r.why && !r.reverted && r.timingTouched && r.from == from);
        CHECK(r.rate.lockstep && r.rate.milliHz > hz * 980 && r.rate.milliHz < hz * 1020);
        CHECK(atRate(io, hz, fetchLines));
        CHECK(io.dcs.empty() && !io.ctlFlush && !io.modeUnderruns());   // no rate-group command inside the family
        // window + latch at the old rate, two edges at the new one, slack: the bound the notes quote
        CHECK(us <= 2 * m::frameBudgetUs(from) + 2 * m::frameBudgetUs(hz) + 1200);
        if (hz == 120 && us > io.longestUs) io.longestUs = us;
        if (trip == 0 && hz == 120)
          std::printf("idle family: up-switch %u -> 120 Hz took %llu us (fetch %u lines)\n", from, (unsigned long long)us, fetchLines);
        from = hz;
        ++switches;
      }
    CHECK(io.glitches == 0 && io.refused.empty() && replays == switches && invalidations == switches);
  }
}

void familyRefusals()
{
  RuntimeIo io;
  const auto unexpected = [] { CHECK(false); };
  const auto none = [] { CHECK(false); return m::ColorReplay::verified; };
  // Without vfpFamily the runtime path stays the 60/120 pair; with it, only family rates under the 120 Hz profile.
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 120, .runtime = true, .previousHz = 120}, unexpected, none).why);
  for (unsigned hz : {0u, 9u, 90u, 144u, 121u})
    CHECK(m::switchRuntime(io, hz, m::Options{.fixedHz = 120, .runtime = true, .previousHz = 120, .vfpFamily = true}, unexpected, none).why);
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 60, .runtime = true, .previousHz = 120, .vfpFamily = true}, unexpected, none).why);
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 120, .runtime = false, .vfpFamily = true}, unexpected, none).why);
  CHECK(io.stores.empty());
  // The published-rate guard: the caller's rate must be the live one.
  CHECK(m::switchRuntime(io, 30, m::Options{.fixedHz = 120, .runtime = true, .previousHz = 60, .vfpFamily = true}, unexpected, none).why);
  CHECK(io.stores.empty());
  // A failed family switch rolls back to the low rate it came from.
  unsigned replays = 0, invalidations = 0;
  CHECK(!familySwitch(io, 120, 30, replays, invalidations).why);
  io.dropStore = dsiReg(1, kDsiTotal);
  io.dropValue = (m::familyVtotal(120) - 1) << 16 | 575;
  io.dropCount = 1;
  const auto failed = familySwitch(io, 30, 120, replays, invalidations);
  CHECK(failed.why && failed.reverted && !failed.restoreWhy && m::outcome(failed) == m::ModeOutcome::rolledBack);
  CHECK(atRate(io, 30, 67));
  CHECK(!familySwitch(io, 30, 120, replays, invalidations).why && atRate(io, 120, 67));   // the retry the worker makes
}

// pw10-1723 (2026-11-29): a 120 -> 30 Hz down-switch failed live as "frame counters disagree with the target cadence" while the
// tablet was deeply idle. The model: every sleep wakes up to lateMs late (timer coalescing, CPU idle exit). The old edge-to-edge
// measure is shown failing the 2 % check under it; the transaction (line-anchored positions, frame-counted latch) is not.
struct LateIo : RuntimeIo {
  uint32_t lateUs = 0, seed = 1;
  unsigned sleeps = 0;
  void sleepMs(uint32_t ms)
  {
    seed = seed * 1103515245u + 12345u;
    ++sleeps;
    RuntimeIo::sleepMs(ms);
    if (lateUs) tick(uint64_t((seed >> 8) % lateUs) * 1000);
  }
};

void lateWakeups()
{
  // The old measure: two polled bonded edges, the interval between them as the period.
  unsigned legacyBad = 0, trials = 0;
  for (unsigned trial = 0; trial < 60; ++trial) {
    LateIo io;
    io.lateUs = 6000;
    io.seed = trial + 1;
    unsigned replays = 0, invalidations = 0;
    io.lateUs = 0;
    CHECK(!familySwitch(io, 120, 30, replays, invalidations).why);
    io.lateUs = 6000;
    io.delayUs(trial * 997 % 33000);
    Frames first, second;
    const auto mode = m::plan(m::geometry(m::readTiming(io, readPath(io).link[0], 0)), m::familyMode(30));
    if (m::waitBondedEdge(io, mode, readFrames(io), first) && m::waitBondedEdge(io, mode, first, second)) {
      const uint64_t us = second.us - first.us;
      ++trials;
      if (us < 32680 || us > 34010) ++legacyBad;
    } else {
      ++trials;
      ++legacyBad;   // an edge "missed" its budget
    }
  }
  std::printf("late wakes (<= 6 ms): the old edge-to-edge cadence measure fails %u of %u at 30 Hz\n", legacyBad, trials);
  CHECK(legacyBad > 0);   // the reproduction: the live failure's mechanism exists on the model

  // The transaction itself: every family switch under late wake-ups up to 6 ms, both directions, many entry phases.
  for (uint32_t late : {2000u, 4000u, 6000u}) {
    LateIo io;
    io.lateUs = late;
    unsigned replays = 0, invalidations = 0, from = 120, ok = 0, total = 0;
    const unsigned path[] = {30, 120, 60, 120, 10, 120, 20, 30, 120, 48, 120};
    for (unsigned trip = 0; trip < 8; ++trip)
      for (unsigned hz : path) {
        io.delayUs((trip * 7919 + hz * 131) % 30000);
        auto r = familySwitch(io, from, hz, replays, invalidations);
        for (unsigned retry = 0; retry < 3 && r.why && !r.timingTouched; ++retry) {   // store-free: the worker retries in 25 ms
          io.sleepMs(25);
          r = familySwitch(io, from, hz, replays, invalidations);
        }
        ++total;
        if (r.why) std::printf("late %u us: %u -> %u: %s (rate %llu mHz frames %u/%u)\n", late, from, hz, r.why,
                               (unsigned long long)r.rate.milliHz, r.rate.frames[0], r.rate.frames[1]);
        if (!r.why) {
          ++ok;
          from = hz;
        } else if (m::outcome(r) == m::ModeOutcome::rolledBack) {
          /* stays at from */
        } else if (!r.timingTouched) {
          /* store-free (a window missed): the worker retries */
        } else {
          CHECK(false);
        }
        CHECK(!r.why || !r.timingTouched || m::outcome(r) == m::ModeOutcome::rolledBack);
      }
    std::printf("late wakes <= %u us: %u of %u family switches committed\n", late, ok, total);
    CHECK(ok == total);
    CHECK(io.glitches == 0 && io.refused.empty());
  }
}

// ------------------------------------------------------------------------------------------------- the worker, end to end
// A small copy of the kernel's idle step (DpuSlices.cpp idleStep / doIdleSwitch) on the model, with model time as the clock.
struct Loop {
  RuntimeIo io;
  Controller c;
  unsigned hz = 120, transitions = 0, replays = 0, invalidations = 0;
  uint64_t lastUs = 0;
  uint64_t ms() { return io.nowUs() / 1000; }
  void step()
  {
    const auto d = c.decide(ms());
    if (d.hz == hz) return;
    const uint64_t t0 = io.nowUs();
    const auto r = familySwitch(io, hz, d.hz, replays, invalidations);
    lastUs = io.nowUs() - t0;
    CHECK(!r.why);
    if (!r.why) {
      hz = d.hz;
      ++transitions;
    }
    c.applied(hz);
  }
  void runMs(uint64_t t)   // let time pass, deciding at each decision time
  {
    const uint64_t end = ms() + t;
    for (;;) {
      step();
      const auto d = c.decide(ms());
      const uint64_t next = d.nextMs && d.nextMs < end ? d.nextMs : end;
      if (next <= ms()) {
        if (ms() >= end) break;
        io.delayUs(1000);
        continue;
      }
      io.sleepMs(uint32_t(next - ms()));
      if (ms() >= end) {
        step();
        break;
      }
    }
  }
};

void endToEnd()
{
  Loop l;
  l.c.configure(settings(3, 60, 30));
  l.c.arm(l.ms());
  l.runMs(1000);
  CHECK(l.hz == 120);
  l.runMs(200);
  CHECK(l.hz == 60 && l.transitions == 1 && atRate(l.io, 60, 67));
  CHECK(l.c.frame(l.ms()));          // a frame: the worker raises at once
  l.step();
  CHECK(l.hz == 120 && atRate(l.io, 120, 67));
  std::printf("idle loop: first frame after 60 Hz idle: back at 120 Hz after %llu us\n", (unsigned long long)l.lastUs);
  l.runMs(1150);
  CHECK(l.hz == 60);
  CHECK(l.c.input(l.ms()));          // touch: raise
  l.step();
  CHECK(l.hz == 120);
  // Display off: the dark rate; display on: 120 Hz verified before the caller (the backlight) goes on.
  l.c.display(false, l.ms());
  l.step();
  CHECK(l.hz == 30 && atRate(l.io, 30, 67));
  l.c.configure(settings(3, 60, 20));   // a sysctl write while dark
  l.runMs(10);
  CHECK(l.hz == 20 && atRate(l.io, 20, 67));
  l.runMs(5000);
  CHECK(l.hz == 20);
  const uint64_t onAt = l.io.nowUs();
  CHECK(l.c.display(true, l.ms()));
  l.step();
  const uint64_t backlightAt = l.io.nowUs();   // the synchronous display-on call returns here
  CHECK(l.hz == 120 && atRate(l.io, 120, 67) && l.io.intf[1].cur == 2310 * 576);
  CHECK(backlightAt - onAt <= idle::displayOnWaitMs(20) * 1000);
  std::printf("idle loop: display on from 20 Hz dark: 120 Hz verified %llu us after the call (wait bound %u ms)\n",
              (unsigned long long)(backlightAt - onAt), idle::displayOnWaitMs(20));
  l.runMs(1200);
  CHECK(l.hz == 60);
  l.c.configure(settings(0));         // the bits cleared: back to 120 and stay
  l.runMs(5000);
  CHECK(l.hz == 120);
  CHECK(l.io.glitches == 0 && l.io.refused.empty() && l.invalidations == l.transitions);
}

// ------------------------------------------------------------------------------------------------- the flip latch timeout
struct NoHw {};
void latchLimit()
{
  NoHw hw;
  flip::Flipper<NoHw> f(hw);
  CHECK(f.latchLimitUs() == 50000);          // 120 Hz: piano-dpu-latch as configured
  f.framePeriodUs = 16667;                   // 60 Hz: two frames are within the default
  CHECK(f.latchLimitUs() == 50000);
  f.framePeriodUs = 50000;                   // 20 Hz: two frames + 2 ms
  CHECK(f.latchLimitUs() == 102000);
  f.framePeriodUs = 100000;                  // 10 Hz
  CHECK(f.latchLimitUs() == 202000);
  f.cfg.latchMs = 500;
  CHECK(f.latchLimitUs() == 500000);
}


// ------------------------------------------------------------------------------------------------- bit 3: content rate
// A model of the worker: frames at a given rate (with jitter), inputs, and a worker that decides only on a wake (a frame or an
// input that asked for a rise, or the decision's own time) and applies the decision at once (the transaction is tested elsewhere).
// The model does not throttle the frames at 60 Hz: a source above ~60 fps that the 60 Hz panel's completions would pace is the
// documented limit (DPU-IDLE-IMPL.md, content-rate).
struct Sim {
  Controller c;
  unsigned hz = 120;
  unsigned transitions = 0, downs = 0, ups = 0;
  uint64_t now = 0, nextMs = 0, lastChange = 0;
  uint32_t rng = 12345;
  explicit Sim(unsigned bits, unsigned idleHz = 60, uint32_t deepMs = 0)
  {
    c.configure(settings(bits, idleHz, 30, 1100, deepMs));
    c.arm(0);
    settle();
  }
  void settle()
  {
    const Controller::Decision d = c.decide(now);
    nextMs = d.nextMs;
    if (d.hz != hz) {
      ++transitions;
      d.hz < hz ? ++downs : ++ups;
      hz = d.hz;
      c.applied(hz);
      lastChange = now;
      settle();   // the worker looks again at once (idleStep returns now)
    }
  }
  void wake(bool w)
  {
    if (w || (nextMs && now >= nextMs)) settle();
  }
  void frame() { wake(c.frame(now)); }
  void input() { wake(c.input(now)); }
  unsigned jitter(unsigned range)
  {
    rng = rng * 1664525u + 1013904223u;
    return range ? (rng >> 16) % range : 0;
  }
  // From now to now+ms: frames at fps (0: none), each gap within +-jitterUs of the nominal period; the clock ticks per ms.
  void run(uint64_t ms, unsigned fps, unsigned jitterUs = 0, unsigned inputEveryMs = 0)
  {
    const uint64_t end = now + ms;
    uint64_t nextFrameUs = now * 1000, nextInput = inputEveryMs ? now + inputEveryMs : 0;
    const uint64_t periodUs = fps ? 1000000 / fps : 0;
    for (; now < end; ++now) {
      if (nextInput && now >= nextInput) { input(); nextInput += inputEveryMs; }
      while (fps && nextFrameUs <= now * 1000 + 999) {
        frame();
        nextFrameUs += uint64_t(int64_t(periodUs) + (jitterUs ? int64_t(jitter(2 * jitterUs + 1)) - int64_t(jitterUs) : 0));
      }
      wake(false);
    }
  }
};

void contentRateSteady()
{
  // 24 / 30 / 60 fps (60 with 2 ms of jitter) from the start: one step down to 60 Hz, no more transitions for the run.
  for (unsigned fps : {24u, 30u, 60u}) {
    Sim t(8);
    t.run(12000, fps, fps == 60 ? 2000 : 0);
    CHECK(t.hz == 60 && t.transitions == 1 && t.downs == 1 && t.ups == 0);
    CHECK(t.lastChange >= 1100 && t.lastChange <= 2300);   // the quiet time first, then at most one window of measuring
    CHECK(t.c.decide(t.now).why == Reason::content);
    CHECK(t.c.contentFrames(t.now) <= 61 && t.c.contentFrames(t.now) + 3 >= fps);
  }
  // 90 / 120 fps (and 66 fps, just above the exit limit): 120 Hz all the time, nothing to switch.
  for (unsigned fps : {63u, 70u, 90u, 120u}) {
    Sim t(8);
    t.run(12000, fps, 500);
    CHECK(t.hz == 120 && t.transitions == 0);
  }
  // No frames at all (a still desktop) counts as slower than 60: 60 Hz once the input has been quiet for idleMs.
  Sim s(8);
  s.run(1099, 0);
  CHECK(s.hz == 120);
  s.run(2, 0);
  CHECK(s.hz == 60 && s.transitions == 1);
}

void contentRateChanges()
{
  // The rate drops mid-run: 120 -> 30 fps. The step down comes within one window of the change, and only once.
  Sim t(8);
  t.run(5000, 120);
  CHECK(t.hz == 120 && t.transitions == 0);
  const uint64_t drop = t.now;
  t.run(1500, 30);
  CHECK(t.hz == 60 && t.downs == 1 && t.lastChange > drop && t.lastChange <= drop + 1000);
  // The rate rises: 30 -> 120 fps. Back to 120 Hz once more than 65 frames fit in a window (30 old + 120x = 66: ~0.4 s), and it stays.
  const uint64_t rise = t.now;
  t.run(2000, 120);
  CHECK(t.hz == 120 && t.ups == 1 && t.lastChange >= rise + 300 && t.lastChange <= rise + 600 && t.transitions == 2);
  t.run(8000, 120);
  CHECK(t.hz == 120 && t.transitions == 2);
  // 60 -> 90 fps: the same, and back down at 30 after one window.
  Sim u(8);
  u.run(4000, 60);
  CHECK(u.hz == 60 && u.transitions == 1);
  u.run(3000, 90);
  CHECK(u.hz == 120 && u.transitions == 2);
  u.run(3000, 24);
  CHECK(u.hz == 60 && u.transitions == 3);
}

void contentRateHysteresis()
{
  // At 120 Hz: 62..65 fps does not enter; once at 60 Hz (from 50 fps), the same 62..65 fps does not leave.
  Sim a(8);
  a.run(6000, 63, 500);
  CHECK(a.hz == 120 && a.transitions == 0);
  Sim b(8);
  b.run(3000, 50);
  CHECK(b.hz == 60 && b.transitions == 1);
  b.run(10000, 63, 500);
  CHECK(b.hz == 60 && b.transitions == 1);
  b.run(3000, 70);
  CHECK(b.hz == 120 && b.transitions == 2);
  // A source that swings between 50 and 80 fps every 3 s: at most one switch per swing (no flapping inside one).
  Sim w(8);
  for (unsigned i = 0; i < 10; ++i) w.run(3000, i % 2 ? 80 : 50, 1000);
  CHECK(w.transitions <= 10 + 1);
  CHECK(w.hz == 60 || w.hz == 120);
}

void contentRateInput()
{
  Sim t(8);
  t.run(4000, 30);
  CHECK(t.hz == 60 && t.transitions == 1);
  CHECK(t.c.input(t.now));                       // at 60 Hz an input report raises at once
  t.wake(true);
  CHECK(t.hz == 120 && t.ups == 1 && t.c.decide(t.now).why == Reason::input);
  const uint64_t at = t.now;
  t.run(1099, 30);                               // the video keeps playing: 120 Hz for idleMs after the input
  CHECK(t.hz == 120);
  t.run(2, 30);
  CHECK(t.hz == 60 && t.downs == 2 && t.lastChange >= at + 1100 && t.lastChange <= at + 1102);
  // A burst of input every 500 ms (typing over a video): it stays at 120 Hz, no switching.
  Sim k(8);
  k.run(3000, 30);
  CHECK(k.hz == 60);
  k.input();
  k.run(10000, 30, 0, 500);
  CHECK(k.hz == 120 && k.transitions == 2);
  // Input every 1200 ms (just above idleMs): one down/up pair per interval at most.
  Sim m(8);
  m.run(3000, 30, 0, 1200);
  const unsigned t0 = m.transitions;
  m.run(12000, 30, 0, 1200);
  CHECK(m.transitions - t0 <= 2 * 10 + 1);
}

void contentRateCombinations()
{
  // Bit 1 + bit 3: a video at 30 fps -> 60 Hz; the picture stops -> idleHz (30); the video restarts -> 60 Hz directly, not 120.
  Sim t(2 | 8, 30);
  t.run(4000, 30);
  CHECK(t.hz == 60);
  t.run(3000, 0);
  CHECK(t.hz == 30 && t.c.decide(t.now).why == Reason::idle);
  t.run(10, 30);   // the first new frame wakes the worker (at 30 Hz the decision moved)
  CHECK(t.hz == 60 && t.c.decide(t.now).why == Reason::content);
  CHECK(t.ups == 1 && t.downs == 2);
  t.run(3000, 30);
  CHECK(t.hz == 60 && t.transitions == 3);
  // Bit 3 alone: a stopped picture stays at 60 Hz (no idleHz without bit 1).
  Sim u(8);
  u.run(3000, 30);
  u.run(5000, 0);
  CHECK(u.hz == 60 && u.transitions == 1);
  // Bit 2 + bit 3 (burst rule): a video is a burst, lone frames after it are not.
  Sim b(4 | 2 | 8, 30);
  b.run(3000, 30);
  CHECK(b.hz == 60);
  b.run(4000, 0);
  CHECK(b.hz == 30);
  b.c.frame(b.now);                              // a lone frame (a cursor blink): not a burst, the rate holds
  CHECK(b.c.decide(b.now).hz == 30);
  // Deep idle with the content rate: static's 60 -> 10 steps and the content rate's 60 agree at 60.
  Sim d(2 | 8, 10, 2000);
  d.run(3000, 30);
  CHECK(d.hz == 60);
  d.run(5000, 0);
  CHECK(d.hz == 10);
  // The mechanism is off before the contract, broken, or with the bit clear.
  Controller c;
  c.configure(settings(8));
  CHECK(c.decide(9000).hz == 120 && c.decide(9000).why == Reason::off);
  c.arm(0);
  CHECK(c.decide(9000).hz == 60 && !std::strcmp(idle::reasonName(c.decide(9000).why), "content-rate"));
  c.disable();
  CHECK(c.decide(9000).hz == 120);
  c.rearm();
  c.configure(settings(0));
  CHECK(c.decide(9000).hz == 120);
}

void contentRateDisplay()
{
  // Lit only: the display coming on restarts the quiet time; display off without bit 0 does not lower to 60 by this rule.
  Sim t(8);
  t.run(3000, 30);
  CHECK(t.hz == 60);
  CHECK(t.c.display(false, t.now) == false);
  t.wake(false);
  CHECK(t.c.decide(t.now).hz == 120);
  t.now += 5000;
  CHECK(t.c.display(true, t.now));               // on: hz_ is still 60 here, so the rise is asked for at once
  CHECK(t.c.decide(t.now).hz == 120 && t.c.decide(t.now).nextMs == t.now + 1100);
  CHECK(t.c.decide(t.now + 1100).hz == 60);
  // With bit 0 as well: dark rate while off, 120 on display-on, 60 after the quiet time.
  Sim d(1 | 8);
  d.run(3000, 30);
  CHECK(d.hz == 60);
  CHECK(d.c.display(false, d.now) && d.c.decide(d.now).hz == 30);
  d.c.applied(30);
  d.now += 2000;
  CHECK(d.c.display(true, d.now) && d.c.decide(d.now).hz == 120);
  d.c.applied(120);
  CHECK(d.c.decide(d.now + 1100).hz == 60);
}

void contentRateWake()
{
  // At 60 Hz with a 30 fps video, a frame does not wake the worker (it would run 30 times a second for nothing) ...
  Sim t(8);
  t.run(4000, 30);
  CHECK(t.hz == 60);
  unsigned wakes = 0;
  for (unsigned i = 0; i < 30; ++i) {
    t.now += 33;
    wakes += t.c.frame(t.now);
  }
  CHECK(wakes == 0);
  // ... and a frame that pushes the rate above the limit does.
  bool woke = false;
  for (unsigned i = 0; i < 80 && !woke; ++i) {
    t.now += 8;
    woke = t.c.frame(t.now);
  }
  CHECK(woke && t.c.decide(t.now).hz == 120);
  // The next decision time is when the 61st most recent frame ages out (a worker asleep at 120 Hz looks then).
  Sim u(8);
  u.run(500, 90);
  CHECK(u.hz == 120 && u.nextMs > u.now && u.nextMs <= u.now + 1100);
}

}  // namespace

static void displayActivityBurst()
{
  Controller c;
  bool burst = true;
  CHECK(!c.frame(100, &burst) && !burst);
  CHECK(!c.frame(350, &burst) && burst);
  CHECK(!c.frame(601, &burst) && !burst);
  c.display(false, 602);
  CHECK(!c.frame(610, &burst) && !burst);
  c.display(true, 615);
  CHECK(!c.frame(618, &burst) && !burst);
  CHECK(!c.frame(626, &burst) && burst);
}

int main()
{
  family();
  unarmedAndOff();
  idleLowBurstHigh();
  burstRule();
  displayActivityBurst();
  deepIdle();
  darkThenOnBeforeBacklight();
  darkIdleMode();
  settingsMidState();
  rateClock();
  failureRecordAndRearm();
  displayDuringTransaction();
  displayOnBound();
  familyTransactions();
  familyRefusals();
  lateWakeups();
  endToEnd();
  latchLimit();
  contentRateSteady();
  contentRateChanges();
  contentRateHysteresis();
  contentRateInput();
  contentRateCombinations();
  contentRateDisplay();
  contentRateWake();
  std::printf("PianoDpu idle refresh: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
