/* SPDX-License-Identifier: MIT */
#ifndef A830_GPU_TIER_H
#define A830_GPU_TIER_H
#include <stddef.h>
#include <stdint.h>
#include "../../include/PianoExtraRam.h"
#if defined(KERNEL)
#include <libkern/libkern.h>   /* snprintf */
#else
#include <stdio.h>
#endif

/* RAM16G R1: use the shared ADT validator for region1 GPU records. The tier
 * qualifies and allocates whole 2 MiB slabs and leaves zeroing to its caller.
 * Pool 1 is region1 (bank 1, use 1: 870 MiB, DarwinBoot 0002). Pool 2 is the
 * region0 GPU share an S3 FD publishes after ExitBootServices (bank 0, use 1,
 * stage 3 spans of PianoExtraRam.h: FD + Kernel load area, DXE heap rest,
 * DXE tail; scattered 2 MiB-aligned runs). Pool 2 needs the per-slab hooks:
 * every slab passes a CPU pattern test and carries a canary until its first
 * allocation; a canary hit quarantines the slab and closes pool 2. */
namespace a830tier {

constexpr uint64_t kSlab = pianoxram::kSlab;
constexpr unsigned kMaxRuns = 16;                      /* = the ADT's record count: 3 region1 + up to 13 region0 */
constexpr uint64_t kPage = 4096;
constexpr unsigned kMaxSlabs = 1024;                   /* 2 GiB of slabs: region1 870 MiB + region0 <= 1 GiB */
constexpr uint64_t kRegionLo = 0x880000000ull;         /* region1: the bank below the window's 0x8c0000000 */
constexpr uint64_t kRegionHi = 0x8c0000000ull;
constexpr uint64_t kPool2Lo = 0x80000000ull;           /* region0, the 2 GiB bank */
constexpr uint64_t kPool2Hi = 0x100000000ull;

struct Run { uint64_t base; uint64_t size; };
struct Span { uint64_t pa; uint64_t bytes; };

/* 1 = region1, 2 = region0, 0 = neither. */
static inline unsigned poolOf(uint64_t pa) {
  return pa >= kRegionLo && pa < kRegionHi ? 1u : pa >= kPool2Lo && pa < kPool2Hi ? 2u : 0u;
}

/* What loadRuns saw of pool 2 (region0 GPU records). A refused pool-2 record closes pool 2 only; region1 is unaffected. */
struct LoadInfo {
  unsigned pool2Records = 0, pool2Kept = 0, pool2StageSkipped = 0, pool2Refused = 0;
  const char *pool2Why = nullptr;   /* the first refusal (pianoxram::refusalName or a tier reason) */
};

enum class Parse { ok, absent, badLength, rejected };

static inline const char *parseName(Parse p) {
  switch (p) {
    case Parse::ok: return "ok";
    case Parse::absent: return "absent";
    case Parse::badLength: return "bad length";
    case Parse::rejected: return "region1 record refused";
  }
  return "?";
}

/* Region1 runs first (sorted), then the region0 pool-2 runs (sorted): the pass-mask bits 0..2 stay region1's.
 * stage: piano-extra-ram-stage (pool 2's spans are stage 3; below that its records are skipped, counted in info). */
static inline Parse loadRuns(const uint8_t *property, size_t length, uint64_t xnuBase, uint64_t xnuSize,
                             Run out[kMaxRuns], unsigned &n, uint32_t stage = 1, LoadInfo *info = nullptr) {
  n = 0;
  LoadInfo local;
  LoadInfo &seen = info ? *info : local;
  seen = LoadInfo();
  if (!property) { return Parse::absent; }
  if (length != pianoxram::kMaxRuns * pianoxram::kRecordBytes) { return Parse::badLength; }
  if (xnuSize > UINT64_MAX - xnuBase) { return Parse::rejected; }
  pianoxram::Pool parsed;
  pianoxram::Config config;
  config.use = pianoxram::UseGpu;
  config.stage = stage;
  config.xnuBase = xnuBase;
  config.xnuSize = xnuSize;
  parsed.load(property, length, config);
  if (!parsed.count) { return Parse::absent; }
  for (unsigned i = 0; i < parsed.count; ++i) {
    // DarwinBoot packs the nonempty records before the padding, as required by pmap.
    const auto *record = property + i * pianoxram::kRecordBytes;
    if (!(pianoxram::rd64(record) | pianoxram::rd64(record + 8) | pianoxram::rd64(record + 16))) {
      return Parse::rejected;
    }
    const auto &run = parsed.runs[i].run;
    if (!run.size || run.size > UINT64_MAX - run.base) { return Parse::rejected; }
  }

  auto laterOverlap = [&](unsigned i, const pianoxram::Run &run) {
    // The shared parser checks earlier records. Later records also reserve their range, even with a different use tag.
    for (unsigned j = i + 1; j < parsed.count; ++j) {
      const auto &other = parsed.runs[j].run;
      if (other.size && pianoxram::overlaps(run.base, run.base + run.size, other.base, other.base + other.size)) {
        return true;
      }
    }
    return false;
  };
  unsigned count = 0;
  for (unsigned i = 0; i < parsed.count; ++i) {
    const auto &entry = parsed.runs[i];
    const auto &run = entry.run;
    if (run.bank != pianoxram::Region1 || run.use != pianoxram::UseGpu) { continue; }
    if (entry.state != pianoxram::StateOurs || (run.base | run.size) & (kSlab - 1) ||
        run.base >= xnuBase || run.size > xnuBase - run.base || count == kMaxRuns || laterOverlap(i, run)) {
      return Parse::rejected;
    }
    unsigned pos = count++;
    while (pos && out[pos - 1].base > run.base) {
      out[pos] = out[pos - 1];
      --pos;
    }
    out[pos] = {run.base, run.size};
  }
  // Pool 2: all region0 GPU records or none (a partly refused publication is not served at all).
  const unsigned region1 = count;
  for (unsigned i = 0; i < parsed.count; ++i) {
    const auto &entry = parsed.runs[i];
    const auto &run = entry.run;
    if (run.bank != pianoxram::Region0 || run.use != pianoxram::UseGpu) { continue; }
    ++seen.pool2Records;
    const char *why = nullptr;
    if (entry.state == pianoxram::StateRefused && entry.refusal == pianoxram::RefStage) {
      ++seen.pool2StageSkipped;
      continue;
    }
    if (entry.state != pianoxram::StateOurs) {
      why = pianoxram::refusalName(entry.refusal);
    } else if ((run.base | run.size) & (kSlab - 1)) {
      why = "unaligned";
    } else if (poolOf(run.base) != 2 || run.size > kPool2Hi - run.base) {
      why = "outside-region0";
    } else if (laterOverlap(i, run)) {
      why = "overlap";
    } else if (count == kMaxRuns) {
      why = "capacity";
    }
    if (why) {
      if (!seen.pool2Refused++) { seen.pool2Why = why; }
      continue;
    }
    unsigned pos = count++;
    while (pos > region1 && out[pos - 1].base > run.base) {
      out[pos] = out[pos - 1];
      --pos;
    }
    out[pos] = {run.base, run.size};
  }
  if (seen.pool2Refused) { count = region1; }
  seen.pool2Kept = count - region1;
  n = count;
  return Parse::ok;
}

/* Last matching token wins. Unknown values disable the tier. */
static inline unsigned bootArgMode(const char *args) {
  static const char key[] = "piano-gpu-tier=";
  unsigned mode = 0;
  if (!args) { return mode; }
  for (const char *s = args; *s; ) {
    while (*s == ' ' || *s == '\t') { ++s; }
    const char *end = s;
    while (*end && *end != ' ' && *end != '\t') { ++end; }
    constexpr size_t keyLen = sizeof key - 1;
    const size_t len = static_cast<size_t>(end - s);
    if (len >= keyLen && __builtin_memcmp(s, key, keyLen) == 0) {
      mode = len == keyLen + 1 && (s[keyLen] == '1' || s[keyLen] == '2') ?
          static_cast<unsigned>(s[keyLen] - '0') : 0u;
    }
    s = end;
  }
  return mode;
}

static inline bool eligible(unsigned mode, uint64_t bytes) {
  return mode == 2 || (mode == 1 && bytes >= kSlab);
}

static inline uint64_t slabBytes(uint64_t bytes) {
  if (bytes > UINT64_MAX - (kSlab - 1)) { return 0; }
  return (bytes + (kSlab - 1)) & ~(kSlab - 1);
}

/* Tier spans as the BO's piece list (NativeAdrenoPhysicalSpan {offset, physical, bytes}: the scattered-BO form poolTakeMany
 * fills in NativeAdrenoMemory.cpp): offsets are the running sum inside the BO. */
template <class Piece> static inline void asPieces(const Span *s, unsigned n, Piece *out) {
  uint64_t off = 0;
  for (unsigned i = 0; i < n; i++) { out[i].offset = off; out[i].physical = s[i].pa; out[i].bytes = s[i].bytes; off += s[i].bytes; }
}

/* Pool-2 slab hooks (kernel: Adreno830Start.cpp, a write-combined view for the test and ml_phys words for the canary; host tests:
 * fakes). Without all three, pool-2 runs stay closed. The canary words sit at kCanaryOffsets of each slab, clear of the S8
 * endpoint probe words (offset 0 of a run's first page and of its last page). */
struct SlabHooks {
  bool (*test)(uint64_t slabPa, void *ctx) = nullptr;   /* CPU pattern test of one 2 MiB slab; true = pass (left zero) */
  void (*arm)(uint64_t slabPa, void *ctx) = nullptr;    /* write the slab's canary words */
  bool (*check)(uint64_t slabPa, void *ctx) = nullptr;  /* true = every canary word unchanged */
  void *ctx = nullptr;
  bool complete() const { return test && arm && check; }
};
constexpr uint64_t kCanaryOffsets[3] = {0x40, 0x100040, 0x1ff040};
static inline uint64_t canaryAt(uint64_t pa) { return pianoxram::patternAt(pa) ^ 0x43414e4152593232ull; /* "CANARY22" */ }

class Tier {
 public:
  using ProbeFn = bool (*)(uint64_t pa, unsigned run, void *ctx);
  using LineFn = void (*)(const char *line, void *ctx);

