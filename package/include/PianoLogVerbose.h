// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
#include <string.h>

namespace pianolog {
constexpr char bootArg[] = "piano-log-verbose";
constexpr char oid[] = "machdep.piano_log_verbose";

// One producer owns each history. Compare integer fields individually, including
// the first observation. No padding, hashes or sample counters in the key.
template<unsigned N> struct Changes {
  uint64_t last[N] = {};
  bool seen = false;
  template<class... Fields> bool changed(Fields... fields) {
    static_assert(sizeof...(fields) == N, "one key per class field");
    const uint64_t next[N] = {static_cast<uint64_t>(fields)...};
    const bool different = !seen || memcmp(next, last, sizeof last) != 0;
    if (different) memcpy(last, next, sizeof last);
    seen = true;
    return different;
  }
};
inline bool traceEnabled(bool given, unsigned level, bool verbose) {
  return given ? level != 0 : verbose;
}
}

#if defined(KERNEL) && !defined(ADRENO830_HOST_TEST)
#include <pexpert/pexpert.h>
extern "C" int kernel_sysctlbyname(const char *, void *, size_t *, void *, size_t);
namespace pianolog {
inline bool bootVerbose() {
  int value = 0;
  return PE_parse_boot_argn(bootArg, &value, sizeof value) && value == 1;
}
// The battery and thermal drivers already link PianoA830. The storage driver
// also ships in GPU-less collections, so it reads the OID outside its gate.
extern "C" bool piano_log_verbose();
inline bool verboseByName() {
  int value = 0;
  size_t size = sizeof value;
  if (kernel_sysctlbyname(oid, &value, &size, nullptr, 0) != 0) return bootVerbose();
  return value == 1;
}
}
#endif
