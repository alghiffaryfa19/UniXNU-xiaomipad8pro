// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of CameraAf.h: the sharpness measure on synthetic NV12 luma, the full search against simulated lenses (a contrast
// curve over the DAC range with noise, and the curve the tablet recorded on 11-29), and continuous focus on top of it: a static
// scene is left alone, a change of light or a hand through the frame starts no search, a small move of the subject a short one, a
// large one the full search, exposure changes hold focus, a blinking scene does not make it hunt, the live switch, the dark, and
// what a featureless scene does.
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>
#include "CameraAf.h"

using namespace pianocamera::af;
using C = Continuous;

// A lens: contrast falls off as a Lorentzian of the distance from the in-focus code, or follows a recorded curve (piecewise linear,
// shifted by `shift` codes); `noise` in permille of the value; `gain` in percent scales the whole curve (the scene's own texture).
struct Lens {
  int peak, width;
  uint32_t top, base;
  unsigned noise;
  uint32_t seed = 12345;
  const std::vector<std::pair<int, uint32_t>> *curve = nullptr;
  int shift = 0;
  unsigned gain = 100;
  uint32_t clean(int dac) const
  {
    uint64_t v;
    if (curve) {
      const auto &c = *curve;
      const int x = dac - shift;
      if (x <= c.front().first) v = c.front().second;
      else if (x >= c.back().first) v = c.back().second;
      else {
        size_t i = 1;
        while (c[i].first < x) ++i;
        const auto [x0, y0] = c[i - 1];
        const auto [x1, y1] = c[i];
        v = uint64_t(int64_t(y0) + (int64_t(y1) - int64_t(y0)) * (x - x0) / (x1 - x0));
      }
    } else {
      const int64_t d = dac - peak, w2 = int64_t(width) * width;
      v = base + uint64_t(top) * w2 / (w2 + d * d);
    }
    return uint32_t(v * gain / 100);
  }
  uint32_t random(unsigned range)
  {
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 8) % range;
  }
  uint32_t at(int dac)
  {
    const uint64_t v = clean(dac);
    const int64_t jitter = int64_t(random(2 * noise + 1)) - noise;
    return uint32_t(int64_t(v) + int64_t(v) * jitter / 1000);
  }
};

// The rear's contrast curve on the tablet (11-29 21:19, installed combined9, first search of a stream: `af sample` lines; the
// scene of the step 2 check), dac -> sharpness; continued flat to the far end as its first samples are.
static const std::vector<std::pair<int, uint32_t>> kTabletCurve = {
    {0, 98203},    {63, 98784},   {126, 97644},  {189, 99397},  {252, 98349},  {315, 101703}, {378, 134069}, {441, 254331},
    {479, 548012}, {498, 452857}, {504, 404392}, {513, 358933}, {528, 305375}, {567, 323247}, {630, 187400}, {700, 120000},
    {800, 100000}, {1023, 98000}};

// A run: the lens, the scene luminance, the exposure state; one feed a sample.
struct Sim {
  C c;
  Lens lens;
  int pos = 0;
  uint32_t luma = 1000;
  bool exposureMoving = false, valid = true;
  unsigned moves = 0, fed = 0;
  int lo = 1023, hi = 0;   // the lens's range since the last reset of the record
  explicit Sim(const Lens &l, int start = 0) : lens(l), pos(start) { c.begin(0, 1023); }
  int step(uint32_t sharp)
  {
    Sample s;
    s.sharp = sharp;
    s.luma = luma;
    s.valid = valid;
    s.exposureMoving = exposureMoving;
    const int next = c.feed(s, pos);
    ++fed;
    if (next != kNone) {
      assert(next >= 0 && next <= 1023 && next != pos);
      pos = next;
      ++moves;
      lo = std::min(lo, pos);
      hi = std::max(hi, pos);
    }
    return next;
  }
  int step() { return step(lens.at(pos)); }
  // Feed until locked; the samples used.
  unsigned toLock(unsigned budget = 300)
  {
    unsigned n = 0;
    while (n < budget && (n == 0 || c.state != C::locked)) {
      step();
      ++n;
    }
    return n;
  }
  void run(unsigned n)
  {
    for (unsigned i = 0; i < n; ++i) step();
  }
  void record() { lo = hi = pos; }
};