  /* Runs: region1 (pool 1) first, then region0 (pool 2), each ascending and disjoint (loadRuns' order). A run opens only after
   * both of its actual endpoint pages pass; a pool-2 run also needs the hooks: each slab passes the CPU test (a failed slab is
   * kept out for the boot) and gets a canary, checked when the slab is first handed out and by scanCanaries(). */
  void init(const Run *runs, unsigned n, uint64_t limit, ProbeFn probe, void *ctx, LineFn line,
            const SlabHooks *hooks = nullptr) {
    *this = Tier();
    if (!runs || !probe || n > kMaxRuns) { return; }
    for (unsigned i = 0; i < n; i++) {
      const Run r = runs[i];
      const unsigned pool = poolOf(r.base);
      const uint64_t hi = pool == 1 ? kRegionHi : kPool2Hi;
      if (!pool || !r.size || (r.base | r.size) & (kSlab - 1) || r.size > hi - r.base ||
          (i && pool < pool_[i - 1]) ||
          (i && pool == pool_[i - 1] && r.base < runs[i - 1].base + runs[i - 1].size) ||
          r.size / kSlab > kMaxSlabs - slabs_) {
        *this = Tier();
        return;
      }
      runs_[i] = r;
      pool_[i] = pool;
      first_[i] = slabs_;
      slabs_ += unsigned(r.size / kSlab);
    }
    nRuns_ = n;
    if (hooks) { hooks_ = *hooks; }
    // Validate the whole layout before S8 touches any physical page.
    for (unsigned i = 0; i < nRuns_; ++i) {
      const Run r = runs_[i];
      const unsigned slabs = unsigned(r.size / kSlab);
      const bool pool2 = pool_[i] == 2;
      unsigned good = slabs;
      const char *why = nullptr;
      if (pool2 && !hooks_.complete()) {
        why = "closed: no slab hooks";
      } else if (r.base >= limit || r.size > limit - r.base) {
        why = "beyond the GPU output width";
      } else {
        if (pool2) {
          for (unsigned k = 0; k < slabs; ++k) {
            if (!hooks_.test(r.base + uint64_t(k) * kSlab, hooks_.ctx)) { markBad(first_[i] + k); --good; }
          }
        }
        const bool first = probe(r.base, i, ctx);
        const bool last = probe(r.base + r.size - kPage, i, ctx);
        ok_[i] = first && last && good;
      }
      if (ok_[i]) {
        total_ += uint64_t(good) * kSlab;
        if (pool2) {
          pool2Total_ += uint64_t(good) * kSlab;
          for (unsigned k = 0; k < slabs; ++k) {
            if (isBad(first_[i] + k)) { continue; }
            hooks_.arm(r.base + uint64_t(k) * kSlab, hooks_.ctx);
            setBit(virgin_, first_[i] + k);
            ++virgins_;
          }
        }
      }
      if (line) {
        char b[160];
        if (pool2) {
          snprintf(b, sizeof b, "gpu tier: run %u 0x%llx+%llu MiB region0 self-test %s slabs %u bad %u%s%s", i,
                   (unsigned long long)r.base, (unsigned long long)(r.size >> 20), ok_[i] ? "ok" : "FAIL", slabs, slabs - good,
                   why ? " " : "", why ? why : "");
        } else {
          snprintf(b, sizeof b, "gpu tier: run %u 0x%llx+%llu MiB self-test %s", i,
                   (unsigned long long)r.base, (unsigned long long)(r.size >> 20), ok_[i] ? "ok" : "FAIL");
        }
        line(b, ctx);
      }
    }
    free_ = total_;
    pool2Open_ = pool2Total_ != 0;
  }

