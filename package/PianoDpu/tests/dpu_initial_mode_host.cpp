// SPDX-License-Identifier: GPL-2.0-or-later
#include "DpuModeSwitch.h"
#include "DpuIdle.h"
#include "dpu_model.h"
#include <cassert>
#include <cstdio>
#include <cstring>
using namespace pianodpu;
using namespace pianodpu::slices;
namespace m = pianodpu::modes;

struct Boot : model::Dpu {
  Boot() : model::Dpu(model::modeSwitchFixture()) {}
  bool freezeAfterRestore = false;
  uint64_t firstVsyncUs = 0, distortedUntil = 0;
  unsigned delayedEdge = 0, observedEdges = 0;
  bool waitEdge(uint32_t us)
  {
    const bool moved = model::Dpu::waitEdge(us);
    if (moved && ++observedEdges == delayedEdge)
      delayUs(1600);
    return moved;
  }
  bool wrong120 = false, wrong60 = false, missed = false, latePoll = false;
  uint32_t rd(uint64_t reg)
  {
    const uint32_t value = model::Dpu::rd(reg);
    if (reg != intfReg(1, kIntfFrameCount) && reg != intfReg(2, kIntfFrameCount))
      return value;
    if (freezeAfterRestore && storesTo(dsiReg(0, kDsiTotal)) >= 2)
      return 1000;
    if (nowUs() < firstVsyncUs)
      return 1000;
    if (vtotal(1) == 2310 && (wrong120 || nowUs() < distortedUntil))
      return value / 2;
    if (vtotal(1) == 4620 && wrong60)
      return value / 2;
    return value - (missed && reg == intfReg(2, kIntfFrameCount) && nowUs() > 100000);
  }
  void sleepMs(uint32_t ms) { model::Dpu::sleepMs(ms + (latePoll && ms >= 30 ? 47 : 0)); }
};

struct Trace {
  unsigned hz = 120, decisions = 0, attempts = 0, invalidations = 0;
  m::Result run(Boot &io)
  {
    return m::switchInitial(
        io, hz, {.fixedHz = 120}, [&] { ++invalidations; }, [] {},
        [&](unsigned target, const m::Result &r, const char *decision) {
          ++decisions;
          if (decisions == 1) {
            attempts = r.cadenceAttempts;
            assert(target == 120);
            assert(!std::strcmp(decision, r.why ? "try-60" : "verified"));
          } else
            assert(target == 60 && !std::strcmp(decision, io.wrong60 ? "fallback-60-timing" : "fallback-60"));
        });
  }
};

