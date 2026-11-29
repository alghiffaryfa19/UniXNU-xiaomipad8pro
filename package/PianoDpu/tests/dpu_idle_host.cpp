// SPDX-License-Identifier: BSD-2-Clause-Patent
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
  CHECK(idle::valid(settings(7)) && !idle::valid(settings(8)) && !idle::valid(settings(3, 90)) && !idle::valid(settings(3, 60, 29)));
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

bool atRate(RuntimeIo &io, unsigned hz, unsigned fetchLines)
{
  const unsigned vt = m::familyVtotal(hz);
  bool ok = vt != 0;
  for (unsigned l = 0; l < 2; ++l) {
    ok &= io.intf[l + 1].cur == vt * 576 && io.intf[l + 1].fetch == (vt - fetchLines) * 576 + 1;
    ok &= io.dsi[l].total == ((vt - 1) << 16 | 575) && !io.dsi[l].db && !io.dsi[l].armed;
  }
  return ok;
}

m::Result familySwitch(RuntimeIo &io, unsigned from, unsigned hz, unsigned &replays, unsigned &invalidations)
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

}  // namespace

int main()
{
  family();
  unarmedAndOff();
  idleLowBurstHigh();
  burstRule();
  deepIdle();
  darkThenOnBeforeBacklight();
  settingsMidState();
  rateClock();
  displayOnBound();
  familyTransactions();
  familyRefusals();
  endToEnd();
  latchLimit();
  std::printf("PianoDpu idle refresh: %u checks, %u failures\n", checks, failures);
  return failures != 0;
}