static void testSharpness()
{
  enum { w = 1920, h = 1080 };
  static uint8_t y[w * h];
  const auto texture = [&](int mean, int amp) {
    for (unsigned r = 0; r < h; ++r)
      for (unsigned x = 0; x < w; ++x) y[r * w + x] = uint8_t((x & 3) < 2 ? mean + amp : mean - amp);
  };
  uint32_t mean = 99;
  texture(120, 0);
  assert(sharpness(y, w, w, h, &mean) == 0 && mean == 120);   // flat
  texture(120, 1);
  assert(sharpness(y, w, w, h) == 0);                       // a 2-code difference is noise
  texture(120, 20);
  const uint32_t a = sharpness(y, w, w, h, &mean);
  assert(mean == 120);
  texture(120, 40);
  const uint32_t b = sharpness(y, w, w, h);
  assert(a > 1000 && b > a * 39 / 10 && b < a * 41 / 10);   // energy: amplitude squared
  // (2 x 20)^2 / 120^2 x 2^24 = 1864135
  assert(a > 1864135 * 99 / 100 && a < 1864135 * 101 / 100);
  // The same scene twice as bright (exposure doubled): the same sharpness.
  texture(60, 10);
  const uint32_t dim = sharpness(y, w, w, h);
  assert(dim > a * 98 / 100 && dim < a * 102 / 100);
  // Only the centre third counts.
  texture(120, 0);
  for (unsigned r = 0; r < h / 3; ++r)
    for (unsigned x = 0; x < w; ++x) y[r * w + x] = uint8_t((x & 3) < 2 ? 200 : 40);
  assert(sharpness(y, w, w, h) == 0);
  // Too dark to judge (the mean still reported), too small, no buffer.
  texture(8, 4);
  assert(sharpness(y, w, w, h, &mean) == 0 && mean == 8 && mean < kDarkMean);
  assert(sharpness(y, w, 64, 32, &mean) == 0 && mean == 0 && sharpness(nullptr, w, w, h) == 0 && sharpness(y, 100, w, h) == 0);
  // The stride is honoured.
  static uint8_t padded[2048 * 96];
  for (unsigned r = 0; r < 96; ++r)
    for (unsigned x = 0; x < 2048; ++x) padded[r * 2048 + x] = x < 1920 ? uint8_t((x & 3) < 2 ? 140 : 100) : 0;
  assert(sharpness(padded, 2048, 1920, 96) > 1000);
}

// The full search (the first one of a stream, and a requested one), on the sample-only interface.
static void testFullSearch()
{
  // Every in-focus code from one end to the other: the lock is within a quarter step of it, in a bounded number of samples.
  unsigned worst = 0, worstError = 0;
  for (int peak = 0; peak <= 1023; peak += 31) {
    for (int start : {0, 500, 1023}) {
      Lens lens{peak, 90, 400000, 20000, 15};
      C c;
      c.begin(0, 1023);
      int pos = start;
      unsigned n = 0;
      while (n < 200 && (n == 0 || c.state != C::locked)) {
        const int next = c.feed(lens.at(pos), pos);
        ++n;
        if (next != kNone) {
          assert(next >= 0 && next <= 1023 && next != pos);
          pos = next;
        }
      }
      const unsigned error = unsigned(std::abs(c.lockPos - peak));
      worst = std::max(worst, n);
      worstError = std::max(worstError, error);
      if (c.state != C::locked || error > 20 || c.flat)
        std::printf("  search peak=%d start=%d: state=%s lock=%d samples=%u flat=%u\n", peak, start, C::name(c.state), c.lockPos, n, c.flat);
      assert(c.state == C::locked && c.scans == 1 && c.fulls == 1 && c.locks == 1 && error <= 20 && !c.flat);
      assert(pos == c.lockPos && c.lockSharp > 300000 && c.kind == C::kindFull);
    }
  }
  std::printf("camera_af_host: full search worst %u samples, worst error %u codes\n", worst, worstError);
  assert(worst <= 40);   // a full sweep and one reversal: 17 + 17 + the fine pass and its verification

  // From the parked lens (code 0) to an object at a middle distance: the climb stops two samples past the peak.
  {
    Sim s(Lens{420, 90, 400000, 20000, 0});
    const unsigned n = s.toLock();
    assert(s.c.state == C::locked && std::abs(s.c.lockPos - 420) <= 8 && n <= 14);
  }
  // A featureless scene (no peak anywhere): one sweep, a lock marked flat, bounded; then left alone with noise.
  {
    Sim s(Lens{500, 90, 0, 50000, 20});
    const unsigned n = s.toLock();
    assert(s.c.state == C::locked && s.c.flat && n <= 40 && s.c.scans == 1);
    s.lens.noise = 40;
    s.record();
    s.run(900);
    assert(s.c.scans == 1 && s.lo == s.hi && s.c.changes == 0);
  }
  // A featureless dark scene whose sharpness is all noise near 0: compared as at least kSharpFloor, no search either.
  {
    Sim s(Lens{500, 90, 0, 400, 500});
    s.toLock();
    s.record();
    s.run(900);
    assert(s.c.scans == 1 && s.lo == s.hi && s.c.changes == 0);
  }
}

