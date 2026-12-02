// SPDX-License-Identifier: GPL-2.0-or-later
// NativeGopDisplay's ColorSync ICC block transport on 27.3, portable (tests/gop_color_block_host.cpp). No floating point: the
// kernel has none.
//
// The transport (docs/drivers/native-gop-display.md, facts from the extracted 27.3
// IOMobileFramebuffer framework; the provider answered the inherited Legacy stub 0xE00002C7 before this):
//   - set_block (slot 332, user client selector 78 / 0x4e), block command 0x33 = the ICC matrix: a 0x40-byte payload with
//     3 scalars (_IOMobileFramebufferSwapSetICCMatrix, `mov w1,#0x33; mov w3,#0x40; mov w5,#3`);
//   - block command 0x34 = the ICC TRC curve: a 0x290-byte payload with 4 scalars (_IOMobileFramebufferSwapSetICCCurve,
//     `mov w1,#0x34; mov w3,#0x290; mov w5,#4`), whose body branches on the first payload word over the TRC / gain-map
//     sub-types { 8, 9, 0xb, 0xc, 0xd, 0xe, 0xf };
//   - get_block (slot 333) reads a block back, get_block_size (slot 339) its size.
// The IOMFB::Space / IOMFB::Block enum names are absent from the ABI header, so which of the two unsigned arguments is the
// block command is needs-live-check; blockOf accepts the command in either (both are FACT per block, the other argument is
// then not 0x33 / 0x34 in any call the framework sends). A block id nowhere in either argument is an unknown command and
// gets the stub's kIOReturnUnsupported.
//
// Payloads (fixed point, ICC's own s15Fixed16 convention, 1.0 = 0x00010000; a negative word as two's complement or as
// sign-magnitude, whichever the PCC's decodeS3132 also accepts):
//   - the matrix is 16 s15Fixed16 words: a row-major 4x4 (or a 3x4 with padding), whose top-left 3x3 is the colour matrix.
//     It goes to PianoDpuColorMatrix (the 3x3 the family's swap_set_color_matrix carries) as nine S31.32 words, 1.0 =
//     1 << 32, in its own function slot (15) so it never overwrites a swap-path slot. The fourth column (offsets) has no
//     PCC equivalent: counted, logged, ignored.
//   - the curve is the sub-type word + 163 s15Fixed16 samples ((0x290 - 4) / 4): one TRC ramp. The 771-word IOMFBGammaTable
//     layout DpuPcc.h's fitGamma reads (3 channels of 1 header word + 256 entries) is built by linear interpolation over the
//     samples, the same ramp in all three channels, and handed to PianoDpuGammaTable exactly as set_gamma_table hands its
//     table: only piano-dpu-pcc=2 fits it, and only three scaled-copy ramps (a white point) become a PCC diagonal - a real
//     tone curve is refused there (the DPU's gamma block is not built; dpu.md §4.4).
// A payload that does not decode (a length, sub-type, range or monotonicity violation) is kIOReturnBadArgument: a wrong
// guess about the layout fails closed, never applied.
#pragma once
#include <stdint.h>

