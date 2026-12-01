// SPDX-License-Identifier: GPL-2.0-or-later
// Host tests of DpuFlipRing.h (piano-dpu-flip-ring): order, wrap, a bounded reader, the writer racing a reader's copy.
#include "DpuFlipRing.h"

#include <cstdio>
#include <cstdlib>
#include <vector>

using namespace pianodpu::flipring;

static int failures = 0;
#define CHECK(x)                                                              \
  do {                                                                        \
    if (!(x)) {                                                               \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);                \
      ++failures;                                                             \
    }                                                                         \
  } while (0)

static Entry entry(uint64_t seq)
{
  return Entry{1000000 + seq * 8333, uint32_t(seq), uint32_t(seq + 1), uint16_t(seq % 2310), uint16_t((seq * 7) % 2310), 6000, 300, 1};
}

static void testOffAndEmpty()
{
  Ring off;
  Entry out[4];
  uint64_t first = 9, seen = 9;
  off.record(entry(0));
  CHECK(!off.on() && off.snapshot(out, 4, &first, &seen) == 0 && first == 0 && seen == 0);
  std::vector<Entry> slots(8);
  Ring r{slots.data(), 8};
  CHECK(r.on() && r.snapshot(out, 4, &first, &seen) == 0 && seen == 0);
  CHECK(r.snapshot(nullptr, 4, &first, &seen) == 0);
}

static void testOrderAndWrap()
{
  std::vector<Entry> slots(8);
  Ring r{slots.data(), 8};
  Entry out[16];
  uint64_t first = 0, seen = 0;
  for (uint64_t i = 0; i < 5; ++i) r.record(entry(i));
  CHECK(r.snapshot(out, 16, &first, &seen) == 5 && first == 0 && seen == 5);
  for (uint64_t i = 0; i < 5; ++i) CHECK(out[i].frameBefore == i && out[i].us == 1000000 + i * 8333);
  for (uint64_t i = 5; i < 21; ++i) r.record(entry(i));
  // a full ring gives capacity - 1: the writer may be inside the oldest slot (sequence 21 goes where 13 was) with total still 21
  CHECK(r.snapshot(out, 16, &first, &seen) == 7 && first == 14 && seen == 21);
  for (uint64_t i = 0; i < 7; ++i) CHECK(out[i].frameBefore == 14 + i);
  // a reader with a small buffer gets the newest
  CHECK(r.snapshot(out, 3, &first, &seen) == 3 && first == 18 && seen == 21);
  CHECK(out[0].frameBefore == 18 && out[2].frameBefore == 20);
}

static void testWriterDuringCopy()
{
  std::vector<Entry> slots(8);
  Ring r{slots.data(), 8};
  Entry out[8];
  uint64_t first = 0, seen = 0;
  for (uint64_t i = 0; i < 20; ++i) r.record(entry(i));
  // three records land while the reader copies: sequences 12..14 were reused (their slots hold 20..22), 15 may be mid-write
  const uint32_t n = r.snapshot(out, 8, &first, &seen, [&] { for (uint64_t i = 20; i < 23; ++i) r.record(entry(i)); });
  CHECK(n == 4 && first == 16 && seen == 20);
  for (uint32_t i = 0; i < n; ++i) CHECK(out[i].frameBefore == 16 + i);
  // more than a whole ring lands: nothing of the copy survives, and the next read is whole again
  const uint32_t none = r.snapshot(out, 8, &first, &seen, [&] { for (uint64_t i = 23; i < 40; ++i) r.record(entry(i)); });
  CHECK(none == 0 && seen == 23 && first == 23);
  CHECK(r.snapshot(out, 8, &first, &seen) == 7 && first == 33 && seen == 40);
  // before the first wrap nothing is dropped whatever lands
  std::vector<Entry> fresh(8);
  Ring young{fresh.data(), 8};
  young.record(entry(0));
  young.record(entry(1));
  CHECK(young.snapshot(out, 8, &first, &seen, [&] { for (uint64_t i = 2; i < 7; ++i) young.record(entry(i)); }) == 2 && first == 0);
}

static void testHeader()
{
  const Header h = header(kCapacity, 3, 10, 13, 42, 2310, 120);
  CHECK(h.magic == kMagic && h.version == kVersion && h.headerBytes == 56 && h.entryBytes == 32);
  CHECK(h.capacity == 8192 && h.count == 3 && h.first == 10 && h.total == 13 && h.nowUs == 42 && h.lines == 2310 && h.hz == 120);
  CHECK((kCapacity & (kCapacity - 1)) == 0);
  CHECK(line16(2309) == 2309 && line16(0x12345) == 0xffff);
}

int main()
{
  testOffAndEmpty();
  testOrderAndWrap();
  testWriterDuringCopy();
  testHeader();
  if (failures) return 1;
  std::printf("dpu_flip_ring_host: PASS\n");
  return 0;
}