// The tablet's recorded curve: the lock lands on its peak from every start, and a static scene with this noise stays put.
static void testRecordedCurve()
{
  for (int start : {0, 250, 500, 800, 1023}) {
    Lens lens{0, 0, 0, 0, 25};
    lens.curve = &kTabletCurve;
    Sim s(lens, start);
    const unsigned n = s.toLock();
    if (s.c.lockPos < 465 || s.c.lockPos > 505)
      std::printf("  recorded curve start=%d: lock=%d samples=%u flat=%u\n", start, s.c.lockPos, n, s.c.flat);
    assert(s.c.state == C::locked && s.c.lockPos >= 465 && s.c.lockPos <= 505 && !s.c.flat && n <= 30);
    std::printf("camera_af_host: recorded curve from %d: lock %d in %u samples\n", start, s.c.lockPos, n);
    // 30 s still, 4 % noise a sample: not one move, no scene change.
    s.lens.noise = 40;
    s.record();
    s.run(900);
    assert(s.lo == s.hi && s.c.changes == 0 && s.c.scans == 1);
  }
}

// A sharp lens (the tablet's depth of focus: about 45 codes) locked on a subject at 420.
static Sim lockedAt420(unsigned noise = 15)
{
  Sim s(Lens{420, 45, 450000, 98000, noise});
  s.toLock();
  if (std::abs(s.c.lockPos - 420) > 12) std::printf("  lockedAt420 noise=%u: lock=%d state=%s\n", noise, s.c.lockPos, C::name(s.c.state));
  assert(s.c.state == C::locked && std::abs(s.c.lockPos - 420) <= 12);
  s.run(C::kHoldoff + 5);   // past the hold-off: the reference has settled
  assert(s.c.state == C::locked && s.c.scans == 1);
  return s;
}

