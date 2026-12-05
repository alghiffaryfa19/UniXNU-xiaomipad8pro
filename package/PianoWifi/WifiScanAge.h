// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace pianowifi {

constexpr uint64_t kBssRetentionNs = 120000000000ull;

inline bool scanExpired(uint64_t heardNs, uint64_t nowNs)
{
  return heardNs && nowNs > heardNs && nowNs - heardNs > kBssRetentionNs;
}

} // namespace pianowifi
