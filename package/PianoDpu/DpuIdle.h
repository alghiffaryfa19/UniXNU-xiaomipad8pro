// SPDX-License-Identifier: GPL-2.0-or-later
// PianoDpu idle refresh (2026-11-29): a driver-internal refresh downshift under the one published 120 Hz timing, portable (host
// tests in tests/dpu_idle_host.cpp). docs/drivers/dpu.md section 4.8 is the design.
//
// The panel is a video-mode LCD: it must be streamed every frame, and its only low-power lever is the vertical front porch (the 120 Hz
// line kept, the frame stretched: modes::familyMode). macOS keeps the single 120 Hz timing it was given (IOMFBDisplayRefresh, the
// software VBL, the flip completions): PianoDpu alone stretches the VFP while nothing changes and restores 120 Hz when something does.
// The transaction is M3's verified runtime switch (DpuModeSwitch.h, vfpFamily), as an internal caller of the slices worker.
//
// Bits (piano-dpu-idle-refresh=N at boot, machdep.piano_dpu_idle_refresh live):
//   bit 0 (1)  display off (macOS display sleep, backlight off): darkHz while dark. Scan-out keeps running: stopping it needs the
//              panel's own sleep (DCS 0x28/0x10, M5, held), so the dark state is the lowest stable refresh instead;
//   bit 1 (2)  lit and static: idleHz once nothing was shown and no input came for idleMs (deepMs > 0: 60 Hz first, idleHz after
//              another deepMs);
//   bit 2 (4)  a lone frame is not activity (a blinking cursor stays low): it takes kBurstFrames frames within kBurstWindowMs;
//   bit 3 (8)  content rate: lit, no input and no display-on for idleMs, and new frames arriving at no more than ~60 per second over
//              the last kContentWindowMs (a 24/30 fps video, the lock screen's Aerial, a still desktop): kContentHz (60) instead of
//              120. Entered at <= kContentEnterFrames frames in the window, left at > kContentExitFrames (hysteresis), at once on
//              input or display on. It combines with bit 1 by taking the lower rate (a stopped picture still goes to idleHz).
// Back to 120 Hz: the first new frame (bit 2: a burst), any input report (touch, keyboard, trackpad, buttons), the display turned on
// (synchronously, before the backlight), a mode call, or the bits cleared. A failed transaction turns the mechanism off for the boot.
//
// piano-dark-idle bit 0 (2026-11-29, include/PianoDarkIdle.h): while the display-off mode holds (setDarkIdle), the dark state runs as if
// bit 0 were set, at the family's floor (10 Hz: kDarkIdleHz) instead of darkHz, and input while dark does not raise the rate: the display
// coming on is the only way up while dark (NativeGopDisplay's pre-lit point raises the GPU's DDR vote first, then PianoDpu's display-on
// call raises the rate). The user's bits and rates are untouched (the state line shows them; dark_idle=1 says the mode holds).
#pragma once
#include <stdint.h>
#include <string.h>
#include "DpuModes.h"

