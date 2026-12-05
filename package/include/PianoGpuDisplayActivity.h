// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

extern "C" {
bool adreno830_dcvs_display_bound(void);
// Monotonic nanoseconds. Zero disables the policy or clears display activity, respectively.
void adreno830_dcvs_set_display_bound(uint64_t enabledAtNs);
void adreno830_dcvs_display_activity(uint64_t nowNs);
}
