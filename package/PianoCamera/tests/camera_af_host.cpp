// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of CameraAf.h: the sharpness measure on synthetic NV12 luma and the continuous search against a simulated lens (a
// contrast curve over the DAC range with noise): where it locks, in how many samples, that a static scene is left alone, that a
// changed scene is searched again, and what a featureless scene does.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "CameraAf.h"

using namespace pianocamera::af;

// A lens: contrast falls off as a Lorentzian of the distance from the in-focus code; `noise` in permille of the value.
struct Lens {
  int peak, width;
  uint32_t top, base;
  unsigned noise;
  uint32_t seed = 12345;
  uint32_t at(int dac)
  {
    const int64_t d = dac - peak, w2 = int64_t(width) * width;
    uint64_t v = base + uint64_t(top) * w2 / (w2 + d * d);
    seed = seed * 1664525u + 1013904223u;
    const int64_t jitter = int64_t((seed >> 8) % (2 * noise + 1)) - noise;
    v = uint64_t(int64_t(v) + int64_t(v) * jitter / 1000);
    return uint32_t(v);
  }
};

struct Run {
  int pos = 0;
  unsigned moves = 0, samples = 0;
  // Feed until locked (or the sample budget ends). The samples used.
  unsigned search(Continuous &c, Lens &lens, unsigned budget = 200)
  {
    unsigned n = 0;
    while (n < budget && c.state != Continuous::locked) {
      const int next = c.feed(lens.at(pos), pos);
      ++n;
      if (next != kNone) {
        assert(next >= 0 && next <= 1023 && next != pos);
        pos = next;
        ++moves;
      }
    }
    samples += n;
    return n;
  }
};

static void testSharpness()
{
  enum { w = 1920, h = 1080 };
  static uint8_t y[w * h];
  const auto texture = [&](int mean, int amp) {
    for (unsigned r = 0; r < h; ++r)
      for (unsigned x = 0; x < w; ++x) y[r * w + x] = uint8_t((x & 3) < 2 ? mean + amp : mean - amp);
  };
  texture(120, 0);
  assert(sharpness(y, w, w, h) == 0);                       // flat
  texture(120, 1);
  assert(sharpness(y, w, w, h) == 0);                       // a 2-code difference is noise
  texture(120, 20);
  const uint32_t a = sharpness(y, w, w, h);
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
  // Too dark to judge, too small, no buffer.
  texture(8, 4);
  assert(sharpness(y, w, w, h) == 0);
  assert(sharpness(y, w, 64, 32) == 0 && sharpness(nullptr, w, w, h) == 0 && sharpness(y, 100, w, h) == 0);
  // The stride is honoured.
  static uint8_t padded[2048 * 96];
  for (unsigned r = 0; r < 96; ++r)
    for (unsigned x = 0; x < 2048; ++x) padded[r * 2048 + x] = x < 1920 ? uint8_t((x & 3) < 2 ? 140 : 100) : 0;
  assert(sharpness(padded, 2048, 1920, 96) > 1000);
}