namespace pianodpu {
namespace idle {

constexpr unsigned kBitDark = 1u, kBitStatic = 2u, kBitBurst = 4u, kBitContent = 8u, kBitsAll = 15u;
constexpr unsigned kHighHz = modes::kInheritedModeHz;   // 120: the published rate, the only "active" one
constexpr unsigned kBurstFrames = 2;
constexpr uint32_t kBurstWindowMs = 250;
// bit 3: the measure is the number of frames (swaps) in the last kContentWindowMs, kept as the timestamps of the last kContentRing
// frames: "more than N frames in the window" is "the (N+1)th most recent frame is younger than the window".
constexpr uint32_t kContentWindowMs = 1000;
constexpr unsigned kContentEnterFrames = 60;   // <= 60 frames in the window (not at the content rate yet): go to kContentHz
constexpr unsigned kContentExitFrames = 65;    // > 65 frames in the window (already at the content rate): back to 120 Hz
constexpr unsigned kContentRing = kContentExitFrames + 1;
constexpr unsigned kContentHz = modes::kBootModeHz;   // 60: a whole number of lines in the 120 Hz VFP family
constexpr uint32_t kMinIdleMs = 100, kMaxIdleMs = 600000, kMaxDeepMs = 600000;
constexpr unsigned kDarkIdleHz = 10;          // piano-dark-idle's dark rate: the 120 Hz VFP family's floor (modes::vfpRate)
constexpr uint32_t kDisplayOnWaitMs = 150;   // the synchronous display-on call waits at least this long for 120 Hz ...
// ... and longer from a slow rate: the up-switch's worst case is the window and the latch at the old rate (two of its frames), two
// edges at 120 Hz and the colour replay (one old frame): measured on the model 34 ms from 60 Hz, 68 from 30, 201 from 10.
constexpr uint32_t displayOnWaitMs(unsigned hz)
{
  const uint32_t worst = (3u * modes::frameBudgetUs(hz ? hz : kHighHz) + 2u * modes::frameBudgetUs(kHighHz)) / 1000 + 10;
  return worst > kDisplayOnWaitMs ? worst : kDisplayOnWaitMs;
}

struct Settings {
  unsigned bits = 0;
  unsigned idleHz = 60;      // the lit static target
  unsigned darkHz = 30;      // the display-off target (stock's lowest listed rate)
  uint32_t idleMs = 1100;    // Android's idle timer (debug.sf.set_idle_timer_ms)
  uint32_t deepMs = 0;       // 0: idleHz at once; else 60 Hz first, idleHz after this much more stillness
};
constexpr bool validRate(unsigned hz) { return modes::vfpRate(hz); }
constexpr bool validIdleMs(uint32_t ms) { return ms >= kMinIdleMs && ms <= kMaxIdleMs; }
constexpr bool validDeepMs(uint32_t ms) { return ms <= kMaxDeepMs; }
constexpr bool valid(const Settings &s)
{
  return s.bits <= kBitsAll && validRate(s.idleHz) && validRate(s.darkHz) && validIdleMs(s.idleMs) && validDeepMs(s.deepMs);
}

enum class Reason : uint8_t { none, off, idle, deep, dark, frame, input, displayOn, mode, setting, content };
inline const char *reasonName(Reason r)
{
  switch (r) {
    case Reason::off: return "off";
    case Reason::idle: return "idle";
    case Reason::deep: return "deep-idle";
    case Reason::dark: return "display-off";
    case Reason::frame: return "frame";
    case Reason::input: return "input";
    case Reason::displayOn: return "display-on";
    case Reason::mode: return "mode-call";
    case Reason::setting: return "setting";
    case Reason::content: return "content-rate";
    case Reason::none: break;
  }
  return "none";
}

// The decision engine. Times in ms of a monotonic clock. Not thread safe: the kernel holds the slices' lock around every call.
class Controller {
 public:
  struct Decision {
    unsigned hz = kHighHz;   // the rate wanted now
    uint64_t nextMs = 0;     // decide again then (0: only at the next event)
    Reason why = Reason::none;
  };

  // A new configuration (validated by the caller). A change of bits or targets is not activity; the next decide() applies it.
  void configure(const Settings &s) { s_ = s; }
  // piano-dark-idle bit 0: the display-off mode holds (on) or not. Not activity; the next decide() applies it.
  void setDarkIdle(bool on) { darkIdle_ = on; }
  bool darkIdle() const { return darkIdle_; }
  // The bits and the dark rate in force (the user's, with the display-off mode's on top while it holds).
  unsigned bits() const { return s_.bits | (darkIdle_ ? kBitDark : 0u); }
  unsigned darkHz() const { return darkIdle_ ? kDarkIdleHz : s_.darkHz; }
  const Settings &settings() const { return s_; }

  // The macOS contract is established (the first verified mode call): before it nothing is lowered.
  void arm(uint64_t nowMs)
  {
    if (!armed_) armedMs_ = nowMs;
    armed_ = true;
  }
  bool armed() const { return armed_; }
  void holdFixed(unsigned hz) { armed_ = false; hz_ = hz; }

