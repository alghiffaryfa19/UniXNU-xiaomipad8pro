// SPDX-License-Identifier: BSD-2-Clause-Patent
// DailyDefaults.h: the daily Data-store profile applies only with data-store-concurrent=2 and data-store-write-back=1.
#include "../DailyDefaults.h"
#include <cstdio>
#include <initializer_list>
#include <cstdlib>
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); std::exit(1); } } while (0)
int main()
{
  const DailyDefaults on = dailyDefaults(2, 1, 8);
  CHECK(on.daily && on.depth == 31 && on.streams == 4 && on.asyncLarge == 3 && on.pipeline == 4 && on.zeroCopy == 1);
  for (uint32_t concurrent : {0u, 1u, 3u})   // anything but 2: the old defaults
    for (uint32_t cache : {0u, 1u}) {
      const DailyDefaults d = dailyDefaults(concurrent, cache, 8);
      CHECK(!d.daily && d.depth == 8 && d.streams == 1 && d.asyncLarge == 0 && d.pipeline == 0 && d.zeroCopy == 0);
    }
  const DailyDefaults noCache = dailyDefaults(2, 0, 8);   // concurrent without write-back: old defaults
  CHECK(!noCache.daily && noCache.depth == 8 && noCache.pipeline == 0 && noCache.zeroCopy == 0);
  CHECK(dailyDefaults(2, 2, 8).daily == false);
  std::printf("daily defaults: depth 31, streams 4, async-large 3, pipeline 4, zero copy 1 only with data-store-concurrent=2 and data-store-write-back=1\n");
  return 0;
}
