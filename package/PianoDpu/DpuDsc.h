// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu, the panel's DSC picture parameter set: pack the 128 PPS bytes the NT36532 decoder expects from the
// panel's committed configuration (data/panel/nt36532-dsc.tbl, tooling/panel/panel-tables.py's PanelTables.h).
// Our own implementation of the VESA DSC 1.1/1.2 specification: the PPS field list of its Table 4.1 and the
// rate-control parameter computation of its Annex A. Only the field semantics are the spec's; the arithmetic
// below is ours (portable, host-tested; the result must equal the table's packed128 exactly, and its fields must
// describe what the DPU's own DSC encoders are programmed with). The wake replay sends the result once, after
// display-on, as a DSI long packet of data type 0x0A (MIPI DSI PPS) on both bonded links (DpuPanel.h).
#pragma once
#include <stdint.h>
#include "PanelTables.h"

namespace pianodpu {
namespace dsc {

constexpr unsigned kPpsBytes = 128;
constexpr unsigned kBufRanges = 15, kGroupPixels = 3;   // the spec's 15 RC ranges, 3 pixels a group
constexpr unsigned kDecrementMax = 4095;                // the spec's scale-decrement "disabled" value
constexpr unsigned kFragmentBits = 11;                  // BPG offsets carry 11 fractional bits in the PPS
constexpr unsigned kRangeBpgMask = 0x3f;                // 6-bit two's complement

struct Pps {
  uint8_t b[kPpsBytes] = {};
};

inline uint16_t divRoundUp(unsigned a, unsigned b) { return uint16_t((a + b - 1) / b); }

// The derived values, as the spec's computation produces them.
struct Derived {
  uint16_t chunkSize;                // bytes a slice chunk: ceil(sliceWidth * bpp / 8)
  unsigned groupsPerLine;
  unsigned extraMuxBits;
  uint16_t initialScaleValue;
  uint16_t scaleDecrementInterval;
  uint16_t finalOffset;
  uint16_t nflBpgOffset;             // first-line BPG offset, 11 fractional bits
  uint16_t sliceBpgOffset;           // slice BPG offset, 11 fractional bits
  uint16_t scaleIncrementInterval;
  uint16_t initialDecDelay;
};

// A BPG offset in the PPS's 11-fractional-bit encoding: ceil(value * 2^11 / count).
inline uint16_t bpg11(unsigned value, unsigned count) { return uint16_t(((value << kFragmentBits) + count - 1) / count); }

inline Derived derive()
{
  using namespace paneltables;
  Derived d;
  d.chunkSize = divRoundUp(kDscSliceWidth * kDscBpp16, 8 * 16);
  d.groupsPerLine = divRoundUp(kDscSliceWidth, kGroupPixels);
  // The spare bits the slice multiplexer pads (RGB: three substream mux words and the per-component
  // bits the spec's formula adds), then the largest value divisible by the mux word size.
  unsigned extra = 3u * (kDscMuxWordSize + (4u * kDscBpc + 4) - 2);
  const unsigned sliceBits = 8u * d.chunkSize * kDscSliceHeight;
  while (extra > 0 && (sliceBits - extra) % kDscMuxWordSize) --extra;
  d.extraMuxBits = extra;
  // The rate control starts at the spec's initial scale (rcModel/(rcModel-initialOffset)) and shrinks
  // back to 1 after groupsPerLine groups; it never starts below scale 8 + groupsPerLine.
  d.initialScaleValue = uint16_t(8u * kDscRcModelSize / (kDscRcModelSize - kDscInitialOffset));
  if (d.groupsPerLine < d.initialScaleValue - 8u) d.initialScaleValue = uint16_t(d.groupsPerLine + 8u);
  d.scaleDecrementInterval =
      d.initialScaleValue > 8u ? uint16_t(d.groupsPerLine / (d.initialScaleValue - 8u)) : uint16_t(kDecrementMax);
  d.finalOffset = uint16_t(kDscRcModelSize - (kDscInitialXmitDelay * kDscBpp16 + 8) / 16 + d.extraMuxBits);
  d.nflBpgOffset = bpg11(kDscFirstLineBpgOffset, kDscSliceHeight - 1u);
  const unsigned groupsTotal = d.groupsPerLine * kDscSliceHeight;
  d.sliceBpgOffset = bpg11(kDscRcModelSize - kDscInitialOffset + d.extraMuxBits, groupsTotal);
  const unsigned finalScale = kDscRcModelSize * 8u / (kDscRcModelSize - d.finalOffset);
  d.scaleIncrementInterval = finalScale > 9u
      ? uint16_t(d.finalOffset * (1u << kFragmentBits) / ((d.nflBpgOffset + d.sliceBpgOffset) * (finalScale - 9u)))
      : 0;   // integer division: reproduces the committed packed128 word for word
  const unsigned rbsMin = kDscRcModelSize - kDscInitialOffset +
                          divRoundUp(kDscInitialXmitDelay * kDscBpp16, 16) +
                          d.groupsPerLine * kDscFirstLineBpgOffset;
  const unsigned hrdDelay = divRoundUp(rbsMin * 16, kDscBpp16);
  d.initialDecDelay = uint16_t(hrdDelay - kDscInitialXmitDelay);
  return d;
}

// The PPS layout (the spec's Table 4.1): version, configuration flags, picture and slice geometry, chunk size,
// the rate-control words, the flatness and quantization limits, the 14 buffer thresholds and the 15 range
// parameter words (min QP [15:11], max QP [10:6], BPG offset [5:0]); multi-byte fields big-endian.
inline Pps pack()
{
  using namespace paneltables;
  const Derived d = derive();
  Pps p;
  uint8_t *const b = p.b;
  b[0] = uint8_t(kDscVersionMinor | kDscVersionMajor << 4);
  b[3] = uint8_t(kDscLineBufDepth | kDscBpc << 4);
  b[4] = uint8_t((kDscBpp16 >> 8 & 0x3) | kDscVbr << 2 | kDscSimple422 << 3 | kDscConvertRgb << 4 |
                 kDscBlockPred << 5);
  b[5] = uint8_t(kDscBpp16 & 0xff);
  b[6] = uint8_t(kDscPictureHeight >> 8), b[7] = uint8_t(kDscPictureHeight & 0xff);
  b[8] = uint8_t(kDscPictureWidth >> 8), b[9] = uint8_t(kDscPictureWidth & 0xff);
  b[10] = uint8_t(kDscSliceHeight >> 8), b[11] = uint8_t(kDscSliceHeight & 0xff);
  b[12] = uint8_t(kDscSliceWidth >> 8), b[13] = uint8_t(kDscSliceWidth & 0xff);
  b[14] = uint8_t(d.chunkSize >> 8), b[15] = uint8_t(d.chunkSize & 0xff);
  b[16] = uint8_t(kDscInitialXmitDelay >> 8 & 0x3), b[17] = uint8_t(kDscInitialXmitDelay & 0xff);
  b[18] = uint8_t(d.initialDecDelay >> 8), b[19] = uint8_t(d.initialDecDelay & 0xff);
  b[21] = uint8_t(d.initialScaleValue);
  b[22] = uint8_t(d.scaleIncrementInterval >> 8), b[23] = uint8_t(d.scaleIncrementInterval & 0xff);
  b[24] = uint8_t(d.scaleDecrementInterval >> 8 & 0xf), b[25] = uint8_t(d.scaleDecrementInterval & 0xff);
  b[27] = kDscFirstLineBpgOffset;
  b[28] = uint8_t(d.nflBpgOffset >> 8), b[29] = uint8_t(d.nflBpgOffset & 0xff);
  b[30] = uint8_t(d.sliceBpgOffset >> 8), b[31] = uint8_t(d.sliceBpgOffset & 0xff);
  b[32] = uint8_t(kDscInitialOffset >> 8), b[33] = uint8_t(kDscInitialOffset & 0xff);
  b[34] = uint8_t(d.finalOffset >> 8), b[35] = uint8_t(d.finalOffset & 0xff);
  b[36] = kDscFlatnessMinQp, b[37] = kDscFlatnessMaxQp;
  b[38] = uint8_t(kDscRcModelSize >> 8), b[39] = uint8_t(kDscRcModelSize & 0xff);
  b[40] = kDscEdgeFactor;
  b[41] = kDscQuantIncr0, b[42] = kDscQuantIncr1;
  b[43] = uint8_t(kDscTgtOffsetLow | kDscTgtOffsetHigh << 4);
  for (unsigned i = 0; i < kBufRanges - 1; ++i) b[44 + i] = kDscBufThresh[i];
  for (unsigned i = 0; i < kBufRanges; ++i) {
    const uint16_t v = uint16_t(unsigned(kDscRangeMinQp[i]) << 11 | unsigned(kDscRangeMaxQp[i]) << 6 |
                                (unsigned(kDscRangeBpgOffset[i]) & kRangeBpgMask));
    b[58 + 2 * i] = uint8_t(v >> 8), b[59 + 2 * i] = uint8_t(v & 0xff);
  }
  return p;
}

}  // namespace dsc
}  // namespace pianodpu