  /* bytes rounded up to slabs, as up to maxSpans spans (each contiguous inside one run; region1 first, then region0, lowest
   * first; pool2First: region0's runs first, region1's second — RAM16G S3's "pool 2 first", the runs' order inside each pool is
   * unchanged). Returns the span count, 0 when the tier cannot hold it whole (nothing taken: the caller uses XNU pages). A canary
   * hit on a slab about to be handed out first time quarantines it, closes pool 2 and refuses the request. */
  unsigned alloc(uint64_t bytes, Span *out, unsigned maxSpans, uint64_t limit, bool pool2First = false) {
    if (!bytes || !out || !maxSpans || bytes > free_) { return 0; }
    const uint64_t need = slabBytes(bytes) / kSlab;
    unsigned n = 0; uint64_t got = 0;
    for (unsigned pass = 0; pass < 2 && got < need; pass++)
      for (unsigned r = 0; r < nRuns_ && got < need; r++) {
        /* Without pool2First pass 0 walks every run in the stored order and pass 1 none; with it pass 0 is pool 2's runs
         * and pass 1 region1's. */
        if (pool2First ? ((pass == 0) != (pool_[r] == 2)) : pass != 0) { continue; }
        const Run run = runs_[r];
        if (!ok_[r] || run.base >= limit || run.size > limit - run.base || (pool_[r] == 2 && !pool2Open_)) { continue; }
        unsigned end = first_[r] + (unsigned)(runs_[r].size / kSlab);
        for (unsigned k = first_[r]; k < end && got < need; ) {
          if (isSet(k)) { k++; continue; }
          unsigned j = k; while (j < end && !isSet(j) && got + (j - k) < need) { j++; }
          if (n == maxSpans) { return 0; }
          out[n].pa = runs_[r].base + (uint64_t)(k - first_[r]) * kSlab; out[n].bytes = (uint64_t)(j - k) * kSlab;
          got += j - k; n++; k = j;
        }
      }
    if (got < need) { return 0; }
    // Nothing is marked yet: check the canaries of first-use slabs, then take the spans.
    unsigned hits = 0;
    for (unsigned i = 0; i < n; i++) {
      unsigned k; uint64_t c;
      locate(out[i], k, c);
      for (uint64_t m = 0; m < c; m++) {
        const unsigned slab = k + unsigned(m);
        if (testBit(virgin_, slab) && !hooks_.check(out[i].pa + m * kSlab, hooks_.ctx)) { quarantine(slab); ++hits; }
      }
    }
    if (hits) { pool2Open_ = false; return 0; }
    for (unsigned i = 0; i < n; i++) {
      unsigned k; uint64_t c;
      locate(out[i], k, c);
      for (uint64_t m = 0; m < c; m++) {
        const unsigned slab = k + unsigned(m);
        set(slab);
        if (testBit(virgin_, slab)) { clearBit(virgin_, slab); --virgins_; }
      }
    }
    free_ -= need * kSlab;
    return n;
  }

