// SPDX-License-Identifier: GPL-2.0-or-later
// Host test of NativeGopDisplay's ColorSync ICC block transport (GopColorBlock.h; the REA of 2026-12-02,
// docs/drivers/native-gop-display.md):
//   - the gate: piano-dpu-pcc=0 (the default; fDpuNightShift forces it too) answers the inherited stub's
//     kIOReturnUnsupported for every argument, an unknown block command the same, a malformed scalar count or payload
//     length (and a null buffer) kIOReturnBadArgument, only the exact envelopes pass;
//   - the ICC matrix (block 0x33, 0x40 bytes, 3 scalars): 16 s15Fixed16 words, the top-left 3x3 of the row-major 4x4 as
//     nine S31.32 words, both negative conventions, the fourth column counted and ignored, +-4 refused;
//   - the ICC TRC curve (block 0x34, 0x290 bytes, 4 scalars): the sub-type word, 163 s15Fixed16 samples interpolated into
//     the 771-word IOMFBGammaTable layout, the channels identical, negatives clamped, a wrong sub-type, length, tail or
//     monotonicity refused;
//   - the hand-off: the fitted table DpuPcc.h's fitGamma accepts (the identical ramps are a scaled copy, the diagonal 1:1),
//     and the matrix words pcc::decodeS3132 accepts into the same Q16.16 matrix the family's slot 15 then keeps.
//   c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I.. -I../../PianoDpu \
//     gop_color_block_host.cpp -o /tmp/gop_color_block_host && /tmp/gop_color_block_host
#include "../GopColorBlock.h"
#include "DpuPcc.h"
#include <cstdio>
#include <cstring>
#include <initializer_list>

using namespace gopblock;
using namespace pianodpu::pcc;
static int failures, checks;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static void put32(unsigned char *p, uint32_t v)
{
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
  p[2] = uint8_t(v >> 16);
  p[3] = uint8_t(v >> 24);
}

// s15Fixed16 of a Q16.16 count (the payloads' unit).
static uint32_t fixed16(int64_t v) { return uint32_t(v); }

// The gate --------------------------------------------------------------------------------------------------------------------------------
static void testGate()
{
  // Default off (and fDpuNightShift forces fDpuPcc = 0): every answer is the stub's, nothing is a bad argument.
  for (const uint32_t id : {kIccMatrix, kIccCurve, 0x35u, 0u, 0xffffffffu}) {
    const Gate g = gate(0, id, 0, kMatrixScalars, kMatrixPayloadLen, true);
    CHECK(!g.ok && !g.badArgument && g.id == 0);
    const Gate h = gate(0, 0, id, kCurveScalars, kCurvePayloadLen, true);
    CHECK(!h.ok && !h.badArgument && h.id == 0);
  }
  // The command is recognised in either unsigned argument (the space-vs-block split is needs-live-check).
  for (const uint32_t a : {0u, 1u, 0x32u, 0x35u}) {
    CHECK(gate(1, a, kIccMatrix, kMatrixScalars, kMatrixPayloadLen, true).id == kIccMatrix);
    CHECK(gate(1, kIccCurve, a, kCurveScalars, kCurvePayloadLen, true).id == kIccCurve);
    CHECK(gate(1, a, kIccCurve, kCurveScalars, kCurvePayloadLen, true).id == kIccCurve);
    CHECK(gate(1, kIccMatrix, a, kMatrixScalars, kMatrixPayloadLen, true).id == kIccMatrix);
  }
  // An unknown command is the stub's Unsupported, not a bad argument, whichever argument it is.
  const Gate unknown = gate(1, 0x35, 0, 3, 0x40, true);
  CHECK(!unknown.ok && !unknown.badArgument && unknown.id == 0);
  // The matrix's envelope: exactly 3 scalars, exactly 0x40 bytes, a buffer.
  CHECK(gate(1, kIccMatrix, 0, 3, 0x40, true).ok);
  CHECK(gate(1, kIccMatrix, 0, 2, 0x40, true).badArgument);
  CHECK(gate(1, kIccMatrix, 0, 4, 0x40, true).badArgument);
  CHECK(gate(1, kIccMatrix, 0, 3, 0x48, true).badArgument);
  CHECK(gate(1, kIccMatrix, 0, 3, 0x40, false).badArgument);   // payload == nullptr
  // The curve's envelope: exactly 4 scalars, exactly 0x290 bytes.
  CHECK(gate(1, 0, kIccCurve, 4, 0x290, true).ok);
  CHECK(gate(1, 0, kIccCurve, 3, 0x290, true).badArgument);
  CHECK(gate(1, 0, kIccCurve, 5, 0x290, true).badArgument);
  CHECK(gate(1, 0, kIccCurve, 4, 0x291, true).badArgument);
  CHECK(gate(1, 0, kIccCurve, 4, 0x290, false).badArgument);
  // The slots and the fixed sizes the readback serves.
  const Gate m = gate(1, kIccMatrix, 0, 3, 0x40, true), c = gate(1, 0, kIccCurve, 4, 0x290, true);
  CHECK(m.slot == 0 && m.size == kMatrixPayloadLen && c.slot == 1 && c.size == kCurvePayloadLen);
  // get_block_size: envelope=false, only the out pointer counts.
  const Gate s = gate(1, kIccCurve, 0, 0, 0, true, false);
  CHECK(s.ok && !s.badArgument && s.size == kCurvePayloadLen);
  const Gate n = gate(1, kIccCurve, 0, 0, 0, false, false);
  CHECK(!n.ok && n.badArgument);
  const Gate off = gate(0, kIccCurve, 0, 0, 0, true, false);
  CHECK(!off.ok && !off.badArgument);
}

