// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianowifi {

constexpr uint32_t kAdspGraceMs = 200;
constexpr uint32_t kAdspWaitMs = 20000;
constexpr uint32_t kAdspPollMs = 50;  // the restart ladder's poll interval

enum class WifiAdspEvent { Waiting, Ready, TimedOut, Stopped };

// The ladder thread owns the gate. Once released, calibration and radio restarts can go straight to level 4.
struct WifiAdspGate {
  bool released = false;

  template <typename Clock, typename ReadReady, typename Sleep, typename Stop, typename Log>
  bool wait(bool enabled, Clock nowMs, ReadReady readReadyMs, Sleep sleep, Stop stop, Log log)
  {
    if (!enabled || released) return true;

    const uint64_t started = nowMs();
    const uint64_t deadline = started + kAdspWaitMs;
    log(WifiAdspEvent::Waiting, 0);
    for (;;) {
      if (stop()) {
        log(WifiAdspEvent::Stopped, nowMs() - started);
        return false;
      }

      const uint64_t ready = readReadyMs();
      const uint64_t now = nowMs();
      const uint64_t afterGrace = ready + kAdspGraceMs;
      if (ready && afterGrace <= now && afterGrace <= deadline) {
        log(WifiAdspEvent::Ready, now - started);
        break;
      }
      if (now >= deadline) {
        log(WifiAdspEvent::TimedOut, now - started);
        break;
      }
      sleep(kAdspPollMs);
    }
    released = true;
    return true;
  }
};

}  // namespace pianowifi
