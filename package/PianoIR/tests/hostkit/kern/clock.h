// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-test mock of kern/clock.h: mach_absolute_time + the ns conversion (clock_gettime backed).
#pragma once
#include <stdint.h>
#include <time.h>

uint64_t mach_absolute_time(void);
int absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *nanoseconds);
