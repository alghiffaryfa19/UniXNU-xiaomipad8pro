// SPDX-License-Identifier: GPL-2.0-or-later
// piano-dpu-flip-ring=1: one record per successfully latched flip of a NEW surface (never a reshow, a refused flip or a return to
// the boot framebuffer), read through machdep.piano_dpu_flip_ring. Portable, no kernel headers.
//   The record is what the panel side of a present is: the monotonic time just after the latch was observed, INTF1's hardware
//   frame and line counters before the flush and after the latch, and the latch wait. A reader subtracts the lines since a fixed
//   line from the time, so intervals between presents come out in whole refresh periods without the wake-up delay of the flip
//   thread; (frame after - frame before) against the two line positions shows where in the frame this DPU steps FRAME_COUNT
//   (docs/drivers/presented-time.md: the open phase question of the frame-info qualifier).
//   One writer (the flip transaction), any number of readers: a reader copies, then drops what the writer may have reused.
#pragma once
#include <stdint.h>
#include <string.h>

namespace pianodpu {
namespace flipring {

constexpr uint32_t kMagic = 0x31524650;   // "PFR1" little-endian
constexpr uint32_t kVersion = 1;
constexpr uint32_t kCapacity = 8192;      // 68 s of 120 Hz flips

struct Entry {
  uint64_t us;        // monotonic microseconds (mach_absolute_time's clock), sampled next to lineAfter
  uint32_t frameBefore, frameAfter;   // INTF1 FRAME_COUNT before the flush / after the latch and the fault checks
  uint16_t lineBefore, lineAfter;     // INTF1 LINE_COUNT at the same two points (saturated at 0xffff)
  uint32_t latchUs;   // flush to observed latch
  uint32_t workUs;    // map + clean before the flush
  uint32_t irqs;      // vsync interrupts that woke the latch wait
};
static_assert(sizeof(Entry) == 32, "the reader's record size");

struct Header {
  uint32_t magic, version, headerBytes, entryBytes;
  uint32_t capacity, count;   // count records follow, oldest first
  uint64_t first;             // the sequence number of the first record that follows (0 = the boot's first new-surface flip)
  uint64_t total;             // records written so far
  uint64_t nowUs;             // the read's time on the records' clock
  uint32_t lines, hz;         // INTF1 total lines per frame at the last record; the verified fixed refresh (0 unknown)
};
static_assert(sizeof(Header) == 56, "the reader's header size");

constexpr uint16_t line16(uint32_t line) { return line > 0xffffu ? uint16_t(0xffffu) : uint16_t(line); }

struct Ring {
  Entry *slots = nullptr;
  uint32_t capacity = 0;      // a power of two
  uint64_t total = 0;         // written with release, read with acquire
  uint32_t lines = 0;

  bool on() const { return slots && capacity; }
  // The writer: the slot first, then the count that makes it visible.
  void record(const Entry &e)
  {
    if (!on()) return;
    const uint64_t t = __atomic_load_n(&total, __ATOMIC_RELAXED);
    slots[t & (capacity - 1)] = e;
    __atomic_store_n(&total, t + 1, __ATOMIC_RELEASE);
  }
  // A reader: the newest records (at most max) into out, oldest first. between() runs after the copy (tests: the writer racing).
  // A record is dropped when its slot may have been reused while it was copied: sequence s is safe only while the writer has not
  // started s + capacity, that is s + capacity > the total read after the copy (so a full ring yields capacity - 1 records).
  template <class Between>
  uint32_t snapshot(Entry *out, uint32_t max, uint64_t *first, uint64_t *seen, Between between) const
  {
    *first = *seen = 0;
    if (!on() || !out) return 0;
    const uint64_t t1 = __atomic_load_n(&total, __ATOMIC_ACQUIRE);
    uint64_t n = t1 < capacity ? t1 : capacity;
    if (n > max) n = max;
    const uint64_t begin = t1 - n;
    for (uint64_t i = 0; i < n; ++i) out[i] = slots[(begin + i) & (capacity - 1)];
    between();
    const uint64_t t2 = __atomic_load_n(&total, __ATOMIC_ACQUIRE);
    uint64_t safe = t2 >= capacity ? t2 - capacity + 1 : 0;   // the oldest sequence still intact
    if (safe > t1) safe = t1;
    const uint64_t drop = safe > begin ? safe - begin : 0;
    if (drop) memmove(out, out + drop, size_t(n - drop) * sizeof(Entry));
    *first = begin + drop;
    *seen = t1;
    return uint32_t(n - drop);
  }
  uint32_t snapshot(Entry *out, uint32_t max, uint64_t *first, uint64_t *seen) const
  {
    return snapshot(out, max, first, seen, [] {});
  }
};

constexpr Header header(uint32_t capacity, uint32_t count, uint64_t first, uint64_t total, uint64_t nowUs, uint32_t lines, uint32_t hz)
{
  return Header{kMagic, kVersion, uint32_t(sizeof(Header)), uint32_t(sizeof(Entry)), capacity, count, first, total, nowUs, lines, hz};
}

}  // namespace flipring
}  // namespace pianodpu
