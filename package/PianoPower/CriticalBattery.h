// SPDX-License-Identifier: BSD-2-Clause-Patent
// The orderly shutdown at critical battery (L3's fallback, docs/drivers/charging.md "Critical battery"; k27 0088), portable so that
// it is host-tested (tests/critical_host.cpp). Without hibernation the tablet otherwise runs until the cells cut off: an unclean
// stop of the Data volume and whatever was unsaved. PianoPower watches each gauge reading; on battery, below a charge or a pack
// voltage limit for a confirmation time (60 s, at least three readings), it asks IOPMrootDomain for the shutdown
// ("piano-critical-shutdown": powerd's own shutdown first, the kernel's orderly halt after a grace). Never on external power: a
// reading on external power resets everything and cancels a request still in its grace.
//
// Limits (live, machdep.piano_power_crit_pct / _mv): the charge at or below PCT %, or the lower pack's voltage at or below MV
// (default 3 % and 3350 mV, the stock firmware's shutdown voltage; its own cut-off is 3250 mV). A reading in the band just above a
// limit (PCT + 2 %, MV + 100 mV) neither counts nor resets (no flapping on a value at the edge); one clearly above resets. A reading
// that is missing or implausible resets too: a shutdown needs consecutive fresh readings, the last one below.
// While a confirmation runs, a hold (a CPU assertion) keeps a dark wake (the 30 min battery check of k27 0088) from sleeping again
// before it has decided.
#ifndef PIANO_POWER_CRITICAL_BATTERY_H
#define PIANO_POWER_CRITICAL_BATTERY_H
#include <stdint.h>

namespace pianopower {

struct CritLimits {
  uint32_t pct = 3;              // 0: no charge criterion
  uint32_t mv = 3350;            // 0: no voltage criterion
  uint32_t confirmMs = 60000;    // below for this long ...
  uint32_t minReadings = 3;      // ... and at least this many readings below
  uint32_t bandPct = 2, bandMv = 100;
  uint32_t minGapMs = 10000;     // readings closer than this count once (two publishers in one cycle)
};

constexpr uint32_t kCritPctMax = 20;                       // the live limit's bounds
constexpr uint32_t kCritMvMin = 3000, kCritMvMax = 3700;

struct CritReading {
  bool known = false;            // a fresh, plausible reading
  bool external = false;         // on external power (charger or a host's VBUS)
  unsigned pct = 0;              // the packs' charge (the raw one, not a display floor)
  unsigned mv = 0;               // the lower pack's voltage (0: unknown)
  uint64_t nowMs = 0;
};

enum class CritAction : uint8_t { none, hold, release, shutdown, cancel };
enum class CritPhase : uint8_t { idle, below, asked };
enum class CritLevel : uint8_t { above, band, below };

inline const char *critActionName(CritAction a)
{
  switch (a) {
    case CritAction::none: return "none";
    case CritAction::hold: return "hold";
    case CritAction::release: return "release";
    case CritAction::shutdown: return "shutdown";
    case CritAction::cancel: return "cancel";
  }
  return "?";
}

inline CritLevel critLevel(const CritLimits &l, const CritReading &r)
{
  const bool pctBelow = l.pct && r.pct <= l.pct;
  const bool mvBelow = l.mv && r.mv && r.mv <= l.mv;
  if (pctBelow || mvBelow) return CritLevel::below;
  const bool pctBand = l.pct && r.pct <= l.pct + l.bandPct;
  const bool mvBand = l.mv && r.mv && r.mv <= l.mv + l.bandMv;
  return pctBand || mvBand ? CritLevel::band : CritLevel::above;
}

class CritWatch {
 public:
  // One reading. ON: the feature on (machdep.piano_power_crit >= 1). Returns what to do now; *WHY a fixed text for the log.
  CritAction step(const CritLimits &l, bool on, const CritReading &r, const char **why)
  {
    *why = "";
    if (!on) {
      if (phase_ == CritPhase::asked) {
        ++cancels_;
        return reset(CritAction::cancel, "switched off: the shutdown asked is cancelled if still in its grace", why);
      }
      return reset(CritAction::none, "off", why);
    }
    if (r.external) {
      if (phase_ == CritPhase::asked) {
        ++cancels_;
        return reset(CritAction::cancel, "on external power: the shutdown asked is cancelled if still in its grace", why);
      }
      return reset(CritAction::none, "on external power: never", why);
    }
    if (!r.known) return reset(CritAction::none, "no fresh reading: nothing counts", why);
    if (phase_ == CritPhase::asked) {
      *why = "the shutdown is asked already";
      return CritAction::none;
    }
    const CritLevel level = critLevel(l, r);
    if (level == CritLevel::above) return reset(CritAction::none, "above the limits", why);
    if (level == CritLevel::band) {
      *why = phase_ == CritPhase::below ? "in the band above a limit: the confirmation neither counts nor resets"
                                        : "in the band above a limit";
      return CritAction::none;
    }
    // below
    CritAction a = CritAction::none;
    if (phase_ == CritPhase::idle) {
      phase_ = CritPhase::below;
      sinceMs_ = r.nowMs;
      readings_ = 0;
      lastCountMs_ = 0;
      ++episodes_;
      if (!holding_) {
        holding_ = true;
        a = CritAction::hold;
      }
    }
    if (readings_ == 0 || r.nowMs - lastCountMs_ >= l.minGapMs) {
      ++readings_;
      lastCountMs_ = r.nowMs;
    }
    if (r.nowMs - sinceMs_ >= l.confirmMs && readings_ >= l.minReadings) {
      phase_ = CritPhase::asked;
      ++asks_;
      *why = "below a limit for the confirmation time: an orderly shutdown";
      return CritAction::shutdown;   // the hold stays: nothing should sleep now
    }
    *why = a == CritAction::hold ? "below a limit: confirming (held awake)" : "below a limit: confirming";
    return a;
  }

  CritPhase phase() const { return phase_; }
  bool holding() const { return holding_; }
  uint32_t readings() const { return readings_; }
  uint64_t belowMs(uint64_t now) const { return phase_ == CritPhase::idle ? 0 : now - sinceMs_; }
  uint32_t episodes() const { return episodes_; }
  uint32_t asks() const { return asks_; }
  uint32_t cancels() const { return cancels_; }

 private:
  CritAction reset(CritAction a, const char *text, const char **why)
  {
    *why = text;
    phase_ = CritPhase::idle;
    readings_ = 0;
    sinceMs_ = lastCountMs_ = 0;
    if (holding_) {
      holding_ = false;
      if (a == CritAction::none) a = CritAction::release;
    }
    return a;
  }

  CritPhase phase_ = CritPhase::idle;
  bool holding_ = false;
  uint64_t sinceMs_ = 0, lastCountMs_ = 0;
  uint32_t readings_ = 0, episodes_ = 0, asks_ = 0, cancels_ = 0;
};

// The battery check while asleep (k27 0088's BATTERY kind): every PERIOD s on battery, none on external power or when off.
inline uint32_t critCheckPeriod(bool on, bool external, uint32_t period)
{
  return on && !external ? period : 0;
}

// Live limits: the values a root write may set (EINVAL otherwise).
inline bool critPctValid(int v) { return v >= 0 && uint32_t(v) <= kCritPctMax; }
inline bool critMvValid(int v) { return v == 0 || (v >= int(kCritMvMin) && v <= int(kCritMvMax)); }

}  // namespace pianopower
#endif