  /* Gives spans back; refuses (and changes nothing) a span that is not whole tier slabs all in use. */
  bool release(const Span *s, unsigned n) {
    if (!s || !n) { return false; }
    for (unsigned i = 0; i < n; i++) {
      unsigned k; uint64_t c;
      if (!locate(s[i], k, c)) { return false; }
      for (unsigned j = 0; j < i; ++j) {
        if (s[i].pa < s[j].pa + s[j].bytes && s[j].pa < s[i].pa + s[i].bytes) { return false; }
      }
      for (uint64_t m = 0; m < c; m++) { if (!isSet(k + (unsigned)m) || isBad(k + (unsigned)m)) { return false; } }
    }
    for (unsigned i = 0; i < n; i++) {
      unsigned k; uint64_t c; locate(s[i], k, c);
      for (uint64_t m = 0; m < c; m++) { clear(k + (unsigned)m); }
      free_ += c * kSlab;
    }
    return true;
  }

  /* Checks every slab that still carries its canary; a hit quarantines the slab and closes pool 2. Returns the hits. */
  unsigned scanCanaries() {
    unsigned hits = 0;
    for (unsigned r = 0; r < nRuns_; r++) {
      if (!ok_[r] || pool_[r] != 2) { continue; }
      const unsigned slabs = unsigned(runs_[r].size / kSlab);
      for (unsigned k = 0; k < slabs; ++k) {
        const unsigned slab = first_[r] + k;
        if (testBit(virgin_, slab) && !hooks_.check(runs_[r].base + uint64_t(k) * kSlab, hooks_.ctx)) { quarantine(slab); ++hits; }
      }
    }
    ++scans_;
    if (hits) { pool2Open_ = false; }
    return hits;
  }
  /* Opens or closes pool 2 for new allocations (held slabs stay). It never reopens after a canary hit. */
  bool setPool2Open(bool open) {
    if (open && (canaryHits_ || !pool2Total_)) { return false; }
    pool2Open_ = open;
    return true;
  }

