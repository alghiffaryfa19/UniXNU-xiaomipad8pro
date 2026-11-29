// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCamera: continuous contrast autofocus for the rear camera on the Spectra pixel path (piano-camera-af=1). Pure arithmetic:
// a sharpness measure on the NV12 luma the hardware ISP wrote, and the state machine that turns one sample per settled lens
// position into the next lens position. Nothing here touches hardware: Stream (CameraStream.h) feeds it frames and hands its moves
// to Gt9764.
// The search (start where the lens is, climb in sixteenths of the range while the sharpness rises, stop once it has fallen twice
// below the peak, turn round once, refine by a parabola and a quarter-step pass, verify) and its constants are the Ubuntu port's
// piano-camerad (yzddmr6/xiaomipad-8pro-mainline 245995e, MIT; package/PianoCamera/UPSTREAM), re-written in integer arithmetic for
// the kernel; the sharpness is normalised by the squared mean luma (an exposure step does not look like a focus change).
// Continuous focus on top of it (as a phone or Mac camera keeps focus): a locked lens watches the smoothed sharpness and the scene
// luminance (exposure removed); a departure from the lock that lasts counts as a scene change; the change is judged once the
// scene has steadied: back to the locked sharpness = no search (a hand through the frame, a change of light), a moderate change =
// a short search around the lens (a step each way, then a climb), a large one or a local search that finds no peak = the full
// search. Samples taken while exposure is moving say nothing about focus and are skipped (bounded). Entry and return bands differ
// (hysteresis), and searches that end where the last lock was widen the entry band (no hunting).
// The TFE's own focus statistics (STATS_AF_BHIST, write master 15) are not used: their module layout is not documented.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianocamera {
namespace af {

constexpr uint32_t kDarkMean = 16;   // a centre mean luma below this is too dark to judge

// Horizontal gradient energy of the centre third of the luma plane (every fourth row, every second column, two columns apart),
// per squared mean luma, x 2^24. Differences of at most 2 codes are noise. 0 for a frame too small or too dark to judge.
// `meanOut` (optional) receives the centre's mean luma (0 when nothing was measured).
inline uint32_t sharpness(const uint8_t *y, uint32_t stride, uint32_t w, uint32_t h, uint32_t *meanOut = nullptr)
{
  if (meanOut) *meanOut = 0;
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
  if (meanOut) *meanOut = uint32_t(mean);
  if (mean < kDarkMean) return 0;
  const uint64_t s = grad * 65536 / n * 256 / (mean * mean);
  return s > 0xffffffffu ? 0xffffffffu : uint32_t(s);
}

constexpr int kNone = -1;

// One sample with the lens settled.
struct Sample {
  uint32_t sharp = 0;
  uint32_t luma = 0;              // scene luminance with exposure and gain divided out (any unit); 0 = unknown: no luminance test
  bool valid = true;              // false: too dark to judge
  bool exposureMoving = false;    // exposure was just changed or is still converging: the sample says nothing about focus
};

// The state for the user-visible report (machdep.piano_camera_af_state).
struct Report {
  uint8_t state = 0, kind = 0, reason = 0, caf = 0, backoff = 0, flat = 0;
  unsigned scans = 0, fulls = 0, locals = 0, escalations = 0, relocks = 0, recoveries = 0, changes = 0, locks = 0, exposureHeld = 0;
  int lockPos = -1;
  uint32_t lockSharp = 0, lockLuma = 0, lastSharp = 0, lastLuma = 0;
};

class Continuous {
 public:
  enum State : uint8_t { off, wait, scan, fine, verify, locked, held, local, changed };
  enum Kind : uint8_t { kindNone, kindFull, kindLocal };
  enum Reason : uint8_t { reasonNone, reasonSharp, reasonLuma, reasonBoth, reasonDark, reasonEnable };

