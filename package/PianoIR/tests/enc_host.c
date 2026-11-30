// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of PianoIR's C encoders (package/PianoIR/IrEncoders.h): the NEC golden frame (asserted entry by entry against a
// list computed here from the protocol's constants), an RC5 round-trip through a small decoder written for the encoder's own
// Manchester convention, the Sony leader and bit structure, and the pulse-first / pulse-last contract (Sony ends on a space
// unless the CLI's carrier-stop pulse is appended). Plain C11; run from tooling/k27/build-native-piano-ir.sh.
#include "IrEncoders.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(c)                                                      \
  do {                                                                \
    ++checks;                                                         \
    if (!(c)) {                                                       \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);            \
      ++failures;                                                     \
    }                                                                 \
  } while (0)

static void test_nec_golden(void)
{
  uint32_t us[IR_NEC_ENTRIES];
  CHECK(ir_nec_frame(0x04, 0x08, us) == IR_NEC_ENTRIES);
  // the 67-entry list computed here from the spec constants: 0x04 LSB first = 0,0,1,0,0,0,0,0; ~0xFB LSB first =
  // 1,1,0,1,1,1,1,1; 0x08 LSB first = 0,0,0,1,0,0,0,0; ~0xF7 LSB first = 1,1,1,0,1,1,1,1
  const int bits[32] = {
      0, 0, 1, 0, 0, 0, 0, 0,   // address 0x04, LSB first
      1, 1, 0, 1, 1, 1, 1, 1,   // ~address 0xFB, LSB first
      0, 0, 0, 1, 0, 0, 0, 0,   // command 0x08, LSB first
      1, 1, 1, 0, 1, 1, 1, 1,   // ~command 0xF7, LSB first
  };
  uint32_t want[IR_NEC_ENTRIES];
  unsigned k = 0;
  want[k++] = 9000;
  want[k++] = 4500;
  for (unsigned b = 0; b < 32; ++b) {
    want[k++] = 560;
    want[k++] = bits[b] ? 1690 : 560;
  }
  want[k++] = 560;
  CHECK(k == IR_NEC_ENTRIES);
  for (unsigned i = 0; i < IR_NEC_ENTRIES; ++i) CHECK(us[i] == want[i]);
  // the encoder's other bounds
  CHECK(ir_nec_frame(0x100, 0xff, us) < 0);
  CHECK(ir_nec_frame(0, 0, NULL) < 0);
  // NEC frames start with a pulse and end with a pulse; the count is odd
  CHECK(us[0] == 9000 && us[IR_NEC_ENTRIES - 1] == 560);
  CHECK((IR_NEC_ENTRIES & 1u) == 1u);
}

// The decoder for the encoder's own convention: half-bit states run-length encoded; the leading low run is dropped and so
// is a trailing low run. Expand the runs back to half-bit states, then read the 14 bits as pairs (low,high) = 1, (high,low) = 0.
static void test_rc5_roundtrip(void)
{
  struct {
    unsigned addr, cmd;
  } cases[] = {{0, 0}, {0x1f, 0x3f}, {0x0b, 0x1a}, {0x10, 0x01}, {0x00, 0x3f}, {0x1f, 0x00}};
  uint32_t us[IR_RC5_MAX_ENTRIES];
  for (size_t t = 0; t < sizeof cases / sizeof cases[0]; ++t) {
    const int n = ir_rc5_frame(cases[t].addr, cases[t].cmd, us);
    CHECK(n > 0 && n <= IR_RC5_MAX_ENTRIES);
    CHECK(n & 1);                              // odd count: the driver takes it
    CHECK(us[0] % 889u == 0 && us[n - 1] % 889u == 0);   // every entry is whole half-bits
    CHECK(n == 0 || us[0] != 0);               // starts with a pulse
    // expand to half-bit states and decode
    int st[28];
    unsigned ns = 0, i = 0;
    while (i < (unsigned) n) {
      const unsigned half = us[i] / 889u;
      const int s = (i & 1u) ? 0 : 1;         // even list index = pulse, odd = space
      for (unsigned h = 0; h < half; ++h) st[ns++] = s;
      ++i;
    }
    CHECK(ns <= 28);
    // the first start bit is a 1 by convention (its leading low half was dropped): decode pairs from the pulse
    unsigned bits[14];
    bits[0] = 1u;
    unsigned pos = 1;                          // half-bit 1 = start bit 1's pulse half
    for (unsigned b = 1; b < 14; ++b) {
      CHECK(pos < ns);                         // the bit's first half is always present
      // 1 = low half then high half; 0 = high half then low. The last bit's low half may be the dropped trailing
      // space (a missing second half is the idle line, i.e. a 0 bit).
      bits[b] = (pos + 1 < ns && st[pos] == 0 && st[pos + 1] == 1) ? 1u : 0u;
      pos += 2;
    }
    CHECK(bits[1] == 1u);                      // the second start bit
    unsigned addr = 0;
    for (unsigned b = 0; b < 5; ++b) addr = addr << 1 | bits[3 + b];    // address MSB first
    unsigned cmd = 0;
    for (unsigned b = 0; b < 6; ++b) cmd = cmd << 1 | bits[8 + b];      // command MSB first
    CHECK(addr == cases[t].addr && cmd == cases[t].cmd);
    CHECK(bits[2] == 0u);                      // toggle fixed 0
  }
  // bad arguments
  CHECK(ir_rc5_frame(0x20, 0, us) < 0);
  CHECK(ir_rc5_frame(0, 0x40, us) < 0);
}

static void test_sony(void)
{
  uint32_t us[IR_SONY_ENTRIES + 1];
  CHECK(ir_sony_frame(0x01, 0x01, us) == IR_SONY_ENTRIES);
  CHECK(us[0] == 2400u && us[1] == 600u);      // the leader
  // 7 command bits then 5 device bits, LSB first: cmd 0x01 -> 1,0,0,0,0,0,0 ; dev 0x01 -> 1,0,0,0,0
  const int bits[12] = {1, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0};
  for (unsigned b = 0; b < 12; ++b) {
    CHECK(us[2 + 2 * b] == 600u);
    CHECK(us[3 + 2 * b] == (bits[b] ? 1200u : 600u));
  }
  // Sony frames end on a space (documented exception); the CLI's carrier-stop pulse makes the send pulse-last and odd
  CHECK(us[IR_SONY_ENTRIES - 1] != 2400u);
  CHECK((IR_SONY_ENTRIES & 1u) == 0u);
  CHECK(ir_sony_frame(0x80, 0, us) < 0);
  CHECK(ir_sony_frame(0, 0x20, us) < 0);
}

int main(void)
{
  test_nec_golden();
  test_rc5_roundtrip();
  test_sony();
  printf("PianoIR encoder tests: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