  bool owns(uint64_t pa) const {
    for (unsigned r = 0; r < nRuns_; r++) { if (ok_[r] && pa >= runs_[r].base && pa - runs_[r].base < runs_[r].size) { return true; } }
    return false;
  }
  uint64_t totalBytes() const { return total_; }
  uint64_t freeBytes() const { return free_; }
  /* pool 2's share of totalBytes() / freeBytes() */
  uint64_t pool2TotalBytes() const { return pool2Total_; }
  uint64_t pool2FreeBytes() const {
    uint64_t f = 0;
    for (unsigned r = 0; r < nRuns_; r++) {
      if (!ok_[r] || pool_[r] != 2) { continue; }
      const unsigned end = first_[r] + unsigned(runs_[r].size / kSlab);
      for (unsigned k = first_[r]; k < end; ++k) { if (!isSet(k)) { f += kSlab; } }
    }
    return f;
  }
  unsigned pool2Runs() const { unsigned c = 0; for (unsigned r = 0; r < nRuns_; r++) { c += pool_[r] == 2; } return c; }
  bool pool2Open() const { return pool2Open_; }
  unsigned badSlabs() const { return bad_; }
  unsigned canaryHits() const { return canaryHits_; }
  unsigned virginSlabs() const { return virgins_; }
  unsigned scans() const { return scans_; }
  unsigned runs() const { return nRuns_; }
  bool runPassed(unsigned i) const { return i < nRuns_ && ok_[i]; }
  unsigned runPool(unsigned i) const { return i < nRuns_ ? pool_[i] : 0u; }

 private:
  bool locate(const Span &s, unsigned &k, uint64_t &c) const {
    if (!s.bytes || (s.pa | s.bytes) & (kSlab - 1)) { return false; }
    for (unsigned r = 0; r < nRuns_; r++) {
      if (ok_[r] && s.pa >= runs_[r].base && s.pa - runs_[r].base < runs_[r].size && s.bytes <= runs_[r].base + runs_[r].size - s.pa) {
        k = first_[r] + (unsigned)((s.pa - runs_[r].base) / kSlab); c = s.bytes / kSlab; return true;
      }
    }
    return false;
  }
  /* A slab held for the rest of the boot: marked in use and bad, so neither alloc nor release can reach it. */
  void markBad(unsigned k) { set(k); setBit(badBits_, k); ++bad_; }
  void quarantine(unsigned k) {
    clearBit(virgin_, k); --virgins_;
    markBad(k);
    ++canaryHits_;
    total_ -= kSlab; free_ -= kSlab; pool2Total_ -= kSlab;
  }
  bool isBad(unsigned k) const { return testBit(badBits_, k); }
  static bool testBit(const uint64_t *b, unsigned k) { return b[k / 64] >> (k % 64) & 1; }
  static void setBit(uint64_t *b, unsigned k) { b[k / 64] |= 1ull << (k % 64); }
  static void clearBit(uint64_t *b, unsigned k) { b[k / 64] &= ~(1ull << (k % 64)); }
  bool isSet(unsigned k) const { return testBit(bits_, k); }
  void set(unsigned k) { setBit(bits_, k); }
  void clear(unsigned k) { clearBit(bits_, k); }

  Run runs_[kMaxRuns] = {};
  unsigned first_[kMaxRuns] = {};
  unsigned pool_[kMaxRuns] = {};
  bool ok_[kMaxRuns] = {};
  unsigned nRuns_ = 0, slabs_ = 0;
  uint64_t bits_[kMaxSlabs / 64] = {};
  uint64_t badBits_[kMaxSlabs / 64] = {};
  uint64_t virgin_[kMaxSlabs / 64] = {};
  uint64_t total_ = 0, free_ = 0, pool2Total_ = 0;
  unsigned bad_ = 0, canaryHits_ = 0, virgins_ = 0, scans_ = 0;
  bool pool2Open_ = false;
  SlabHooks hooks_{};
};

}  // namespace a830tier
#endif
