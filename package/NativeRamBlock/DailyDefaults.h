// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano (combined13): the daily Data-store profile as CODE defaults, so the ESP's boot-argument budget does not carry it.
// With data-store-concurrent=2 and data-store-write-back=1 (the installed line) the arguments below are absent -> these values; an
// argument that is present always wins (data-store-pipeline=0 and data-store-zero-copy=0 turn those off, data-store-depth=8 goes back
// to the old depth). Without both settings nothing here applies: every default is the old one (depth 8, 1 stream, no zero copy, no
// pipeline, no handed-off large requests). ufs-defaults DEFAULTS.md section 2 has the numbers and the durability reasoning
// (the same fences and the same order; the pipeline's pending write reaped before a fence's SYNCHRONIZE CACHE).
#ifndef NATIVE_RAM_BLOCK_DAILY_DEFAULTS_H
#define NATIVE_RAM_BLOCK_DAILY_DEFAULTS_H
#include <stdint.h>

struct DailyDefaults {
  bool daily;
  uint32_t depth;        // data-store-depth (stages in flight)
  uint32_t streams;      // data-store-split-streams
  uint32_t asyncLarge;   // data-store-async-large
  uint32_t pipeline;     // data-store-pipeline (0 = no pipeline unless the argument is present)
  uint32_t zeroCopy;     // data-store-zero-copy (1 = reads only)
};

static inline DailyDefaults dailyDefaults(uint32_t concurrent, uint32_t writeBack, uint32_t oldDepth)
{
  DailyDefaults d = {false, oldDepth, 1, 0, 0, 0};
  if (concurrent == 2 && writeBack == 1) d = {true, 31, 4, 3, 4, 1};
  return d;
}
#endif
