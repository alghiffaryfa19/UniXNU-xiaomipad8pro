// SPDX-License-Identifier: BSD-2-Clause-Patent
// UniXNU-piano 2026-11-29: the machdep.piano_data_io line (DataIoLine.h), formatted as the kernel does.
// The ufs-slots merge appended fields after store_state=N and the boot unit piano-data-concurrent, which read it as the last
// field, silently left the Data store in single-gate mode. This test pins the contract: store_state=N is the last field, it is
// present exactly once as a whole field, and even the longest possible line fits the kernel's buffer (a truncated line loses
// store_state first). The argument list mirrors NativeRamBlock::directStatsSysctl by type: -Wformat (-Werror here) refuses a test
// whose arguments no longer match the format, so a format change cannot pass unnoticed.
#include "../DataIoLine.h"

#pragma clang diagnostic error "-Wformat"   // a format/argument mismatch is a build error, not a warning

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

static unsigned failures = 0, checks = 0;
#define CHECK(c) do { ++checks; if (!(c)) { ++failures; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

// DIO_ARGS(u32, u64, i32): the arguments of directStatsSysctl's snprintf in order (the %u / %llu / %d / %08x conversions).
#define DIO_ARGS(u32, u64, i32) \
    "single-gate", u32(2), u32(3), u64(4), u64(5), u32(6), \
    u32(7), u64(8), u64(9), u64(10), u64(11), u64(12), \
    u64(13), u64(14), u32(15), i32(16), i32(17), u32(18), \
    u64(19), u64(20), u64(21), u64(22), u64(23), u64(24), \
    u64(25), u32(26), u32(27), u64(28), u32(29), u64(30), \
    u64(31), u64(32), u64(33), u64(34), u32(35), u64(36), \
    u64(37), u64(38), u64(39), u32(40), u32(41), u64(42), \
    u64(43), u32(44), u32(45), u64(46), u64(47), u64(48), \
    u64(49), u64(50), u64(51), u64(52), u64(53), u64(54), \
    u64(55), u64(56), u64(57), u64(58), u64(59), u64(60), \
    u64(61), u64(62), u64(63), u64(64), u32(65), u32(66), \
    u32(67), u32(68), u32(69), u64(70), u64(71), u64(72), \
    u64(73), u32(74), u32(75), u32(76), u64(77), u32(78), \
    u32(79), u64(80), u64(81), u64(82), u64(83), u64(84), \
    u64(85), u64(86), u32(87), u32(88), u32(89), u32(90), \
    u32(91), u64(92), u64(93), u64(94), i32(95), u32(96), \
    u32(97), u32(98), u32(99), u32(100), u64(101), u64(102), \
    u64(103), u32(104), u64(105), u32(106), u64(107), u64(108), u64(109), u64(110), u64(111), \
    u64(112), u64(113), u64(114), u64(115), u64(116), u64(117), u64(118), u64(119), u64(120), u64(121), u32(2)

static std::string format(int kind, unsigned state)
{
  char line[PIANO_DATA_IO_LINE_MAX];
  int n;
#define LO32(n) static_cast<unsigned>(n)
#define LO64(n) static_cast<unsigned long long>(n)
#define LOI(n) static_cast<int>(n)
#define HI32(n) static_cast<unsigned>(~0u)
#define HI64(n) static_cast<unsigned long long>(~0ull)
#define HII(n) static_cast<int>(-2147483647 - 1)
  if (kind == 0) n = snprintf(line, sizeof line, PIANO_DATA_IO_FORMAT, DIO_ARGS(LO32, LO64, LOI));
  else n = snprintf(line, sizeof line, PIANO_DATA_IO_FORMAT, DIO_ARGS(HI32, HI64, HII));
  CHECK(n > 0 && static_cast<size_t>(n) < sizeof line);   // not truncated
  (void) state;
  return std::string(line);
}

static std::vector<std::string> fields(const std::string &s)
{
  std::vector<std::string> v; size_t i = 0;
  while (i < s.size()) { size_t j = s.find(' ', i); if (j == std::string::npos) j = s.size(); v.push_back(s.substr(i, j - i)); i = j + 1; }
  return v;
}

int main()
{
  for (int kind = 0; kind < 2; ++kind) {
    std::string s = format(kind, 2);
    const char *what = kind ? "largest values" : "small values";
    printf("%s: %zu of %d bytes\n", what, s.size(), PIANO_DATA_IO_LINE_MAX);
    CHECK(s.size() + 1 < PIANO_DATA_IO_LINE_MAX);
    CHECK(!s.empty() && s.back() != ' ' && s.back() != '\n');
    // The contract: ends with " store_state=<n>" (what `sed 's/.* store_state=\([0-9][0-9]*\)$/\1/p'` needs).
    size_t p = s.rfind(" " PIANO_DATA_IO_LAST_FIELD);
    CHECK(p != std::string::npos);
    if (p != std::string::npos) {
      std::string tail = s.substr(p + 1 + strlen(PIANO_DATA_IO_LAST_FIELD));
      CHECK(!tail.empty() && tail.find_first_not_of("0123456789") == std::string::npos);
    }
    CHECK(fields(s).back().rfind(PIANO_DATA_IO_LAST_FIELD, 0) == 0);
    // Exactly one whole store_state field (persist's plain `state=` is a different field).
    unsigned whole = 0, plain = 0;
    for (auto &f : fields(s)) { if (f.rfind("store_state=", 0) == 0) ++whole; if (f.rfind("state=", 0) == 0) ++plain; }
    CHECK(whole == 1 && plain == 1);
    CHECK(fields(s).front().rfind("mode=", 0) == 0);   // the head consumers match (`mode=single-gate `)
  }
  std::string s = format(0, 2);
  CHECK(s.size() > 2 && s.compare(s.size() - strlen(" store_state=2"), std::string::npos, " store_state=2") == 0);
  CHECK(s.rfind("mode=single-gate depth=", 0) == 0);
  CHECK(s.find(" large_publishes=") != std::string::npos && s.find(" large_publishes=") < s.rfind(" store_state="));
  CHECK(s.find(" zero_copy_cmds=") != std::string::npos && s.find(" zero_copy_cmds=") < s.rfind(" store_state="));
  if (failures) { printf("%u of %u checks failed\n", failures, checks); return 1; }
  printf("%u checks passed\n", checks);
  return 0;
}
