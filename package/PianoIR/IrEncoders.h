// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoIR's frame encoders (plain C, header-only, so the future app reuses this exact file; no IOKit, no I/O, facts from the
// public protocol descriptions): durations in microseconds, pulse first, alternating, the first entry a pulse.
//   ir_nec_frame  NEC (carrier 38 kHz): 9000 us pulse, 4500 us space, 32 bits LSB first (address, ~address, command,
//     ~command); a 0 bit is a 560 us pulse and a 560 us space, a 1 bit a 560 us pulse and a 1690 us space; a trailing
//     560 us pulse. The list is the wire's runs: 2 + 2 per bit + 1 = 67 entries, odd, pulse first and last. (The task
//     text says "35" - it counted a bit's pulse and space as one entry; the wire needs both halves, so 67 it is, and
//     every test asserts the 67 entries the protocol's constants give.)
//   ir_rc5_frame  RC5 (carrier 36 kHz): 14 bits: two start bits (1,1), a toggle bit (fixed 0 here), 5 address bits MSB
//     first, 6 command bits MSB first. Manchester half-bits of 889 us: a logical 1 is the space half first and the pulse
//     half second, a logical 0 the pulse half first and the space half second. The emitted list is the run-length encoding
//     of the line state: the leading low run (the idle line plus the first start bit's leading space) is not emitted, and
//     a trailing low run is dropped too (the wire beyond it is the idle line a transfer's zero-padded tail already gives).
//     So the list starts and ends with a pulse and its count is odd (between 8 and 27: consecutive same-state half-bits
//     merge into one longer entry). The caller's array must hold 27.
//   ir_sony_frame SIRC 12-bit (carrier 40 kHz): 2400 us pulse + 600 us space leader, then 7 command bits and 5 device bits
//     LSB first: a 0 bit is a 600 us pulse and a 600 us space, a 1 bit a 600 us pulse and a 1200 us space. Sony frames end
//     on the last bit's space, so the emitted list (26 entries, even) ends with a space; the driver requires an odd count
//     ending on a pulse, so the CLI appends a 600 us pulse as a visible carrier stop and sends 27 (this header emits 26).
// Each returns the entry count or a negative errno-style error (-22 for bad arguments).
#ifndef PIANO_IR_ENCODERS_H
#define PIANO_IR_ENCODERS_H
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IR_NEC_ENTRIES 67
#define IR_RC5_MAX_ENTRIES 27   // RC5's emitted list is odd and at most this long
#define IR_SONY_ENTRIES 26
#define IR_NEC_PERIOD_US 110000   // the repeat spacing the CLI keeps between NEC frames

static inline int ir_nec_frame(unsigned addr, unsigned cmd, uint32_t *us)
{
  if (!us || addr > 0xffu || cmd > 0xffu) return -22;
  unsigned k = 0;
  us[k++] = 9000u;
  us[k++] = 4500u;
  const unsigned word = addr | (~addr & 0xffu) << 8 | cmd << 16 | (~cmd & 0xffu) << 24;   // 32 bits, LSB first
  for (unsigned b = 0; b < 32u; ++b) {
    us[k++] = 560u;
    us[k++] = (word >> b) & 1u ? 1690u : 560u;
  }
  us[k++] = 560u;
  return (int)k;
}

static inline int ir_rc5_frame(unsigned addr, unsigned cmd, uint32_t *us)
{
  if (!us || addr > 0x1fu || cmd > 0x3fu) return -22;
  unsigned bits[14];
  bits[0] = 1u;                          // start bit 1
  bits[1] = 1u;                          // start bit 2
  bits[2] = 0u;                          // toggle: fixed 0 (the app would flip it per key press)
  for (unsigned b = 0; b < 5u; ++b) bits[3 + b] = (addr >> (4u - b)) & 1u;   // address MSB first
  for (unsigned b = 0; b < 6u; ++b) bits[8 + b] = (cmd >> (5u - b)) & 1u;    // command MSB first
  int st[28];                            // the line state of every half-bit: 1 = pulse, 0 = space
  for (unsigned b = 0; b < 14u; ++b) {
    st[2 * b] = bits[b] ? 0 : 1;         // a 1 leads with its space half, a 0 with its pulse half
    st[2 * b + 1] = bits[b] ? 1 : 0;
  }
  // run-length encode; skip the leading low run (idle line plus the first start bit's leading space, not emitted)
  unsigned i = 0, k = 0;
  while (i < 28u && st[(int) i] == 0) ++i;
  while (i < 28u) {
    const int s = st[(int) i];
    unsigned r = 0;
    while (i < 28u && st[(int) i] == s) {
      ++r;
      ++i;
    }
    if (i == 28u && s == 0) break;       // the trailing space: the idle line, not emitted (ends on the last pulse)
    us[k++] = r * 889u;
  }
  return (int)k;
}

static inline int ir_sony_frame(unsigned cmd, unsigned dev, uint32_t *us)
{
  if (!us || cmd > 0x7fu || dev > 0x1fu) return -22;
  unsigned k = 0;
  us[k++] = 2400u;
  us[k++] = 600u;
  const unsigned word = cmd | dev << 7;   // 12 bits, LSB first (7 command bits, then 5 device bits)
  for (unsigned b = 0; b < 12u; ++b) {
    us[k++] = 600u;
    us[k++] = (word >> b) & 1u ? 1200u : 600u;
  }
  return (int)k;   // 26, even: the CLI appends a 600 us pulse for the driver's odd-count rule
}

#ifdef __cplusplus
}
#endif

#endif