// Changes that are not a new distance: light, a hand, darkness. No search, no move.
static void testNoSearchChanges()
{
  // The light doubles (a lamp): exposure moves for 9 samples (their sharpness meaningless), then the same picture, brighter.
  {
    Sim s = lockedAt420();
    s.record();
    s.luma = 2000;
    s.exposureMoving = true;
    for (unsigned i = 0; i < 9; ++i) s.step(s.lens.at(s.pos) / 2);
    s.exposureMoving = false;
    s.run(300);
    assert(s.lo == s.hi && s.c.scans == 1 && s.c.recoveries == s.c.changes && s.c.changes <= 1 && s.c.exposureHeld == 9);
    assert(s.c.state == C::locked);
    // and off again
    s.luma = 1000;
    s.run(300);
    assert(s.lo == s.hi && s.c.scans == 1 && s.c.recoveries == s.c.changes);
  }
  // A hand through the frame (15 samples: low sharpness, a third of the light), then the same scene.
  {
    Sim s = lockedAt420();
    s.record();
    s.luma = 330;
    for (unsigned i = 0; i < 15; ++i) s.step(9000);
    s.luma = 1000;
    s.run(300);
    assert(s.lo == s.hi && s.c.scans == 1 && s.c.changes == 1 && s.c.recoveries == 1 && s.c.reason == C::reasonBoth);
  }
  // The lens covered (too dark to judge) for 10 s, however long: no search in the dark; uncovered: the same scene, none either.
  {
    Sim s = lockedAt420();
    s.record();
    s.valid = false;
    for (unsigned i = 0; i < 300; ++i) s.step(0);
    assert(s.c.state == C::changed && s.c.reason == C::reasonDark && s.c.scans == 1);
    s.valid = true;
    s.run(200);
    assert(s.lo == s.hi && s.c.scans == 1 && s.c.recoveries == 1);
  }
  // High gain: 8 % noise a sample for 100 s: no change at all.
  {
    Sim s = lockedAt420(80);
    s.record();
    s.run(3000);
    assert(s.lo == s.hi && s.c.changes == 0);
  }
}

// The subject moves: a short search for a small move, the full search for a large one or when the short one finds nothing.
static void testMoves()
{
  // A small move (420 -> 470): the short search, a step each way and a climb; within its parabola's reach of the new code.
  {
    Sim s = lockedAt420();
    s.lens.peak = 470;
    unsigned n = 0;
    while (s.c.state != C::local && n < 100) {
      s.step();
      ++n;
    }
    assert(s.c.state == C::local && n >= C::kEnter + C::kStable && n <= 40 && s.c.reason == C::reasonSharp);
    const unsigned samples = s.toLock();
    if (std::abs(s.c.lockPos - 470) > 10 || samples > 8)
      std::printf("  small move: lock=%d samples=%u kind=%s\n", s.c.lockPos, samples, C::kindName(s.c.kind));
    assert(s.c.locals == 1 && s.c.fulls == 1 && s.c.escalations == 0 && s.c.relocks == 1 && s.c.kind == C::kindLocal);
    assert(std::abs(s.c.lockPos - 470) <= 10 && samples <= 8 && !s.c.flat);
    std::printf("camera_af_host: small move 420 -> 470: change judged after %u samples, short search %u samples, lock %d\n", n, samples, s.c.lockPos);
    // and then left alone
    s.run(C::kHoldoff);
    s.record();
    s.run(600);
    assert(s.lo == s.hi && s.c.scans == 2);
  }
  // Far away (420 -> 150) and the light changes with it: the full search directly.
  {
    Sim s = lockedAt420();
    s.lens.peak = 150;
    s.luma = 1600;
    unsigned n = 0;
    while (!s.c.searching() && n < 100) {
      s.step();
      ++n;
    }
    assert(s.c.state == C::scan && s.c.fulls == 2 && s.c.locals == 0 && n <= 40);
    s.toLock();
    assert(std::abs(s.c.lockPos - 150) <= 20 && s.c.relocks == 1 && s.c.kind == C::kindFull);
  }
  // Near (420 -> 900), the same light: sharpness falls below 40 % of the lock: the full search.
  {
    Sim s = lockedAt420();
    s.lens.peak = 900;
    s.run(60);
    s.toLock();
    assert(s.c.fulls == 2 && s.c.locals == 0 && std::abs(s.c.lockPos - 900) <= 20);
  }
  // Another scene at another distance whose blur is still half as sharp as the lock: the short search sees no peak within a step
  // and goes full.
  {
    Sim s = lockedAt420();
    s.lens.peak = 900;
    s.lens.base = s.c.lockSharp / 2;
    s.lens.top = 280000;
    s.run(40);
    s.toLock();
    if (!(s.c.escalations == 1 && std::abs(s.c.lockPos - 900) <= 20))
      std::printf("  escalation: locals=%u fulls=%u esc=%u lock=%d\n", s.c.locals, s.c.fulls, s.c.escalations, s.c.lockPos);
    assert(s.c.locals == 1 && s.c.escalations == 1 && s.c.fulls == 2 && std::abs(s.c.lockPos - 900) <= 20);
  }
  // A broad curve (wide depth of field): the short search climbs, and past kLocalMax samples goes full.
  {
    Sim s(Lens{420, 300, 400000, 150000, 10});
    s.toLock();
    s.run(C::kHoldoff + 5);
    s.lens.peak = 800;
    s.run(40);
    s.toLock();
    if (!(s.c.escalations == 1 && std::abs(s.c.lockPos - 800) <= 40))
      std::printf("  broad: locals=%u fulls=%u esc=%u lock=%d\n", s.c.locals, s.c.fulls, s.c.escalations, s.c.lockPos);
    assert(s.c.locals == 1 && s.c.escalations == 1 && std::abs(s.c.lockPos - 800) <= 40);
  }
  // A page held up close: twice as sharp as the lock even out of focus: a change (upward), searched.
  {
    Sim s = lockedAt420();
    s.lens.peak = 800;
    s.lens.top = 3000000;
    s.lens.width = 400;
    s.run(60);
    s.toLock();
    assert(s.c.relocks == 1 && std::abs(s.c.lockPos - 800) <= 63);
  }
}