  // Each event returns true when the rate should rise now (the caller wakes the deciding thread).
  // The GPU can also ask whether this frame completes a burst with the display on.
  bool frame(uint64_t nowMs, bool *litBurst = nullptr)
  {
    ++frames_;
    cring_[chead_] = nowMs;
    chead_ = (chead_ + 1) % kContentRing;
    ring_[head_] = nowMs;
    head_ = (head_ + 1) % kBurstFrames;
    if (count_ < kBurstFrames) ++count_;
    const bool burst = count_ >= kBurstFrames && nowMs - ring_[head_] <= kBurstWindowMs;   // ring_[head_]: the oldest of the last N
    if (litBurst) *litBurst = displayOn_ && burst && ring_[head_] > displayMs_;
    if ((s_.bits & kBitBurst) && !burst) return false;
    activity(nowMs, Reason::frame);
    if (hz_ == kHighHz || (!displayOn_ && (bits() & kBitDark))) return false;   // frames while dark do not raise (decide ignores them)
    // Bit 3: at the content rate a frame wakes the worker only when the decision moved (else it would run per frame).
    return !(s_.bits & kBitContent) || decide(nowMs).hz != hz_;
  }
  bool input(uint64_t nowMs)
  {
    ++inputs_;
    lastInput_ = nowMs;
    activity(nowMs, Reason::input);
    return hz_ != kHighHz;
  }
  // The display power (true: on). On is activity: the lit timer starts from it.
  bool display(bool on, uint64_t nowMs)
  {
    if (on == displayOn_) return on && hz_ != kHighHz;
    displayOn_ = on;
    displayMs_ = nowMs;
    if (on) activity(nowMs, Reason::displayOn);
    return on ? hz_ != kHighHz : (bits() & kBitDark) != 0;
  }
  bool displayOn() const { return displayOn_; }

  Decision decide(uint64_t nowMs) const
  {
    if (!armed_) return {hz_, 0, Reason::off};
    if (broken_ || !bits()) return {kHighHz, 0, Reason::off};
    if (!displayOn_ && (bits() & kBitDark)) {
      // Input while dark (a key that will wake the display) holds 120 Hz for idleMs; frames while dark do not. Not in the display-off
      // mode: there only the display coming on raises the rate (after the GPU's DDR vote is back up).
      if (!darkIdle_ && lastInput_ >= displayMs_ && lastInput_ && nowMs < lastInput_ + s_.idleMs)
        return {kHighHz, lastInput_ + s_.idleMs, Reason::input};
      return {darkHz(), 0, Reason::dark};
    }
    const Decision st = staticDecision(nowMs);
    if (!(s_.bits & kBitContent)) return st;
    const Decision ct = contentDecision(nowMs);
    Decision r = ct.hz < st.hz ? Decision{ct.hz, 0, Reason::content} : st;
    // Decide again at the earlier of the two parts' times (a wake that changes nothing is harmless).
    r.nextMs = !st.nextMs ? ct.nextMs : !ct.nextMs ? st.nextMs : st.nextMs < ct.nextMs ? st.nextMs : ct.nextMs;
    return r;
  }

  // Frames (swaps) in the last kContentWindowMs, capped at kContentRing (the state line's content_frames).
  unsigned contentFrames(uint64_t nowMs) const
  {
    unsigned n = 0;
    for (unsigned k = 1; k <= kContentRing && k <= frames_; ++k) {
      if (nowMs - cring_[(chead_ + kContentRing - k) % kContentRing] >= kContentWindowMs) break;
      ++n;
    }
    return n;
  }

  // The rate the panel runs at now (after a committed or rolled-back switch).
  void applied(unsigned hz) { hz_ = hz; }
  unsigned hz() const { return hz_; }
  void disable() { broken_ = true; }
  void rearm() { broken_ = false; }   // after a failure, on a root write of the bits (capped by the caller: kMaxRearms)
  bool broken() const { return broken_; }
  uint64_t frames() const { return frames_; }
  uint64_t inputs() const { return inputs_; }
  Reason lastActivityReason() const { return lastWhy_; }

