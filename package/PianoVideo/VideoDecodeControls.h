// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianovideo {
#ifdef KERNEL
extern uint32_t decodeStageOverride;
extern uint32_t decodeQuiet;
extern uint32_t decodeStageLinuxFlags;
extern uint32_t decodeWide;
extern uint32_t decodeHevcL61;
#else
// The standalone host models each have their own controls.
inline uint32_t decodeStageOverride = 0;
inline uint32_t decodeQuiet = 1;
inline uint32_t decodeStageLinuxFlags = 0;
inline uint32_t decodeWide = 1;
inline uint32_t decodeHevcL61 = 0;
#endif

inline bool frameLogging()
{
  return __atomic_load_n(&decodeQuiet, __ATOMIC_RELAXED) == 0;
}
}