  static constexpr unsigned kHist = 40;            // samples kept per search (a full sweep and a reversal fit)
  static constexpr unsigned kSteps = 16;           // full search climb step: the range in this many steps
  static constexpr unsigned kHoldoff = 30;         // samples after a lock before a change is looked for; the reference settles
  static constexpr unsigned kEnter = 6;            // samples in a row outside the entry band before the scene counts as changed
  static constexpr unsigned kStable = 15;          // steady samples in a row before a changed scene is judged (0.5 s)
  static constexpr unsigned kChangedMax = 90;      // a scene that never steadies (continuous motion) is judged after this many
  static constexpr unsigned kExposureHoldMax = 60; // samples in a row an exposure change may hold focus; then they count again
  static constexpr unsigned kQuiet = 900;          // samples in a row inside the narrow band that clear the backoff (30 s)
  static constexpr unsigned kPersist = 150;        // with a backoff: samples in a row outside the narrow band that still count
  static constexpr int kLocalStep = 32;            // a short search's step (about the depth of focus's half-width on this lens)
  static constexpr unsigned kLocalMax = 10;        // a short search that is still climbing after this many samples goes full
  static constexpr int kSameCodes = 20;            // a search ending this close to the last lock found nothing new
  static constexpr uint32_t kSharpFloor = 8192;    // sharpness compared as at least this (a featureless scene's ratios are noise)
  static constexpr unsigned kBackoffMax = 2;

  State state = off;
  Kind kind = kindNone;          // the current or last search
  Reason reason = reasonNone;    // why the scene last counted as changed
  unsigned scans = 0, locks = 0, relocks = 0;  // searches started (of any kind), locks reached, searches started by a scene change
  unsigned fulls = 0, locals = 0, escalations = 0;   // full and short searches, short searches that turned into a full one
  unsigned changes = 0, recoveries = 0;        // scene changes seen, of them judged with no search
  unsigned exposureHeld = 0;                   // samples skipped while exposure moved
  unsigned futile = 0;                         // searches in a row that ended where the last lock was (the backoff level)
  unsigned samples = 0;                        // of the current (or last) search
  int lockPos = kNone;
  uint32_t lockSharp = 0, lockLuma = 0, best = 0, floor = 0;
  uint32_t lastSharp = 0, lastLuma = 0, filteredSharp = 0, filteredLuma = 0;
  bool flat = false;                           // the last lock saw no peak
  bool continuous = true;                      // the live switch: off = a lock stays (focus once per start or request)

  void begin(int min, int max)
  {
    *this = Continuous{};
    min_ = min;
    max_ = max;
    state = wait;
  }
  void end() { state = off; }
  void hold() { if (state != off) state = held; }          // a manual position: no search until restart()
  void restart() { if (state != off) state = wait; }       // a requested search: full, from where the lens is
  bool searching() const { return state == scan || state == fine || state == verify || state == local; }
  bool waiting() const { return state == wait; }
  unsigned backoff() const { return futile < kBackoffMax ? futile : kBackoffMax; }
  // The live switch. Off: a lock stays where it is (a search under way still ends). On again: the scene is judged against the
  // lock as after a change (no search when it still fits).
  void setContinuous(bool on)
  {
    if (on == continuous) return;
    continuous = on;
    if (!on && state == changed) {
      state = locked;
      disturbed_ = 0;
    } else if (on && state == locked) {
      enterChanged(reasonEnable);
    }
  }
  static const char *name(State s)
  {
    static const char *const names[] = {"off", "wait", "scan", "fine", "verify", "locked", "held", "local", "changed"};
    return s <= changed ? names[s] : "?";
  }
  static const char *kindName(Kind k)
  {
    static const char *const names[] = {"none", "full", "local"};
    return k <= kindLocal ? names[k] : "?";
  }
  static const char *reasonName(Reason r)
  {
    static const char *const names[] = {"none", "sharpness", "luminance", "both", "dark", "enabled"};
    return r <= reasonEnable ? names[r] : "?";
  }
  Report report() const
  {
    Report r;
    r.state = state;
    r.kind = kind;
    r.reason = reason;
    r.caf = continuous;
    r.backoff = uint8_t(backoff());
    r.flat = flat;
    r.scans = scans;
    r.fulls = fulls;
    r.locals = locals;
    r.escalations = escalations;
    r.relocks = relocks;
    r.recoveries = recoveries;
    r.changes = changes;
    r.locks = locks;
    r.exposureHeld = exposureHeld;
    r.lockPos = lockPos;
    r.lockSharp = lockSharp;
    r.lockLuma = lockLuma;
    r.lastSharp = lastSharp;
    r.lastLuma = lastLuma;
    return r;
  }

