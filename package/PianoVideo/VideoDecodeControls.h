// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianovideo {
constexpr uint32_t kDefaultVideoCodecsMask = 3; // offer VP9 (bit 0) and AV1 (bit 1)
constexpr uint32_t kDefaultVp9Native = 1;
constexpr uint32_t kDefaultAv1Native = 1;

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