// Fixed16 ---------------------------------------------------------------------------------------------------------------------------------
static void testFixed16()
{
  CHECK(!decodeFixed16(fixed16(4 << 16) + 1).ok);   // just above 4.0: no convention reads it
  CHECK(decodeFixed16(fixed16(4 << 16)).ok && decodeFixed16(fixed16(4 << 16)).value == 4 << 16);
  CHECK(decodeFixed16(0).ok && decodeFixed16(0).value == 0);
  CHECK(decodeFixed16(0x00010000).value == 0x10000);                    // 1.0
  CHECK(decodeFixed16(0x00008000).value == 0x8000);                     // 0.5
  CHECK(decodeFixed16(0x0003ffff).value == 0x3ffff);                    // just under 4.0, fraction kept
  CHECK(!decodeFixed16(0x00040001).ok);                                 // just above 4.0, positive
  CHECK(decodeFixed16(0xffff0000).value == -0x10000);                   // -1.0, two's complement
  CHECK(decodeFixed16(0xfffc0000).ok && decodeFixed16(0xfffc0000).value == -(4 << 16));   // -4.0, two's complement
  CHECK(decodeFixed16(0x80010000).value == -0x10000);                   // -1.0, sign-magnitude
  CHECK(decodeFixed16(0x80000000).value == 0);                          // -0.0 read as sign-magnitude
  CHECK(!decodeFixed16(0xfff00000).ok && !decodeFixed16(0x8f000000).ok);
}