  // One sharpness sample taken with the lens settled at `pos` (no luminance, exposure steady).
  int feed(uint32_t sh, int pos)
  {
    Sample s;
    s.sharp = sh;
    return feed(s, pos);
  }

  // One sample taken with the lens settled at `pos`. The position to move to, or kNone to stay. In `wait` the caller decides when
  // the first sample is due (exposure settled); that sample starts the full search.
  int feed(const Sample &s, int pos)
  {
    lastSharp = s.sharp;
    lastLuma = s.luma;
    switch (state) {
    case off:
    case held:
      return kNone;
    case locked:
    case changed:
      if (!watch(s, pos)) return kNone;
      break;   // a search started with this sample as its first
    case verify:
      // a parabola that missed: fall back to the best sample
      if (uint64_t(s.sharp) * 100 < uint64_t(best) * 85 && pos != bestPos_) return bestPos_;
      lockAt(s, pos);
      return kNone;
    case wait:
      fromChange_ = false;
      startFull(pos);
      break;
    case scan:
    case fine:
    case local:
      break;
    }
    record(s.sharp, pos);
    return state == local ? stepLocal(s.sharp, pos) : stepFull(pos);
  }

  unsigned histCount() const { return n_; }
  int histPos(unsigned i) const { return histPos_[i]; }
  uint32_t histVal(unsigned i) const { return histVal_[i]; }

 private:
  int min_ = 0, max_ = 1023;
  int step_ = 1, dir_ = 1, origin_ = 0, bestPos_ = 0;
  unsigned drops_ = 0, n_ = 0;
  bool reversed_ = false, haveBest_ = false, haveFloor_ = false;
  int fine_[2] = {kNone, kNone};
  int histPos_[kHist] = {};
  uint32_t histVal_[kHist] = {};
  // the watch over a lock
  unsigned age_ = 0, disturbed_ = 0, stable_ = 0, waited_ = 0, exposureRun_ = 0, quiet_ = 0, persist_ = 0;
  Reason pending_ = reasonNone;
  bool fromChange_ = false;
  int prevLockPos_ = kNone;
  // the short search
  unsigned phase_ = 0, plateau_ = 0;
  uint32_t originVal_ = 0, prevLockSharp_ = 0;
  bool prevFlat_ = false;

  int clamp(int pos) const { return pos < min_ ? min_ : pos > max_ ? max_ : pos; }
  static int moveTo(int next, int pos) { return next == pos ? kNone : next; }
  static uint32_t atLeast(uint32_t v) { return v < kSharpFloor ? kSharpFloor : v; }
  // v within [lo, hi] percent of ref
  static bool inBand(uint32_t v, uint32_t ref, uint32_t lo, uint32_t hi)
  {
    return uint64_t(v) * 100 >= uint64_t(ref) * lo && uint64_t(v) * 100 <= uint64_t(ref) * hi;
  }
  static bool near(uint32_t v, uint32_t ref, uint32_t percent)
  {
    const uint64_t d = v > ref ? v - ref : ref - v;
    return d * 100 <= uint64_t(ref) * percent;
  }
  static uint32_t ema(uint32_t f, uint32_t v) { return uint32_t(int64_t(f) + (int64_t(v) - int64_t(f)) / 4); }
  void filter(const Sample &s)
  {
    filteredSharp = ema(filteredSharp, s.sharp);
    filteredLuma = !s.luma ? 0 : filteredLuma ? ema(filteredLuma, s.luma) : s.luma;
  }

