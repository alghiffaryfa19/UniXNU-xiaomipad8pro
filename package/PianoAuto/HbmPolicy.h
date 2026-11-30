// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoBacklight's HBM gate (piano-brightness-hbm=1, 2026-11-30, the gap-brightness study's ONE change A): the codes above
// the Android SDR ceiling (1953..2047, 600 -> 800 nits) are reachable only from the automatic-brightness path in bright
// light, with stock's entry rules as data (private/host-checks/20261130-gap-brightness/ANALYSIS.md A4):
//   entry at lux >= 10000 (displayconfig minimumLux; the odm panel XML's hbmTrigerLux 8000 is lower, so not taken),
//   exit below 5000 lux (hbmExitThreshold), hold at most 1800 s (hbmKeepOnMaxTime; displayconfig timeWindowSecs) then a
//   600 s rest (hbmRestTime) before a re-entry while still bright, at least 60 s per hold (displayconfig timeMinSecs, so
//   a short lux dip does not flicker), and the thermal guard at 40.0 C (the brief's value; stock does not publish its limit).
// No skin-temperature sensor is known on this unit: the guard's input is the hottest published temperature
// (PianoThermal's TSENS map, the battery gauge), which runs hotter than skin, so it trips earlier (conservative). A
// missing reading counts as hot: no HBM without a working guard. The gate never enters on its own: only a target of the
// automatic path opens it (the kext's thermal poll re-evaluates the hold's exits and a resting re-entry of the same
// session). Header only, portable, integer only; host-tested in PianoBacklight's tests/backlight_host.cpp.
#ifndef PIANO_AUTO_HBM_POLICY_H
#define PIANO_AUTO_HBM_POLICY_H
#include <stdint.h>
#include "AndroidBrightness.h"

namespace pianoauto {

constexpr const char *kArgHbm = "piano-brightness-hbm";        // boot argument (1: the tier may arm)
constexpr const char *kPropertyHbm = "piano-backlight-hbm";    // published: the gate is open now

struct HbmConfig {
  uint32_t enterLux = PA_HBM_ENTER_LUX;    // 10000
  uint32_t exitLux = PA_HBM_EXIT_LUX;      // 5000
  uint64_t holdMs = PA_HBM_HOLD_MS;        // one hold at most this long, then a rest
  uint64_t restMs = PA_HBM_REST_MS;        // after a timeout: dark-to-SDR this long, then a re-entry while bright
  uint64_t minHoldMs = PA_HBM_MIN_HOLD_MS; // no lux or timeout exit earlier than this
  int32_t maxMilliC = PA_HBM_MAX_MILLIC;   // the guard: 40.000 C
};

class HbmGate {
 public:
  enum class Exit : uint8_t { lux = 0, timeout, thermal, autoPath, count };
  void configure(bool enabled, const HbmConfig &config = {})
  {
    cfg_ = config;
    enabled_ = enabled;
    state_ = State::closed;
    live_ = false;
    lux_ = 0;
    hotValid_ = hot_ = false;
    since_ = restSince_ = 0;
    lastExit_ = Exit::lux;
    entries_ = 0;
    for (unsigned i = 0; i < unsigned(Exit::count); ++i) exits_[i] = 0;
  }
  bool enabled() const { return enabled_; }
  bool open() const { return state_ == State::open; }
  uint32_t lux() const { return lux_; }
  Exit lastExit() const { return lastExit_; }
  static const char *exitName(Exit r) { return kExitNames[unsigned(r)]; }
  uint32_t entries() const { return entries_; }
  uint32_t exits(Exit r) const { return exits_[unsigned(r)]; }

  // A target of the automatic path (Ktz8866's ambient()): the gate's only way in.
  bool target(uint32_t lux, bool hotValid, bool hot, uint64_t nowMs)
  {
    lux_ = lux;
    live_ = true;
    hotValid_ = hotValid;
    hot_ = hotValid && hot;
    return update(nowMs, true);
  }
  // The guard's input (the kext's slow poll): re-evaluates with the last target's lux; never enters from closed.
  bool thermal(int32_t maxMilliC, bool valid, uint64_t nowMs)
  {
    hotValid_ = valid;
    hot_ = valid && maxMilliC >= cfg_.maxMilliC;
    return update(nowMs, false);
  }
  // The automatic path left (a fault, a manual level), the display went dark, the system sleeps, the lid closes.
  void close()
  {
    live_ = false;
    if (state_ == State::open) leave(Exit::autoPath);
    state_ = State::closed;
  }

 private:
  enum class State : uint8_t { closed, open, resting };
  bool update(uint64_t nowMs, bool allowEntry)
  {
    if (!enabled_) return false;
    const bool unguarded = !hotValid_ || hot_;   // a missing reading counts as hot
    if (state_ == State::open) {
      if (unguarded) return leave(Exit::thermal);
      if (nowMs - since_ >= cfg_.minHoldMs && lux_ < cfg_.exitLux) return leave(Exit::lux);
      if (nowMs - since_ >= cfg_.holdMs) {
        lastExit_ = Exit::timeout;
        state_ = State::resting;
        restSince_ = nowMs;
        ++exits_[unsigned(Exit::timeout)];
      }
    } else if (state_ == State::resting) {
      if (unguarded) {
        state_ = State::closed;
        ++exits_[unsigned(Exit::thermal)];
      } else if (lux_ < cfg_.exitLux) {
        state_ = State::closed;
        ++exits_[unsigned(Exit::lux)];
      } else if (live_ && nowMs - restSince_ >= cfg_.restMs && lux_ >= cfg_.enterLux) {
        return enter(nowMs);
      }
    } else if (allowEntry && live_ && lux_ >= cfg_.enterLux && !unguarded) {
      return enter(nowMs);
    }
    return state_ == State::open;
  }
  bool enter(uint64_t nowMs)
  {
    state_ = State::open;
    since_ = nowMs;
    ++entries_;
    return true;
  }
  bool leave(Exit r)
  {
    lastExit_ = r;
    state_ = State::closed;
    ++exits_[unsigned(r)];
    return false;
  }

  static constexpr const char *kExitNames[unsigned(Exit::count)] = {"lux", "timeout", "thermal", "auto"};
  HbmConfig cfg_;
  State state_ = State::closed;
  bool enabled_ = false, live_ = false, hotValid_ = false, hot_ = false;
  uint32_t lux_ = 0;
  uint64_t since_ = 0, restSince_ = 0;
  Exit lastExit_ = Exit::lux;
  uint32_t entries_ = 0, exits_[unsigned(Exit::count)] = {};
};

}  // namespace pianoauto
#endif