int main()
{
  // Both serial counters had these identical endpoints. The three short successful probes
  // printed only 6/6 and rounded mHz. Failed short probes printed neither delta nor time.
  struct Survey {
    unsigned first, last, us;
  };
  constexpr Survey logs[] = {{2122, 2242, 1000384},
                             {2133, 2254, 1000986}, // boots that subsequently refused
                             {2127, 2247, 1001024},
                             {2122, 2242, 1000069},
                             {2128, 2248, 1000356}};
  for (auto s : logs)
    assert(m::cadenceFits(s.last - s.first, uint64_t(s.us) * 1000, 120));
  for (unsigned mhz : {120072u, 120012u, 120029u})
    assert(m::cadenceFits(6, 6000000000000ull / mhz, 120));
  // Exercise five-interval sequences at each recorded good cadence, including 120.881 Hz.
  for (unsigned mhz : {120072u, 120012u, 120029u, 120881u, 119954u}) {
    m::InitialWindow w{};
    for (unsigned k = 0; k <= m::kInitialIntervals; ++k) {
      const uint64_t ns = 1000000000ull + k * 4000000000000ull / mhz;
      m::Position p;
      p.ok = true;
      p.startNs[0] = ns;
      p.startNs[1] = ns + 3000;
      p.frame[0] = UINT32_MAX - 3 + k * 4;
      p.frame[1] = p.frame[0] - (k >= 3);
      w.add(p, 120);
    }
    assert(w.rate.lockstep && w.rate.frames[0] == 20 && w.rate.frames[1] == 19);
  }
  for (unsigned scenario = 0; scenario < 8; ++scenario) {
    Boot io;
    Trace t;
    io.firstVsyncUs = scenario == 1 ? 69000 : 0;
    io.missed = scenario == 2;
    io.latePoll = scenario == 3;
    if (scenario == 4)
      io.intf[1].frames = io.intf[2].frames = UINT32_MAX - 5;
    io.distortedUntil = scenario == 5 ? 155000 : 0;
    io.wrong120 = scenario >= 6;
    io.wrong60 = scenario == 7;
    const auto r = t.run(io);
    assert(!r.why && !r.restoreWhy && r.rate.lockstep != io.wrong60 && r.timingOnly == io.wrong60);
    assert(t.hz == (io.wrong120 ? 60u : 120u) && t.decisions == (io.wrong120 ? 2u : 1u));
    assert(t.invalidations == unsigned(io.wrong120) && !io.glitches && !io.desync && !io.irqDepth);
    assert(t.attempts == (io.wrong120 ? 3u : scenario == 5 ? 2u : 1u));
    assert(io.vtotal(1) == m::familyVtotal(t.hz) && io.vtotal(2) == io.vtotal(1));
    if (io.missed)
      assert(r.rate.frames[0] == r.rate.frames[1] + 1);
    if (io.wrong120)
      assert(r.timingTouched && io.storesTo(dsiReg(0, kDsiTotal)) && io.storesTo(dsiReg(1, kDsiTotal)));
    assert(io.nowUs() < 2500000);
  }
  // Reproduce the old refusal on unchanged, correctly clocked hardware. Only the time
  // at which the second IRQ wake runs changes. This is a mechanism, not a recorded bad delta.
  Boot delayed;
  auto path = readPath(delayed);
  assert(initCounters(delayed, path).moving);
  delayed.delayedEdge = 2;
  const auto old = measureRate(delayed, 38);
  assert(old.lockstep && old.milliHz < 117600);
  std::printf("Legacy late wake: frames=%u/%u elapsed_us=%llu mHz=%llu (refused)\n", old.frames[0], old.frames[1],
              (unsigned long long)old.us, (unsigned long long)old.milliHz);
  Boot recovered;
  recovered.delayedEdge = 2;
  Trace retry;
  const auto good = retry.run(recovered);
  assert(!good.why && retry.hz == 120 && good.rate.lockstep && !good.timingTouched);

  Boot fault;
  fault.wrong120 = true;
  fault.flushStuck = true;
  unsigned hz = 120;
  const auto broken = m::switchInitial(fault, hz, {.fixedHz = 120}, [] {}, [] {}, [](auto...) {});
  assert(hz == 60 && broken.timingTouched && broken.reverted && broken.restoreWhy);
  Boot rollback;
  rollback.wrong120 = true;
  rollback.dropStore = intfReg(2, kIntfProgFetch);
  rollback.dropValue = 0x280441;
  rollback.dropCount = 1;
  hz = 120;
  const char *lastDecision = nullptr;
  const auto restored = m::switchInitial(
      rollback, hz, {.fixedHz = 120}, [] {}, [] {},
      [&](unsigned, const m::Result &, const char *decision) { lastDecision = decision; });
  assert(restored.reverted && !restored.restoreWhy && restored.timingOnly && restored.from == 120);
  assert(!std::strcmp(lastDecision, "restored-timing") && rollback.vtotal(1) == rollback.vtotal(2));
  Boot noSample;
  noSample.wrong120 = true;
  noSample.freezeAfterRestore = true;
  noSample.dropStore = rollback.dropStore;
  noSample.dropValue = rollback.dropValue;
  noSample.dropCount = 1;
  hz = 120;
  const auto firmware = m::switchInitial(
      noSample, hz, {.fixedHz = 120}, [] {}, [] {},
      [&](unsigned, const m::Result &, const char *decision) { lastDecision = decision; });
  assert(firmware.reverted && !firmware.restoreWhy && firmware.firmwareOnly && !firmware.timingOnly);
  assert(!std::strcmp(lastDecision, "firmware") && noSample.vtotal(1) == 2310 && noSample.vtotal(2) == 2310);
  idle::Controller idle;
  idle.arm(0);
  idle.holdFixed(60);
  idle.frame(100);
  idle.input(120);
  idle.display(false, 200);
  assert(!idle.armed() && idle.frames() == 1 && idle.decide(5000).hz == 60);
  idle.display(true, 5100);
  assert(idle.decide(5100).hz == 60);
  std::puts(
      "Initial DPU mode: 5 recorded surveys, 3 good probes, 5 wrap/miss windows, 8 timed boot transactions passed");
}