static void testSearch()
{
  // Every in-focus code from one end to the other: the lock is within a quarter step of it, in a bounded number of samples.
  unsigned worst = 0, worstError = 0;
  for (int peak = 0; peak <= 1023; peak += 31) {
    for (int start : {0, 500, 1023}) {
      Lens lens{peak, 90, 400000, 20000, 15};
      Continuous c;
      c.begin(0, 1023);
      Run run;
      run.pos = start;
      const unsigned n = run.search(c, lens);
      const unsigned error = unsigned(std::abs(c.lockPos - peak));
      if (n > worst) worst = n;
      if (error > worstError) worstError = error;
      if (c.state != Continuous::locked || error > 20 || c.flat)
        std::printf("  search peak=%d start=%d: state=%s lock=%d samples=%u flat=%u\n", peak, start, Continuous::name(c.state), c.lockPos, n, c.flat);
      assert(c.state == Continuous::locked && c.scans == 1 && c.locks == 1 && error <= 20 && !c.flat);
      assert(run.pos == c.lockPos && c.lockSharp > 300000);
    }
  }
  std::printf("camera_af_host: worst search %u samples, worst error %u codes\n", worst, worstError);
  // A full sweep and one reversal is the bound: 17 + 17 + the fine pass and its verification.
  assert(worst <= 40);

  // From the parked lens (code 0) to an object at a middle distance: the climb stops two samples past the peak.
  {
    Lens lens{420, 90, 400000, 20000, 0};
    Continuous c;
    c.begin(0, 1023);
    Run run;
    const unsigned n = run.search(c, lens);
    assert(c.state == Continuous::locked && std::abs(c.lockPos - 420) <= 8 && n <= 14);
    // Static: 600 more samples (20 s) with 4 % noise never move the lens.
    lens.noise = 40;
    for (unsigned i = 0; i < 600; ++i) assert(c.feed(lens.at(run.pos), run.pos) == kNone);
    assert(c.state == Continuous::locked && c.scans == 1 && c.relocks == 0);
    // A short disturbance (a hand through the frame, 15 samples) does not start a search either.
    for (unsigned i = 0; i < 15; ++i) assert(c.feed(1000, run.pos) == kNone);
    for (unsigned i = 0; i < 30; ++i) assert(c.feed(lens.at(run.pos), run.pos) == kNone);
    assert(c.scans == 1);
    // The object moves away (in focus at 150 now): the sharpness stays low, after 20 samples a new search finds it.
    lens.peak = 150;
    lens.noise = 15;
    unsigned waited = 0;
    while (c.state == Continuous::locked && waited < 100) {
      const int next = c.feed(lens.at(run.pos), run.pos);
      ++waited;
      if (next != kNone) run.pos = next;
    }
    assert(waited == Continuous::kLostFrames && c.relocks == 1 && c.scans == 2);
    run.search(c, lens);
    assert(c.state == Continuous::locked && std::abs(c.lockPos - 150) <= 20 && c.locks == 2);
    // A sharper scene at another distance (a page held up close) also starts one.
    lens.peak = 800;
    lens.top = 3000000;
    lens.width = 400;   // (a broad curve: already twice the locked sharpness where the lens stands)
    waited = 0;
    while (c.state == Continuous::locked && waited < 100) {
      const int next = c.feed(lens.at(run.pos), run.pos);
      ++waited;
      if (next != kNone) run.pos = next;
    }
    assert(c.relocks == 2);
    run.search(c, lens);
    assert(c.state == Continuous::locked && std::abs(c.lockPos - 800) <= 63);   // (within a coarse step: that curve is nearly flat there)
  }

  // Not before the holdoff: right after a lock the sharpness may still move (exposure resumes) without a new search.
  {
    Lens lens{300, 90, 400000, 20000, 0};
    Continuous c;
    c.begin(0, 1023);
    Run run;
    run.search(c, lens);
    for (unsigned i = 0; i < Continuous::kHoldoff; ++i) assert(c.feed(10, run.pos) == kNone && c.state == Continuous::locked);
  }

  // A featureless scene (no peak anywhere): one sweep, a lock marked flat, bounded; then left alone.
  {
    Lens lens{500, 90, 0, 50000, 20};
    Continuous c;
    c.begin(0, 1023);
    Run run;
    const unsigned n = run.search(c, lens);
    assert(c.state == Continuous::locked && c.flat && n <= 40 && c.scans == 1);
    for (unsigned i = 0; i < 300; ++i) assert(c.feed(lens.at(run.pos), run.pos) == kNone);
    assert(c.scans == 1);
  }

  // Manual control: held ignores samples; restart searches again from where the lens is.
  {
    Lens lens{700, 90, 400000, 20000, 10};
    Continuous c;
    assert(c.feed(5, 0) == kNone && c.state == Continuous::off);   // never begun
    c.begin(0, 1023);
    assert(c.waiting() && !c.searching());
    c.hold();
    for (unsigned i = 0; i < 50; ++i) assert(c.feed(lens.at(900), 900) == kNone);
    assert(c.state == Continuous::held && c.scans == 0);
    c.restart();
    Run run;
    run.pos = 900;
    run.search(c, lens);
    assert(c.state == Continuous::locked && std::abs(c.lockPos - 700) <= 20);
    c.end();
    assert(c.feed(1, 1) == kNone && c.state == Continuous::off);
    c.restart();
    assert(c.state == Continuous::off);
  }
}

int main()
{
  testSharpness();
  testSearch();
  std::printf("camera_af_host: OK\n");
  return 0;
}
