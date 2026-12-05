/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_WIFI_LINK_QUALITY_H
#define PIANO_WIFI_LINK_QUALITY_H

#include <stdint.h>

namespace pianowifi {

constexpr bool validLinkRssi(int dbm) { return dbm >= -127 && dbm < 0; }

constexpr int linkQuality(bool active, int dbm)
{
  if (!active) return -2;  // IFNET_LQM_THRESH_OFF
  if (!validLinkRssi(dbm)) return -1;  // IFNET_LQM_THRESH_UNKNOWN
  if (dbm >= -60) return 100;  // IFNET_LQM_THRESH_GOOD
  // XNU's 10 tier can schedule TCP aborts. Keep weak links minimally viable.
  return dbm >= -75 ? 50 : 20;
}

struct RxBatchStats {
  static constexpr unsigned limit = 64;
  unsigned pending = 0, queued = 0;
  unsigned largest = 0;
  uint64_t batches = 0, drops = 0, sizes[7] = {};

  bool add(bool accepted)
  {
    queued += accepted;
    return ++pending == limit;
  }

  // Keep the upstream histogram buckets (1, 2–3, 4–7, …, 64).
  unsigned finish(unsigned submitted)
  {
    if (!pending) return 0;
    const unsigned lost = pending - (submitted < queued ? submitted : queued);
    drops += lost;
    if (pending > largest) largest = pending;
    ++batches;
    ++sizes[31u - unsigned(__builtin_clz(pending))];
    pending = queued = 0;
    return lost;
  }
};

}  // namespace pianowifi

#endif