 private:
  // Bits 1/2 (lit, static): idleHz after idleMs without a frame or input; kHighHz while something is shown.
  Decision staticDecision(uint64_t nowMs) const
  {
    if (!(s_.bits & kBitStatic)) return {kHighHz, 0, lastWhy_ == Reason::none ? Reason::off : lastWhy_};
    const uint64_t since = lastActivity_ > armedMs_ ? lastActivity_ : armedMs_;
    const Reason active = lastActivity_ >= armedMs_ ? lastWhy_ : Reason::none;
    const uint64_t lowAt = since + s_.idleMs;
    if (nowMs < lowAt) return {kHighHz, lowAt, active == Reason::none ? Reason::idle : active};
    if (s_.deepMs && s_.idleHz < modes::kBootModeHz) {
      const uint64_t deepAt = lowAt + s_.deepMs;
      if (nowMs < deepAt) return {modes::kBootModeHz, deepAt, Reason::idle};
      return {s_.idleHz, 0, Reason::deep};
    }
    return {s_.idleHz, 0, Reason::idle};
  }
  // Bit 3 (lit): kContentHz once nothing asked for 120 Hz for idleMs and the frame rate is at or below ~60 per second. Quiet since
  // the last input, the last display-on and the arming; the measure has hysteresis (enter at <= 60 frames per window, leave at > 65).
  Decision contentDecision(uint64_t nowMs) const
  {
    if (!displayOn_) return {kHighHz, 0, Reason::content};   // lit only (the dark state is bit 0's)
    uint64_t since = armedMs_ > lastInput_ ? armedMs_ : lastInput_;
    if (displayMs_ > since) since = displayMs_;
    const uint64_t quietAt = since + s_.idleMs;
    if (nowMs < quietAt) return {kHighHz, quietAt, Reason::content};
    const unsigned limit = hz_ <= kContentHz ? kContentExitFrames : kContentEnterFrames;   // at the content rate already?
    if (frames_ > limit) {
      const uint64_t t = cring_[(chead_ + kContentRing - (limit + 1)) % kContentRing];   // the (limit+1)th most recent frame
      if (nowMs - t < kContentWindowMs) return {kHighHz, t + kContentWindowMs, Reason::content};   // too fast: look when it ages out
    }
    return {kContentHz, 0, Reason::content};
  }
  void activity(uint64_t nowMs, Reason why)
  {
    lastActivity_ = nowMs;
    lastWhy_ = why;
  }
  Settings s_;
  bool armed_ = false, broken_ = false, displayOn_ = true, darkIdle_ = false;
  uint64_t armedMs_ = 0, displayMs_ = 0, lastActivity_ = 0, lastInput_ = 0;
  Reason lastWhy_ = Reason::none;
  uint64_t ring_[kBurstFrames] = {};
  unsigned head_ = 0, count_ = 0;
  uint64_t cring_[kContentRing] = {};   // the last kContentRing frame times (bit 3)
  unsigned chead_ = 0;
  uint64_t frames_ = 0, inputs_ = 0;
  unsigned hz_ = kHighHz;
};

// Time at each rate (the state sysctl's "time at each rate"), up to kRates distinct rates plus the rest.
class RateClock {
 public:
  static constexpr unsigned kRates = 8;
  void start(unsigned hz, uint64_t nowMs)
  {
    hz_ = hz;
    sinceMs_ = nowMs;
  }
  void change(unsigned hz, uint64_t nowMs)
  {
    add(hz_, nowMs - sinceMs_);
    hz_ = hz;
    sinceMs_ = nowMs;
  }
  // ms at hz including the running interval.
  uint64_t ms(unsigned hz, uint64_t nowMs) const
  {
    uint64_t t = hz == hz_ ? nowMs - sinceMs_ : 0;
    for (unsigned i = 0; i < used_; ++i)
      if (hz_s_[i] == hz) t += ms_[i];
    return t;
  }
  unsigned used() const { return used_; }
  unsigned rateAt(unsigned i) const { return i < used_ ? hz_s_[i] : 0; }
  uint64_t otherMs() const { return otherMs_; }
  unsigned current() const { return hz_; }

