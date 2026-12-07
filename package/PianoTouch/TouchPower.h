// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoTouch's power states (docs/power.md §4, package/include/PianoPowerContract.h; docs/drivers/touch.md §16): the system's
// (setPowerState off for suspend-to-idle, restart and shutdown; on after them) and the display's (NativeGopDisplay's
// piano-display-power, which it publishes with piano-backlight=2; absent: on). Portable: tests/touch_host.cpp.
//   on          frames read and decoded, the gestures reported (the frame pace of TouchPace.h)
//   display off nothing reported (a touch on a dark screen must not click, nor wake it), every contact and gesture ended at the
//               change, the latch looked at once per kMutedReadMs and only announced frames read (never busy: no CPU latency
//               hold); read errors and watchdog
//               frames are only counted (a TDDI stops scanning with its panel, Ubuntu: the THP stream stopped at panel disable)
//   suspended   no frame read at all (the facts give the NT36532E no sleep command of its own: stopping the reads is what stops
//               the host's work; Ubuntu stopped touch transfers before the SPI bus suspended), the latency hold released, the
//               TLMM interrupt masked at the pin (touch is no wake source, as in Ubuntu); the thread parked until on
// On resume or unmute, probe the controller when the display is on. Keep a compatible reference so held fingers can be
// detected, or relearn if the firmware or geometry changed. If the controller lost state, retry the download.
#ifndef PIANO_TOUCH_POWER_H
#define PIANO_TOUCH_POWER_H
#include <stdint.h>

namespace pianotouch {

constexpr unsigned kResumeDownloads = 2;
constexpr uint32_t kDisplayPollMs = 250;   // how often the frame thread reads piano-display-power

// Cancel on quiesce or loss. Only an intact decoded frame with clear glass can open the next input epoch.
struct TouchRearm {
  bool waiting = false;
  void quiesce() { waiting = true; }
  bool report(unsigned points)
  {
    if (!waiting) return true;
    if (!points) waiting = false;
    return false;
  }
};

// The panel worker requests a park before sending panel sleep commands. The frame thread acknowledges only once SPI is idle.
class PanelPark {
 public:
  enum State : uint32_t { released, requested, held };
  State state() const { return State(__atomic_load_n(&state_, __ATOMIC_ACQUIRE)); }
  void request() { transition(released, requested); }
  bool acknowledge() { return transition(requested, held); }
  bool cancelRequest() { return transition(requested, released); }
  void release() { __atomic_store_n(&state_, released, __ATOMIC_RELEASE); }

 private:
  bool transition(uint32_t from, State to)
  {
    return __atomic_compare_exchange_n(&state_, &from, to, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
  }
  uint32_t state_ = released;
};

enum class PowerMode : uint8_t { on, displayOff, suspended };
enum class PowerStep : uint8_t { none, suspend, resume, mute, unmute };

struct TouchPower {
  bool followDisplay = true;   // piano-touch-display (0: the display's state is ignored)
  PowerMode mode = PowerMode::on;
  uint32_t suspends = 0, resumes = 0, mutes = 0, unmutes = 0;
  bool reporting() const { return mode == PowerMode::on; }
  bool reading() const { return mode != PowerMode::suspended; }
  bool muted() const { return mode == PowerMode::displayOff; }
  // display: 1 on, 0 off, -1 unknown (not published: counts as on). The step to act on now, at most one per call.
  PowerStep step(bool systemOff, int display, bool panelOff = false)
  {
    const bool dark = panelOff || (followDisplay && display == 0);
    switch (mode) {
    case PowerMode::on:
      if (systemOff) { mode = PowerMode::suspended; ++suspends; return PowerStep::suspend; }
      if (dark) { mode = PowerMode::displayOff; ++mutes; return PowerStep::mute; }
      return PowerStep::none;
    case PowerMode::displayOff:
      if (systemOff) { mode = PowerMode::suspended; ++suspends; return PowerStep::suspend; }
      if (!dark) { mode = PowerMode::on; ++unmutes; return PowerStep::unmute; }
      return PowerStep::none;
    case PowerMode::suspended:
      if (systemOff) return PowerStep::none;
      mode = dark ? PowerMode::displayOff : PowerMode::on;
      ++resumes;
      return PowerStep::resume;
    }
    return PowerStep::none;
  }
};

// Bound each recovery pass. The frame loop schedules a later attempt if this pass exhausts the budget.
enum class Restart : uint8_t { keep, download, giveUp };
inline Restart restartPlan(bool stateKept, unsigned downloadsTried)
{
  if (stateKept) return Restart::keep;
  return downloadsTried < kResumeDownloads ? Restart::download : Restart::giveUp;
}

}  // namespace pianotouch
#endif
