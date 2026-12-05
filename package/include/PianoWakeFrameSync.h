// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

namespace pianowakeframe {

constexpr const char *kSwitch = "piano-wake-framesync";
// NativeGopDisplay returns the start time of its latest completed panel draw in p1 (uint64_t *, absolute ticks).
constexpr const char *kFunction = "PianoWakeFrameTime";
constexpr uint32_t kPollMs = 20, kWaitMs = 1500, kNoSourceWaitMs = 600;

enum class Release { wait, frame, timeout };

inline Release release(uint64_t wake, uint64_t deadline, uint64_t now, uint64_t draw)
{
  // A draw already in flight at the wake could have started before suspend.
  if (draw > wake) return Release::frame;
  return now >= deadline ? Release::timeout : Release::wait;
}

} // namespace pianowakeframe