  // Every rate seen (the running one included), in first-seen order: n entries at most.
  unsigned rates(unsigned *out, unsigned n) const
  {
    unsigned k = 0;
    for (unsigned i = 0; i < used_ && k < n; ++i) out[k++] = hz_s_[i];
    bool seen = false;
    for (unsigned i = 0; i < used_; ++i) seen |= hz_s_[i] == hz_;
    if (!seen && hz_ && k < n) out[k++] = hz_;
    return k;
  }

 private:
  void add(unsigned hz, uint64_t t)
  {
    if (!hz) return;
    for (unsigned i = 0; i < used_; ++i)
      if (hz_s_[i] == hz) {
        ms_[i] += t;
        return;
      }
    if (used_ < kRates) {
      hz_s_[used_] = hz;
      ms_[used_++] = t;
    } else {
      otherMs_ += t;
    }
  }
  unsigned hz_s_[kRates] = {};
  uint64_t ms_[kRates] = {};
  unsigned used_ = 0, hz_ = 0;
  uint64_t sinceMs_ = 0, otherMs_ = 0;
};

constexpr unsigned kMaxRearms = 3;   // re-arms by a write of the bits after a failure, per boot

// How a failed attempt ended (the state sysctl's fail_outcome).
enum class Outcome : uint8_t { none, refused, storeFree, rolledBack, unverified };
inline const char *outcomeName(Outcome o)
{
  switch (o) {
    case Outcome::refused: return "refused";
    case Outcome::storeFree: return "store-free";
    case Outcome::rolledBack: return "rolled-back";
    case Outcome::unverified: return "UNVERIFIED";
    case Outcome::none: break;
  }
  return "none";
}

// The last failure, kept for the boot (the kernel log ring can lose it): what failed, how it ended, and the measurement it saw.
struct Failure {
  const char *why = "";          // the transaction's or the refusal's reason (a static string; register names for read-backs)
  const char *restoreWhy = "";   // the rollback's own failure, if any
  Outcome outcome = Outcome::none;
  Reason reason = Reason::none;  // the decision that asked for the switch
  unsigned from = 0, to = 0;
  uint64_t milliHz = 0;          // the cadence measured (0: none)
  uint32_t frames[2] = {0, 0}, periodUs = 0, us = 0;
  uint32_t underruns = 0, pendingFlush = 0;
  uint64_t atMs = 0;
};

// The transaction statistics the state sysctl prints.
struct Stats {
  uint32_t transitions = 0, downs = 0, ups = 0, failures = 0, retries = 0;
  uint32_t lastUs = 0, lastUpUs = 0, maxUpUs = 0, lastDownUs = 0;
  uint32_t displayOnWaits = 0, displayOnTimeouts = 0, lastDisplayOnWaitUs = 0;
  uint32_t rearms = 0;
  Reason lastReason = Reason::none;
  const char *lastWhy = "";   // the last refusal or failure (a static string)
  Failure fail;               // the last failure (store-free retries are not failures)
  // A counter per distinct failure reason (refusals, rollbacks, unverified), the first kReasons of them; the rest in otherFailures.
  static constexpr unsigned kReasons = 8;
  struct Count {
    const char *why;
    uint32_t n;
  } counts[kReasons] = {};
  unsigned countsUsed = 0;
  uint32_t otherFailures = 0;
  void count(const char *why)
  {
    if (!why) why = "";
    for (unsigned i = 0; i < countsUsed; ++i)
      if (counts[i].why == why || !strcmp(counts[i].why, why)) {
        ++counts[i].n;
        return;
      }
    if (countsUsed < kReasons) counts[countsUsed++] = {why, 1};
    else ++otherFailures;
  }
  void failed(const Failure &f)
  {
    fail = f;
    ++failures;
    lastWhy = f.why;
    count(f.why);
  }
};

}  // namespace idle
}  // namespace pianodpu