namespace gopblock {

constexpr uint32_t kIccMatrix = 0x33, kIccCurve = 0x34;
constexpr unsigned kMatrixPayloadLen = 0x40;    // 16 x s15Fixed16
constexpr unsigned kCurvePayloadLen = 0x290;    // the sub-type word + 163 x s15Fixed16
constexpr unsigned kMatrixScalars = 3, kCurveScalars = 4;
constexpr unsigned kMatrixSlot = 15;            // PianoDpuColorMatrix's own slot for the ICC matrix (< 16)
constexpr unsigned kGammaWords = 771;           // the 0xc0c-byte table: 3 x (1 header word + 256 entries)
constexpr unsigned kGammaEntries = 256, kGammaChannelWords = kGammaEntries + 1;

// The block command, whichever argument carries it (the space-vs-block split is needs-live-check); 0 = unknown.
inline uint32_t blockOf(uint32_t first, uint32_t second)
{
  if (first == kIccMatrix || first == kIccCurve) return first;
  if (second == kIccMatrix || second == kIccCurve) return second;
  return 0;
}

// The gate the three selectors share: what set_block / get_block / get_block_size answer before any decode or hand-off.
// `haveBuffer` is payload != nullptr (set_block, get_block) or size != nullptr (get_block_size, whose envelope=false skips
// the scalar and length check: it only names the block). Not ok and not badArgument: the caller answers
// kIOReturnUnsupported - piano-dpu-pcc=0 (the default, and fDpuNightShift forces it) is exactly the inherited stub, zero
// behaviour change.
struct Gate {
  bool ok = false, badArgument = false;
  uint32_t id = 0;
  unsigned slot = 0, size = 0;
};
inline Gate gate(uint32_t pcc, uint32_t first, uint32_t second, unsigned scalarCount, unsigned long payloadLen,
                 bool haveBuffer, bool envelope = true)
{
  Gate g;
  if (!pcc) return g;
  g.id = blockOf(first, second);
  if (!g.id) return g;
  g.slot = g.id == kIccMatrix ? 0 : 1;
  g.size = g.id == kIccMatrix ? kMatrixPayloadLen : kCurvePayloadLen;
  if (!envelope) {
    g.ok = haveBuffer;
    g.badArgument = !haveBuffer;
    return g;
  }
  const unsigned scalars = g.id == kIccMatrix ? kMatrixScalars : kCurveScalars;
  if (haveBuffer && scalarCount == scalars && payloadLen == g.size)
    g.ok = true;
  else
    g.badArgument = true;
  return g;
}

inline uint32_t le32(const unsigned char *p)
{
  return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24;
}

// An ICC s15Fixed16 word within +-4.0 (the PCC's range, kS3132Limit's own limit), the value in s15.16 counts.
constexpr int64_t kFixedLimit = 4 << 16;
struct Fixed16 {
  bool ok = false;
  int64_t value = 0;   // s15.16 counts, negative as read
};
inline Fixed16 decodeFixed16(uint32_t raw)
{
  Fixed16 f;
  uint32_t magnitude;
  bool negative = false;
  if (!(raw >> 31)) {
    if (raw > kFixedLimit)
      return f;   // a positive word above 4.0
    magnitude = raw;
  } else if (~raw + 1 <= kFixedLimit) {   // two's complement
    magnitude = ~raw + 1;
    negative = true;
  } else if ((raw & ~(1u << 31)) <= kFixedLimit) {   // sign-magnitude
    magnitude = raw & ~(1u << 31);
    negative = true;
  } else {
    return f;   // a negative word is outside +-4.0 either way
  }
  f.ok = true;
  f.value = negative ? -int64_t(magnitude) : int64_t(magnitude);
  return f;
}

// Which of the 4x4's words are the top-left 3x3, row-major [output][input] as the family's matrix is.
constexpr unsigned kMatrixSelect[9] = {0, 1, 2, 4, 5, 6, 8, 9, 10};

struct MatrixDecode {
  bool ok = false;
  const char *why = "";
  uint64_t words[9] = {};   // S31.32, 1.0 = 1 << 32, for PianoDpuColorMatrix
  unsigned offsets = 0;     // non-zero words of the fourth column (no PCC equivalent; logged, ignored)
};
inline MatrixDecode decodeMatrix(const unsigned char *payload, unsigned len)
{
  MatrixDecode d;
  if (len != kMatrixPayloadLen) {
    d.why = "the payload is not 0x40 bytes";
    return d;
  }
  Fixed16 fixed[16];
  for (unsigned k = 0; k < 16; ++k) {
    fixed[k] = decodeFixed16(le32(payload + 4 * k));
    if (!fixed[k].ok) {
      d.why = "a coefficient is outside +-4.0";
      return d;
    }
  }
  for (unsigned k = 0; k < 9; ++k) {
    const unsigned i = kMatrixSelect[k];
    d.words[k] = uint64_t(int64_t(fixed[i].value) << 16);   // s15.16 -> S31.32, exact
  }
  constexpr unsigned kOffsetWords[3] = {3, 7, 11};   // the fourth column's offsets (word 15 is the 4x4's homogeneous 1.0)
  for (const unsigned i : kOffsetWords)
    if (fixed[i].value) ++d.offsets;
  d.ok = true;
  d.why = "ok";
  return d;
}

// The TRC / gain-map sub-types the 27.3 framework's own curve dispatch branches on (the REA's fact A5).
constexpr uint32_t kCurveTypes[] = {8, 9, 0xb, 0xc, 0xd, 0xe, 0xf};
constexpr unsigned kCurveSamples = (kCurvePayloadLen - 4) / 4;   // 163

struct CurveDecode {
  bool ok = false;
  const char *why = "";
  uint32_t type = 0;
  uint32_t gamma[kGammaWords] = {};   // the 771-word IOMFBGammaTable, for PianoDpuGammaTable
  unsigned clamped = 0;               // negative samples clamped to 0
};
inline CurveDecode decodeCurve(const unsigned char *payload, unsigned len)
{
  CurveDecode d;
  if (len != kCurvePayloadLen) {
    d.why = "the payload is not 0x290 bytes";
    return d;
  }
  d.type = le32(payload);
  bool known = false;
  for (const uint32_t t : kCurveTypes) known |= d.type == t;
  if (!known) {
    d.why = "the first word is not one of the TRC sub-types 8 9 b c d e f";
    return d;
  }
  int64_t v[kCurveSamples];
  for (unsigned k = 0; k < kCurveSamples; ++k) {
    const Fixed16 f = decodeFixed16(le32(payload + 4 + 4 * k));
    if (!f.ok) {
      d.why = "a sample is outside +-4.0";
      return d;
    }
    v[k] = f.value < 0 ? (++d.clamped, 0) : f.value;
  }
  if (!v[kCurveSamples - 1]) {
    d.why = "the ramp ends at 0";
    return d;
  }
  for (unsigned k = 1; k < kCurveSamples; ++k)
    if (v[k] < v[k - 1]) {
      d.why = "the ramp is not monotonic";
      return d;
    }
  // The 256 entries of each channel by linear interpolation between the samples; the header word 0 (fitGamma reads only
  // the entries), and the same ramp in all three channels: one TRC ramp came in, the fit's scaled-copy rule decides.
  for (unsigned c = 0; c < 3; ++c) {
    d.gamma[c * kGammaChannelWords] = 0;
    for (unsigned i = 0; i < kGammaEntries; ++i) {
      const uint32_t step = i * (kCurveSamples - 1);
      const unsigned pos = step / (kGammaEntries - 1), rem = step % (kGammaEntries - 1);
      d.gamma[c * kGammaChannelWords + 1 + i] =
          pos + 1 >= kCurveSamples ? uint32_t(v[pos])
                                   : uint32_t(v[pos] + (v[pos + 1] - v[pos]) * rem / (kGammaEntries - 1));
    }
  }
  d.ok = true;
  d.why = "ok";
  return d;
}

}  // namespace gopblock
