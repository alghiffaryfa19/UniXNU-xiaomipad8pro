// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace pianovideo::timing {
enum Stage {
  AcceptSubmit, SubmitEbd, SubmitFbd, FbdCopy, FbdDirect, ReadyAck, AckAccept, SubmitInterval, Stages
};
inline constexpr uint32_t upperUs[] = {250, 500, 1000, 2000, 4000, 8000, 12000, 16000, 20000, 32000, 64000};
inline constexpr unsigned buckets = sizeof(upperUs) / sizeof(*upperUs) + 1;

struct Histogram {
  uint64_t counts[Stages][buckets] = {};
  static_assert(__atomic_always_lock_free(sizeof(uint64_t), nullptr));

  void add(Stage stage, uint64_t start, uint64_t end) {
    if (end < start) return;
    const uint64_t us = end - start;
    unsigned bucket = 0;
    while (bucket + 1 < buckets && us > upperUs[bucket]) ++bucket;
    __atomic_fetch_add(&counts[stage][bucket], 1, __ATOMIC_RELAXED);
  }
  void snapshot(Histogram &out) const {
    for (unsigned s = 0; s < Stages; ++s)
      for (unsigned b = 0; b < buckets; ++b)
        out.counts[s][b] = __atomic_load_n(&counts[s][b], __ATOMIC_RELAXED);
  }
};

// Passed with the AU, including the first ETB whose EBD may arrive inside submit().
struct Submission {
  Histogram *histogram = nullptr;
  uint64_t acceptedUs = 0;
};
}
