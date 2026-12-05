// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "VolatilePool.h"

struct VolatileStatus {
  uint64_t pages, held, peak, budget, unmapped, noSpace, noMemory, waits, failures, ready, reserve, fallbacks, exhausted;

  VolatileStatus(uint64_t residentBytes, const VolatilePool &p)
    : pages(residentBytes / 4096), held(p.heldBytes() >> 20), peak(p.peak / 256), budget(p.budgetPages / 256),
      unmapped(p.unmapped), noSpace(p.refusedNoSpace), noMemory(p.refusedNoMemory), waits(p.waits),
      failures(p.chunkFailures), ready(p.available() / 256), reserve(p.reservePages / 256),
      fallbacks(p.fallbackChunks), exhausted(p.exhaustedRounds) {}

  template<class Log> void print(Log log) const {
    log("NativeRamBlock: volatile: %llu pages, %llu MiB resident (%llu MiB held in chunks, peak %llu MiB, budget %llu MiB); "
        "%llu pages unmapped; writes refused: %llu no space, %llu no memory; %llu waits, %llu chunk failures; %llu MiB ready "
        "(reserve %llu MiB), %llu fallback chunks, %llu rounds with nothing to be had\n",
        pages, pages / 256, held, peak, budget, unmapped, noSpace, noMemory, waits, failures, ready, reserve, fallbacks, exhausted);
  }
};

inline bool volatileLogDue(bool verbose, bool first, uint64_t sinceNs, bool pagesChanged, bool refused) {
  if (!verbose) return refused;
  return (refused && (first || sinceNs >= 1000000000ull)) || (pagesChanged && (first || sinceNs >= 10000000000ull));
}
