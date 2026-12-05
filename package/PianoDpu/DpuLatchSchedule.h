// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from GopFramebuffer NativeLatchSchedule.h (see NOTICE).
#pragma once
#include <stdint.h>

namespace pianodpu::flip {

constexpr uint32_t kLatchLeadUs = 300, kLatchPollUs = 150;

// One coarse sleep per CTL submission, ending before the next predicted VBLANK.
// Zero asks the caller to poll finely, including at the predicted edge itself.
constexpr uint32_t coarseLatchDelayUs(uint32_t periodUs, uint64_t anchorUs, uint64_t nowUs)
{
  if (!periodUs || !anchorUs || nowUs < anchorUs || nowUs - anchorUs > uint64_t(periodUs) * 16)
    return 0;
  const uint32_t phase = uint32_t((nowUs - anchorUs) % periodUs);
  const uint32_t remaining = periodUs - phase;
  return phase && remaining > kLatchLeadUs + kLatchPollUs ? remaining - kLatchLeadUs : 0;
}

}  // namespace pianodpu::flip
