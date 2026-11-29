// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCamera: continuous contrast autofocus for the rear camera on the Spectra pixel path (piano-camera-af=1). Pure arithmetic:
// a sharpness measure on the NV12 luma the hardware ISP wrote, and the search that turns one sample per settled lens position into
// the next lens position. Nothing here touches hardware: Stream (CameraStream.h) feeds it frames and hands its moves to Gt9764.
// The method (start where the lens is, climb in sixteenths of the range while the sharpness rises, stop once it has fallen twice
// below the peak, turn round once, refine by a parabola and a quarter-step pass, verify, then watch the locked sharpness) and its
// constants are the Ubuntu port's piano-camerad (yzddmr6/xiaomipad-8pro-mainline 245995e, MIT; package/PianoCamera/UPSTREAM),
// re-written in integer arithmetic for the kernel. Two changes: the sharpness is normalised by the squared mean luma (so an
// exposure step does not look like a focus change), and a locked lens searches again when the sharpness has moved either way.
// The TFE's own focus statistics (STATS_AF_BHIST, write master 15) are not used: their module layout is not documented.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianocamera {
namespace af {

// Horizontal gradient energy of the centre third of the luma plane (every fourth row, every second column, two columns apart),
// per squared mean luma, x 2^24. Differences of at most 2 codes are noise. 0 for a frame too small or too dark to judge.
inline uint32_t sharpness(const uint8_t *y, uint32_t stride, uint32_t w, uint32_t h)
{
  if (!y || w < 96 || h < 48 || stride < w) return 0;
  uint64_t grad = 0, luma = 0, n = 0;
  for (uint32_t r = h / 3; r < 2 * h / 3; r += 4) {
    const uint8_t *p = y + size_t(r) * stride;
    for (uint32_t x = w / 3; x < 2 * w / 3; x += 2) {
      const int d = int(p[x + 2]) - int(p[x]);
      if (d > 2 || d < -2) grad += uint64_t(d * d);
      luma += p[x];
      ++n;
    }
  }
  const uint64_t mean = n ? luma / n : 0;
  if (mean < 16) return 0;
  const uint64_t s = grad * 65536 / n * 256 / (mean * mean);
  return s > 0xffffffffu ? 0xffffffffu : uint32_t(s);
}

constexpr int kNone = -1;

class Continuous {
 public:
  enum State : uint8_t { off, wait, scan, fine, verify, locked, held };
  static constexpr unsigned kHist = 40;          // samples kept per search (a full sweep and a reversal fit)
  static constexpr unsigned kSteps = 16;         // climb step: the range in this many steps
  static constexpr unsigned kLostFrames = 20;    // samples in a row off the locked sharpness before a new search
  static constexpr unsigned kHoldoff = 30;       // samples after a lock before it can be given up

  State state = off;
  unsigned scans = 0, locks = 0, relocks = 0;    // searches started, locks reached, searches started from a lock
  unsigned samples = 0;                          // of the current (or last) search
  int lockPos = kNone;
  uint32_t lockSharp = 0, best = 0, floor = 0;
  bool flat = false;                             // the last search saw no peak (best <= 1.6 x floor)

  void begin(int min, int max)
  {
    *this = Continuous{};
    min_ = min;
    max_ = max;
    state = wait;
  }
  void end() { state = off; }
  void hold() { if (state != off) state = held; }          // a manual position: no search until restart()
  void restart() { if (state != off) state = wait; }
  bool searching() const { return state == scan || state == fine || state == verify; }
  bool waiting() const { return state == wait; }
  static const char *name(State s)
  {
    static const char *const names[] = {"off", "wait", "scan", "fine", "verify", "locked", "held"};
    return names[s];
  }