// The matrix (block 0x33) ------------------------------------------------------------------------------------------------------------------
static void testMatrix()
{
  unsigned char payload[kMatrixPayloadLen] = {};
  // Identity, laid out row-major 4x4.
  for (unsigned i = 0; i < 4; ++i) put32(payload + 4 * (4 * i + i), fixed16(0x10000));
  const MatrixDecode d = decodeMatrix(payload, sizeof(payload));
  CHECK(d.ok && !d.offsets);
  for (unsigned k = 0; k < 9; ++k) {
    const unsigned r = k / 3, c = k % 3;
    CHECK(d.words[k] == (r == c ? 1ull << 32 : 0));   // S31.32, 1.0 = 1 << 32
  }
  // The top-left 3x3 of the 4x4: a marker at row 1, column 1 lands in words[4], row 2 column 2 in words[8].
  memset(payload, 0, sizeof(payload));
  put32(payload + 4 * 5, fixed16(0x18000));   // 1.5
  put32(payload + 4 * 10, fixed16(0x20000));  // 2.0
  const MatrixDecode marked = decodeMatrix(payload, sizeof(payload));
  CHECK(marked.ok && marked.words[4] == 0x180000000ull);   // 1.5, at row 1 column 1
  CHECK(marked.words[8] == 0x200000000ull);                // 2.0, at row 2 column 2
  CHECK(marked.words[0] == 0 && marked.words[1] == 0 && marked.words[2] == 0);
  // -1.0 on the diagonal, in both negative conventions: S31.32 -1.0 = 0xffffffff00000000.
  memset(payload, 0, sizeof(payload));
  put32(payload, 0xffff0000);                 // -1.0 two's complement
  put32(payload + 4 * 5, 0x80010000);         // -1.0 sign-magnitude
  const MatrixDecode neg = decodeMatrix(payload, sizeof(payload));
  CHECK(neg.ok && neg.words[0] == 0xffffffff00000000ull && neg.words[4] == 0xffffffff00000000ull);
  // The fourth column (offsets, no PCC equivalent): counted, ignored; word 15 is the 4x4's homogeneous 1.0, not an offset.
  memset(payload, 0, sizeof(payload));
  for (unsigned i = 0; i < 4; ++i) put32(payload + 4 * (4 * i + i), fixed16(0x10000));
  put32(payload + 4 * 3, fixed16(0x1000));
  put32(payload + 4 * 7, fixed16(0x800));
  const MatrixDecode off = decodeMatrix(payload, sizeof(payload));
  CHECK(off.ok && off.offsets == 2);
  CHECK(off.words[0] == 1ull << 32 && off.words[4] == 1ull << 32 && off.words[8] == 1ull << 32);
  CHECK(off.words[1] == 0 && off.words[2] == 0 && off.words[3] == 0 && off.words[5] == 0 && off.words[6] == 0 && off.words[7] == 0);
  // A coefficient outside +-4.0 is refused; so is a wrong length.
  put32(payload + 4 * 4, fixed16(5 << 16));
  CHECK(!decodeMatrix(payload, sizeof(payload)).ok);
  CHECK(!decodeMatrix(payload, sizeof(payload) - 1).ok);
  CHECK(!decodeMatrix(payload, 0).ok);
}

// The curve (block 0x34) -------------------------------------------------------------------------------------------------------------------
static void buildCurve(unsigned char *payload, uint32_t type, const int64_t v[kCurveSamples])
{
  put32(payload, type);
  for (unsigned k = 0; k < kCurveSamples; ++k) put32(payload + 4 + 4 * k, uint32_t(v[k]));
}
static void testCurve()
{
  unsigned char payload[kCurvePayloadLen] = {};
  int64_t ramp[kCurveSamples];
  for (unsigned k = 0; k < kCurveSamples; ++k) ramp[k] = k * 0x10000 / (kCurveSamples - 1);   // the identity TRC, 0..1.0
  buildCurve(payload, 8, ramp);
  const CurveDecode d = decodeCurve(payload, sizeof(payload));
  CHECK(d.ok && d.type == 8 && !d.clamped);
  for (unsigned c = 0; c < 3; ++c) {
    CHECK(d.gamma[c * gopblock::kGammaChannelWords] == 0);   // the header word
    for (unsigned i = 0; i < gopblock::kGammaEntries; ++i) {
      const uint32_t step = i * (kCurveSamples - 1), pos = step / (gopblock::kGammaEntries - 1), rem = step % (gopblock::kGammaEntries - 1);
      const uint32_t want = pos + 1 >= kCurveSamples
          ? uint32_t(ramp[pos])
          : uint32_t(ramp[pos] + (ramp[pos + 1] - ramp[pos]) * rem / (gopblock::kGammaEntries - 1));
      CHECK(d.gamma[c * gopblock::kGammaChannelWords + 1 + i] == want);
    }
    CHECK(d.gamma[c * gopblock::kGammaChannelWords + 1] == 0);
    CHECK(d.gamma[c * gopblock::kGammaChannelWords + gopblock::kGammaEntries] == 0x10000);
  }
  for (unsigned i = 0; i < gopblock::kGammaWords; ++i) CHECK(d.gamma[i] == d.gamma[i % gopblock::kGammaChannelWords]);   // channels identical
  // The fitGamma round trip: the identical ramps are a scaled copy, the diagonal 1:1, handed to PianoDpuGammaTable.
  const GammaFit f = fitGamma(d.gamma, gopblock::kGammaWords);
  CHECK(f.ok && f.m.m[0][0] == kOne && f.m.m[1][1] == kOne && f.m.m[2][2] == kOne);
  // Every sub-type the 27.3 dispatch knows is accepted, none outside.
  for (const uint32_t t : kCurveTypes) {
    buildCurve(payload, t, ramp);
    CHECK(decodeCurve(payload, sizeof(payload)).ok);
  }
  for (const uint32_t t : {0u, 1u, 7u, 10u, 0x10u, 0xffffffffu}) {
    buildCurve(payload, t, ramp);
    CHECK(!decodeCurve(payload, sizeof(payload)).ok);
  }
  // A wrong length is refused before anything is read.
  buildCurve(payload, 8, ramp);
  CHECK(!decodeCurve(payload, sizeof(payload) - 4).ok);
  CHECK(!decodeCurve(payload, sizeof(payload) + 4).ok);   // the caller's buffer may not over-read either: length is exact
  // Negatives are clamped to 0 and counted; the ramp stays monotonic.
  int64_t negatives[kCurveSamples];
  for (unsigned k = 0; k < kCurveSamples; ++k) negatives[k] = k < 3 ? -0x8000 : k * 0x10000 / (kCurveSamples - 1);
  buildCurve(payload, 9, negatives);
  const CurveDecode cl = decodeCurve(payload, sizeof(payload));
  CHECK(cl.ok && cl.clamped == 3 && cl.type == 9);
  CHECK(cl.gamma[1] == 0);
  // A ramp that ends at 0 is refused; a non-monotonic ramp is refused.
  int64_t zero[kCurveSamples] = {};
  buildCurve(payload, 8, zero);
  CHECK(!decodeCurve(payload, sizeof(payload)).ok);
  int64_t dip[kCurveSamples];
  for (unsigned k = 0; k < kCurveSamples; ++k) dip[k] = k * 0x10000 / (kCurveSamples - 1);
  dip[80] = dip[79] - 1;
  buildCurve(payload, 0xd, dip);
  const CurveDecode mono = decodeCurve(payload, sizeof(payload));
  CHECK(!mono.ok && mono.type == 0xd);
  // A sample outside +-4.0 is refused.
  int64_t wide[kCurveSamples];
  for (unsigned k = 0; k < kCurveSamples; ++k) wide[k] = k * 0x10000 / (kCurveSamples - 1);
  wide[100] = 5 << 16;
  buildCurve(payload, 8, wide);
  CHECK(!decodeCurve(payload, sizeof(payload)).ok);
}