  // A change: the filters restart from the sample that made it (when it was a valid one), so that the new scene is tracked at
  // once and its steadiness judged on itself.
  void enterChanged(Reason r, const Sample *s = nullptr)
  {
    if (s && s->valid) {
      filteredSharp = s->sharp;
      filteredLuma = s->luma;
    }
    state = changed;
    reason = r;
    pending_ = reasonNone;
    ++changes;
    stable_ = waited_ = disturbed_ = quiet_ = persist_ = 0;
  }

  // The watch over a lock (states locked and changed). True when a search has started (this sample is its first).
  bool watch(const Sample &s, int pos)
  {
    if (!continuous) return false;
    if (s.exposureMoving && exposureRun_ < kExposureHoldMax) {
      ++exposureRun_;
      ++exposureHeld;
      stable_ = 0;
      return false;
    }
    if (!s.exposureMoving) exposureRun_ = 0;
    if (state == locked) {
      if (s.valid) filter(s);
      if (age_ < kHoldoff) {
        // The reference becomes the settled average of the first samples after the lock (a single sample is noisy).
        if (++age_ == kHoldoff && s.valid) {
          lockSharp = filteredSharp;
          lockLuma = filteredLuma;
        }
        return false;
      }
      // With a backoff the entry band is wider; the narrow band still decides when the backoff ends (a scene that stayed inside
      // it for kQuiet samples) and catches a departure that lasts (kPersist samples in a row: a real move, not a blinking scene).
      const Reason narrow = s.valid ? departure(0) : reasonDark, r = s.valid ? departure(backoff()) : reasonDark;
      quiet_ = narrow == reasonNone ? quiet_ + 1 : 0;
      if (quiet_ >= kQuiet) futile = 0;
      persist_ = narrow != reasonNone && r == reasonNone ? persist_ + 1 : 0;
      if (r != reasonNone) pending_ = r;
      disturbed_ = r != reasonNone ? disturbed_ + 1 : 0;
      if (disturbed_ >= kEnter) enterChanged(pending_, &s);
      else if (persist_ >= kPersist) enterChanged(narrow, &s);
      return false;
    }
    // changed: wait until the scene has steadied (in the dark: however long it takes), then judge it against the lock.
    if (!s.valid) {
      stable_ = 0;
      return false;
    }
    ++waited_;
    const uint32_t ps = filteredSharp, pl = filteredLuma;
    filter(s);
    const bool steady = near(s.sharp, ps, 12) && (!s.luma || !pl || near(s.luma, pl, 6));
    stable_ = steady ? stable_ + 1 : 0;
    if (stable_ < kStable && waited_ < kChangedMax) return false;
    const uint32_t ref = atLeast(lockSharp), cur = atLeast(filteredSharp);
    if (inBand(cur, ref, 85, 118)) {
      // As sharp as at the lock: a passing disturbance or a change of light. No search; the light now is the reference.
      state = locked;
      ++recoveries;
      disturbed_ = 0;
      lockLuma = filteredLuma;
      return false;
    }
    const bool lumaBig = lockLuma && filteredLuma && !inBand(filteredLuma, lockLuma, 50, 200);
    ++relocks;
    fromChange_ = true;
    if (!inBand(cur, ref, 40, 250) || lumaBig) startFull(pos);
    else startLocal(pos);
    return true;
  }

  // Which way the smoothed sample has left the lock, if it has: the entry band at a backoff level (0 = the narrow one).
  Reason departure(unsigned b) const
  {
    static constexpr uint32_t lo[] = {70, 55, 40}, hi[] = {145, 180, 250}, lumaLo[] = {75, 65, 55}, lumaHi[] = {133, 154, 182};
    const bool sh = !inBand(atLeast(filteredSharp), atLeast(lockSharp), lo[b], hi[b]);
    const bool lu = lockLuma && filteredLuma && !inBand(filteredLuma, lockLuma, lumaLo[b], lumaHi[b]);
    return sh && lu ? reasonBoth : sh ? reasonSharp : lu ? reasonLuma : reasonNone;
  }