  // One sharpness sample taken with the lens settled at `pos`. The position to move to, or kNone to stay. In `wait` the caller
  // decides when the first sample is due (exposure settled); that sample starts the search.
  int feed(uint32_t sh, int pos)
  {
    switch (state) {
    case off:
    case held:
      return kNone;
    case locked: {
      ++age_;
      const bool moved = uint64_t(sh) * 10 < uint64_t(lockSharp) * 6 || uint64_t(sh) * 6 > uint64_t(lockSharp) * 10;
      lost_ = moved && age_ > kHoldoff ? lost_ + 1 : 0;
      if (lost_ < kLostFrames) return kNone;
      ++relocks;
      start(pos);
      break;
    }
    case verify:
      // a parabola that missed: fall back to the best sample
      if (uint64_t(sh) * 100 < uint64_t(best) * 85 && pos != bestPos_) return bestPos_;
      lockSharp = sh;
      lockPos = pos;
      lost_ = age_ = 0;
      flat = uint64_t(best) * 10 <= uint64_t(floor) * 16;
      state = locked;
      ++locks;
      return kNone;
    case wait:
      start(pos);
      break;
    case scan:
    case fine:
      break;
    }

    if (n_ < kHist) {
      histPos_[n_] = pos;
      histVal_[n_] = sh;
      ++n_;
    }
    ++samples;
    if (!haveBest_ || sh > best) {
      best = sh;
      bestPos_ = pos;
      haveBest_ = true;
      drops_ = 0;
    } else if (uint64_t(sh) * 100 < uint64_t(best) * 85) {
      ++drops_;
    }
    if (!haveFloor_ || sh < floor) {
      floor = sh;
      haveFloor_ = true;
    }
    const bool peaked = uint64_t(best) * 10 > uint64_t(floor) * 16;

    if (state == fine) {
      // the samples around the coarse estimate, then the parabola through all of them
      for (int &f : fine_) {
        if (f < 0) continue;
        const int next = f;
        f = kNone;
        if (next != pos) return next;
      }
      state = verify;
      return moveTo(peak(), pos);
    }

    // (The last step of a climb is shortened to the end of the range, so that the ends themselves are sampled: the reference
    // stops a step short of them.)
    int next = clamp(pos + dir_ * step_);
    if (next != pos && n_ < kHist && !(drops_ >= 2 && peaked)) return next;
    // Past a peak, or at the end of the range. Turn round once if the first direction never rose above the start (the peak lies
    // the other way) or found nothing but a flat curve.
    if (!reversed_ && (bestPos_ == origin_ || !peaked)) {
      next = clamp(origin_ - dir_ * step_);
      dir_ = -dir_;
      reversed_ = true;
      drops_ = 0;
      if (next != origin_ && n_ < kHist) return moveTo(next, pos);
    }
    const int p = peak();
    fine_[0] = clamp(p - step_ / 4);
    fine_[1] = clamp(p + step_ / 4);
    state = fine;
    return moveTo(p, pos);
  }

  unsigned histCount() const { return n_; }
  int histPos(unsigned i) const { return histPos_[i]; }
  uint32_t histVal(unsigned i) const { return histVal_[i]; }

 private:
  int min_ = 0, max_ = 1023;
  int step_ = 1, dir_ = 1, origin_ = 0, bestPos_ = 0;
  unsigned drops_ = 0, n_ = 0, lost_ = 0, age_ = 0;
  bool reversed_ = false, haveBest_ = false, haveFloor_ = false;
  int fine_[2] = {kNone, kNone};
  int histPos_[kHist] = {};
  uint32_t histVal_[kHist] = {};

  int clamp(int pos) const { return pos < min_ ? min_ : pos > max_ ? max_ : pos; }
  static int moveTo(int next, int pos) { return next == pos ? kNone : next; }
  void start(int pos)
  {
    step_ = (max_ - min_) / int(kSteps);
    if (step_ < 1) step_ = 1;
    dir_ = pos <= (min_ + max_) / 2 ? 1 : -1;
    origin_ = pos;
    reversed_ = haveBest_ = haveFloor_ = false;
    drops_ = n_ = samples = 0;
    best = floor = 0;
    fine_[0] = fine_[1] = kNone;
    state = scan;
    ++scans;
  }
  // The vertex of the parabola through the best sample and its nearest neighbour on each side, kept between those neighbours;
  // the best sample itself when it has no neighbour on one side or the three do not form a maximum.
  int peak() const
  {
    int l = -1, r = -1;
    for (unsigned i = 0; i < n_; ++i) {
      if (histPos_[i] < bestPos_ && (l < 0 || histPos_[i] > histPos_[l])) l = int(i);
      if (histPos_[i] > bestPos_ && (r < 0 || histPos_[i] < histPos_[r])) r = int(i);
    }
    if (l < 0 || r < 0) return bestPos_;
    const int64_t x0 = histPos_[l], x1 = bestPos_, x2 = histPos_[r];
    const int64_t d0 = int64_t(best) - int64_t(histVal_[l]), d2 = int64_t(best) - int64_t(histVal_[r]);   // both >= 0
    const int64_t a = x1 - x0, b = x2 - x1;                                                               // both > 0
    const int64_t den = 2 * (a * d2 + b * d0);
    if (den <= 0) return bestPos_;
    const int64_t num = a * a * d2 - b * b * d0;
    int64_t v = x1 - (num >= 0 ? (num + den / 2) / den : -((-num + den / 2) / den));
    if (v < x0) v = x0;
    if (v > x2) v = x2;
    return int(v);
  }
};

}  // namespace af
}  // namespace pianocamera