// The hand-off (what PianoDpu's own callouts then make of the decoded words) ---------------------------------------------------------------
static void testHandoff()
{
  unsigned char payload[kMatrixPayloadLen] = {};
  // A Night Shift-like warm diagonal: R 0.85 (0xd999), G 0.92 (0xeb85), B 1.0 - the shape set_matrix carries, via the ICC matrix.
  put32(payload + 4 * 0, fixed16(0xd999));
  put32(payload + 4 * 5, fixed16(0xeb85));
  put32(payload + 4 * 10, fixed16(0x10000));
  const MatrixDecode d = decodeMatrix(payload, sizeof(payload));
  CHECK(d.ok);
  const Decoded s = decodeS3132(d.words);   // PianoDpuColorMatrix's own decoder sees the same matrix
  CHECK(s.ok && s.m.m[0][0] == int32_t((0xd999ll * 0x10000 + 0x8000) >> 16));   // 55705, 0.85 in Q16.16
  CHECK(s.m.m[1][1] == int32_t((0xeb85ll * 0x10000 + 0x8000) >> 16));           // 60293, 0.92 in Q16.16
  CHECK(s.m.m[2][2] == kOne);
  CHECK(s.m.m[0][1] == 0 && s.m.m[1][0] == 0 && s.m.m[2][1] == 0);
  // PianoDpu's State keeps it in the ICC slot (15) without touching the swap-path slots 0..14 or the gamma.
  State state;
  CHECK(state.setMatrix(kMatrixSlot, s.m));
  CHECK(state.functions() == 1u << kMatrixSlot);
}

int main()
{
  CHECK(kMatrixPayloadLen == 0x40 && kCurvePayloadLen == 0x290);
  CHECK(kMatrixScalars == 3 && kCurveScalars == 4);
  CHECK(gopblock::kGammaWords == 771 && gopblock::kGammaChannelWords == 257 && kCurveSamples == 163);
  CHECK(kMatrixSlot < 16);
  testGate();
  testFixed16();
  testMatrix();
  testCurve();
  testHandoff();
  std::printf("gop_color_block_host: %d checks, %d failures\n", checks, failures);
  return failures != 0;
}