// Exposure holds focus: no search starts while it moves; a change still gets searched once it has settled, and an exposure loop
// that never settles holds focus for kExposureHoldMax samples at most.
static void testExposureHold()
{
  {
    Sim s = lockedAt420();
    s.lens.peak = 600;
    s.luma = 3000;
    s.exposureMoving = true;
    for (unsigned i = 0; i < 40; ++i) {
      s.step(s.lens.at(s.pos) * (i & 1 ? 3 : 1) / 2);
      assert(s.c.state == C::locked && s.c.scans == 1);
    }
    s.exposureMoving = false;
    s.run(60);
    s.toLock();
    assert(s.c.relocks == 1 && std::abs(s.c.lockPos - 600) <= 20 && s.c.exposureHeld == 40);
  }
  {
    Sim s = lockedAt420();
    s.lens.peak = 600;
    s.exposureMoving = true;
    unsigned n = 0;
    while (!s.c.searching() && n < 300) {
      s.step();
      ++n;
    }
    assert(s.c.searching() && n >= C::kExposureHoldMax && n <= C::kExposureHoldMax + C::kEnter + C::kStable + 20);
    s.toLock();
    assert(std::abs(s.c.lockPos - 600) <= 20);
  }
}

// No hunting: a scene whose sharpness blinks between two levels every 2 s (a screen in view) with nothing moving. At most two
// searches (each ends where the lock was and widens the band), the lens within a short step of the subject all along.
static void testNoHunting()
{
  Sim s = lockedAt420();
  s.record();
  for (unsigned i = 0; i < 3000; ++i) {
    s.lens.gain = (i / 60) & 1 ? 60 : 100;
    s.step();
  }
  if (s.c.scans > 3) std::printf("  blink: scans=%u futile=%u lo=%d hi=%d\n", s.c.scans, s.c.futile, s.lo, s.hi);
  assert(s.c.scans <= 3 && s.c.relocks <= 2 && s.lo >= 420 - 45 && s.hi <= 420 + 45);
  std::printf("camera_af_host: blinking scene 100 s: %u searches after the first, lens %d..%d, backoff %u\n", s.c.scans - 1, s.lo, s.hi, s.c.backoff());
  // Then the subject really moves (and stays): found despite the backoff.
  s.lens.gain = 100;
  s.lens.peak = 520;
  s.run(C::kPersist + 60);
  s.toLock();
  if (std::abs(s.c.lockPos - 520) > 12) std::printf("  after blink: lock=%d futile=%u scans=%u\n", s.c.lockPos, s.c.futile, s.c.scans);
  assert(std::abs(s.c.lockPos - 520) <= 12);
  // Continuous motion (a pan: blur and light jumping every sample for 5 s), then still on the same subject: bounded searching
  // during the motion, the lens on the subject after it.
  Sim m = lockedAt420();
  const unsigned before = m.c.scans;
  for (unsigned i = 0; i < 150; ++i) {
    m.luma = 600 + m.lens.random(800);
    m.step(m.lens.at(m.pos) * (20 + m.lens.random(70)) / 100);
  }
  assert(m.c.changes >= 1 && m.c.scans - before <= 2);
  std::printf("camera_af_host: 5 s pan: %u scene changes, %u searches during it\n", m.c.changes, m.c.scans - before);
  m.luma = 1000;
  m.run(200);
  if (m.c.state != C::locked) m.toLock();
  if (std::abs(m.c.lockPos - 420) > 12) std::printf("  after pan: lock=%d scans=%u state=%s\n", m.c.lockPos, m.c.scans, C::name(m.c.state));
  assert(m.c.state == C::locked && std::abs(m.c.lockPos - 420) <= 12);
}