  void lockAt(const Sample &s, int pos)
  {
    // Anti-hunting: a search a scene change started that ended where the last lock was found nothing; two in a row widen the
    // entry band, a search that moved the lens (or one that was asked for) narrows it again.
    if (fromChange_ && prevLockPos_ != kNone && (pos > prevLockPos_ ? pos - prevLockPos_ : prevLockPos_ - pos) <= kSameCodes)
      ++futile;
    else
      futile = 0;
    if (kind == kindFull) flat = uint64_t(best) * 10 <= uint64_t(floor) * 16;
    else flat = prevFlat_ && uint64_t(best) * 100 < uint64_t(floor) * 108;
    lockSharp = filteredSharp = s.sharp;
    lockLuma = filteredLuma = s.luma;
    lockPos = prevLockPos_ = pos;
    age_ = disturbed_ = exposureRun_ = quiet_ = persist_ = 0;
    state = locked;
    ++locks;
  }

  void resetSearch(int pos)
  {
    origin_ = pos;
    reversed_ = haveBest_ = haveFloor_ = false;
    drops_ = n_ = samples = 0;
    best = floor = 0;
    fine_[0] = fine_[1] = kNone;
    prevLockSharp_ = lockSharp;
    prevFlat_ = flat;
  }
  void startFull(int pos)
  {
    resetSearch(pos);
    step_ = (max_ - min_) / int(kSteps);
    if (step_ < 1) step_ = 1;
    dir_ = pos <= (min_ + max_) / 2 ? 1 : -1;
    state = scan;
    kind = kindFull;
    ++scans;
    ++fulls;
  }
  void startLocal(int pos)
  {
    resetSearch(pos);
    phase_ = plateau_ = 0;
    state = local;
    kind = kindLocal;
    ++scans;
    ++locals;
  }

  void record(uint32_t sh, int pos)
  {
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
  }

  // The full search after the sample was recorded.
  int stepFull(int pos)
  {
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

  // The short search after the sample was recorded: the origin, a step one way, a step the other way when the first did not rise,
  // then a climb in the rising direction until the sharpness falls; the parabola and the verification of the full search.
  int stepLocal(uint32_t sh, int pos)
  {
    const auto rose = [](uint32_t v, uint32_t than) { return uint64_t(v) * 100 > uint64_t(than) * 105; };
    switch (phase_) {
    case 0: {
      originVal_ = sh;
      phase_ = 1;
      dir_ = pos + kLocalStep <= max_ ? 1 : -1;
      const int next = clamp(origin_ + dir_ * kLocalStep);
      return next != pos ? next : finishLocal(sh, pos);
    }
    case 1:
    case 2: {
      if (rose(sh, originVal_)) {
        phase_ = 3;
        return climb(sh, pos);
      }
      if (phase_ == 2) return finishLocal(sh, pos);   // the origin is the top within a step either way
      phase_ = 2;
      dir_ = -dir_;
      const int next = clamp(origin_ + dir_ * kLocalStep);
      return next != origin_ ? moveTo(next, pos) : finishLocal(sh, pos);
    }
    default:
      if (sh == best && pos == bestPos_) {
        plateau_ = 0;
        return climb(sh, pos);
      }
      if (uint64_t(sh) * 100 < uint64_t(best) * 90 || ++plateau_ >= 2) return finishLocal(sh, pos);
      return climb(sh, pos);
    }
  }
  int climb(uint32_t sh, int pos)
  {
    const int next = clamp(pos + dir_ * kLocalStep);
    if (next == pos) return finishLocal(sh, pos);
    if (samples >= kLocalMax) return escalate(sh, pos);   // still rising far from the origin: the subject moved a long way
    return next;
  }
  int finishLocal(uint32_t sh, int pos)
  {
    // Nothing within a step either way and well below the old lock: the subject is far from here.
    const bool noPeak = uint64_t(best) * 100 < uint64_t(floor) * 108;
    if (noPeak && uint64_t(best) * 10 < uint64_t(prevLockSharp_) * 6) return escalate(sh, pos);
    state = verify;
    return moveTo(peak(), pos);
  }
  int escalate(uint32_t sh, int pos)
  {
    ++escalations;
    startFull(pos);   // (keeps the reference of the lock before: lockSharp and flat do not change during a search)
    record(sh, pos);
    return stepFull(pos);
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
