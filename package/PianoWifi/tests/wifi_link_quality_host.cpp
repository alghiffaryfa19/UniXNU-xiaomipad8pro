/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "WifiLinkQuality.h"

#include <cassert>
#include <cstdio>

using namespace pianowifi;

static void testLinkQuality()
{
  assert(linkQuality(false, -45) == -2);
  assert(linkQuality(true, 0) == -1);
  assert(linkQuality(true, -128) == -1);
  assert(linkQuality(true, -60) == 100);
  assert(linkQuality(true, -61) == 50);
  assert(linkQuality(true, -75) == 50);
  assert(linkQuality(true, -76) == 20);
  int weakest = 20;
  for (int rssi = -127; rssi < 0; ++rssi) {
    const int quality = linkQuality(true, rssi);
    assert(quality >= weakest && quality <= 100);
    weakest = quality;
  }
}

static void testBatchHistogram()
{
  RxBatchStats stats;
  assert(stats.finish(0) == 0 && stats.batches == 0);
  for (unsigned count = 1; count <= 64; ++count) {
    for (unsigned i = 1; i <= count; ++i)
      assert(stats.add(true) == (i == 64));
    assert(stats.finish(count) == 0);
    assert(stats.pending == 0 && stats.queued == 0);
  }
  assert(stats.batches == 64 && stats.largest == 64 && stats.drops == 0);
  const unsigned expected[] = {1, 2, 4, 8, 16, 32, 1};
  for (unsigned i = 0; i < 7; ++i) assert(stats.sizes[i] == expected[i]);
}

static void testBatchDrops()
{
  RxBatchStats stats;
  assert(!stats.add(true));
  assert(!stats.add(false));
  assert(!stats.add(true));
  assert(stats.finish(1) == 2);  // one allocation failure and one short submission
  assert(stats.drops == 2 && stats.largest == 3 && stats.sizes[1] == 1);
  assert(!stats.add(false));
  assert(stats.finish(0) == 1);  // entire batch refused
  assert(stats.drops == 3 && stats.pending == 0 && stats.queued == 0);
  assert(!stats.add(true));
  assert(stats.finish(1) == 0);  // subsequent successful batch
  assert(stats.drops == 3 && stats.batches == 3);
}

int main()
{
  testLinkQuality();
  testBatchHistogram();
  testBatchDrops();
  std::puts("wifi_link_quality_host: 3 scenarios passed (signal tiers, histogram and batch drops)");
}