// The live switch (machdep.piano_camera_caf): off keeps the lens; on again judges the scene as after a change.
static void testSwitch()
{
  Sim s = lockedAt420();
  s.c.setContinuous(false);
  s.lens.peak = 600;
  s.record();
  s.run(300);
  assert(s.lo == s.hi && s.c.scans == 1 && s.c.state == C::locked && !s.c.report().caf);
  s.c.setContinuous(true);
  assert(s.c.state == C::changed && s.c.reason == C::reasonEnable);
  s.run(40);
  s.toLock();
  assert(s.c.relocks == 1 && std::abs(s.c.lockPos - 600) <= 20);
  // Off and on again over an unchanged scene: no search.
  s.run(C::kHoldoff + 5);
  s.c.setContinuous(false);
  s.run(10);
  s.c.setContinuous(true);
  s.record();
  s.run(100);
  assert(s.lo == s.hi && s.c.scans == 2 && s.c.recoveries == 1 && s.c.state == C::locked);
  // Off during a change: back to locked at once. Off from the start: the first search still runs (focus once a stream).
  s.lens.peak = 300;
  s.run(C::kEnter + 1);
  assert(s.c.state == C::changed);
  s.c.setContinuous(false);
  assert(s.c.state == C::locked);
  Sim once(Lens{700, 45, 450000, 98000, 10});
  once.c.setContinuous(false);
  once.toLock();
  assert(std::abs(once.c.lockPos - 700) <= 10);
  once.lens.peak = 200;
  once.record();
  once.run(300);
  assert(once.lo == once.hi && once.c.scans == 1);
  // The report carries what the sysctl shows.
  const Report r = s.c.report();
  assert(r.state == C::locked && r.caf == 0 && r.scans == s.c.scans && r.lockPos == s.c.lockPos && r.lastSharp == s.c.lastSharp);
  assert(r.recoveries == s.c.recoveries && r.changes == s.c.changes && r.fulls + r.locals == r.scans);
}

// Manual control: held ignores samples; restart searches again (full) from where the lens is.
static void testManual()
{
  Lens lens{700, 90, 400000, 20000, 10};
  C c;
  assert(c.feed(5, 0) == kNone && c.state == C::off);   // never begun
  c.begin(0, 1023);
  assert(c.waiting() && !c.searching());
  c.hold();
  for (unsigned i = 0; i < 50; ++i) assert(c.feed(lens.at(900), 900) == kNone);
  assert(c.state == C::held && c.scans == 0);
  c.restart();
  int pos = 900;
  for (unsigned n = 0; n < 200 && (n == 0 || c.state != C::locked); ++n) {
    const int next = c.feed(lens.at(pos), pos);
    if (next != kNone) pos = next;
  }
  assert(c.state == C::locked && std::abs(c.lockPos - 700) <= 20 && c.relocks == 0);
  c.end();
  assert(c.feed(1, 1) == kNone && c.state == C::off);
  c.restart();
  assert(c.state == C::off);
  assert(!strcmp(C::name(C::changed), "changed") && !strcmp(C::name(C::local), "local") && !strcmp(C::kindName(C::kindLocal), "local"));
}

int main()
{
  testSharpness();
  testFullSearch();
  testRecordedCurve();
  testNoSearchChanges();
  testMoves();
  testExposureHold();
  testNoHunting();
  testSwitch();
  testManual();
  std::printf("camera_af_host: OK\n");
  return 0;
}
