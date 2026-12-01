// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdio.h>
#include <stdlib.h>
#include "CameraIspPolish.h"

enum { kPianoStillGammaSteps = 16384 };

// Reflect the two border samples without changing Bayer parity, including two-row frames.
static inline uint32_t pianoStillMirror(int64_t index, uint32_t limit)
{
  if (index < 0) index = -index;
  if (index >= limit) index = 2 * (int64_t)(limit - 1) - index;
  return (uint32_t)(index < 0 ? -index : index);
}

static inline void pianoStillDecodeRow(uint16_t *row, const uint8_t *raw, uint32_t width, uint32_t black)
{
  for (size_t x = 0; x < width; ++x) {
    const uint32_t code = pianoRaw10(raw, (uint32_t)x);
    row[x + 2] = code > black ? (uint16_t)(code - black) : 0;
  }
  row[0] = row[4];
  row[1] = row[3];
  for (size_t x = (size_t)width + 2; x < pianoIspRowSamples(width) + 2; ++x)
    row[x] = row[width - (x & 1)];
}

// Malvar, He and Cutler, ICASSP 2004, Fig. 2. All taps are scaled by 16.
// Retain the measured sample at each photosite and apply the correction only to missing channels.
static inline void pianoStillDemosaicRow(PianoIspPixel *row, uint16_t *const rows[5], uint32_t width,
                                         uint32_t bayer, uint32_t y, int maxCode)
{
  const int first = pianoBayerChannel(bayer, y, 0);
  const int rowColor = first == 1 ? pianoBayerChannel(bayer, y, 1) : first;
  const uint16x8_t even = {UINT16_MAX, 0, UINT16_MAX, 0, UINT16_MAX, 0, UINT16_MAX, 0};
  const uint16x8_t measured = first == 1 ? vmvnq_u16(even) : even;
  const int16x8_t zero = vdupq_n_s16(0), white = vdupq_n_s16(maxCode);
  for (size_t x = 2; x < (size_t)width + 2; x += 8) {
    const int16x8_t c = (int16x8_t)vld1q_u16(rows[2] + x);
    const int16x8_t h = (int16x8_t)(vld1q_u16(rows[2] + x - 1) + vld1q_u16(rows[2] + x + 1));
    const int16x8_t v = (int16x8_t)(vld1q_u16(rows[1] + x) + vld1q_u16(rows[3] + x));
    const int16x8_t hh = (int16x8_t)(vld1q_u16(rows[2] + x - 2) + vld1q_u16(rows[2] + x + 2));
    const int16x8_t vv = (int16x8_t)(vld1q_u16(rows[0] + x) + vld1q_u16(rows[4] + x));
    const int16x8_t d = (int16x8_t)(vld1q_u16(rows[1] + x - 1) + vld1q_u16(rows[1] + x + 1) +
                                   vld1q_u16(rows[3] + x - 1) + vld1q_u16(rows[3] + x + 1));
    int16x8_t code[3];
    const int16x8_t sample = vshlq_n_s16(c, kPianoIspFractionBits);
    code[1] = vbslq_s16(measured, 8 * c + 4 * (h + v) - 2 * (hh + vv), sample);
    code[rowColor] = vbslq_s16(measured, sample, 10 * c + 8 * h - 2 * (d + hh) + vv);
    code[2 - rowColor] = vbslq_s16(measured, 12 * c + 4 * d - 3 * (hh + vv), 10 * c + 8 * v - 2 * (d + vv) + hh);
    for (int ch = 0; ch < 3; ++ch) code[ch] = vminq_s16(white, vmaxq_s16(zero, code[ch]));
    const int16x8x3_t pixels = {{code[1], code[0] - code[1], code[2] - code[1]}};
    vst3q_s16((int16_t *)(row + x - 1), pixels);
  }
  pianoIspPadRow(row, width);
}

static inline void pianoStillColorBlock(uint8_t *out, int16x4_t originalGreen,
                                        int16x4_t green, int16x4_t redChroma, int16x4_t blueChroma,
                                        float32x4_t radius2, const float gain[3], float clipScale,
                                        const PianoIspPolish *polish, const uint8_t *gamma)
{
  const float32x4_t delta = vcvtq_f32_s32(vsubl_s16(green, originalGreen)) * gain[1];
  float32x4_t r = vcvtq_f32_s32(vaddl_s16(originalGreen, redChroma)) * gain[0] + delta;
  float32x4_t g = vcvtq_f32_s32(vmovl_s16(green)) * gain[1];
  float32x4_t b = vcvtq_f32_s32(vaddl_s16(originalGreen, blueChroma)) * gain[2] + delta;
  if (clipScale > 0.f) {
    // Roll toward white at the first sensor clip or when digital gain brings
    // all three channels to display white, whichever comes first.
    const float32x4_t peak = vmaxq_f32(r, vmaxq_f32(g, b));
    const float32x4_t weakest = vminq_f32(r, vminq_f32(g, b));
    const float32x4_t t = pianoIspSaturate((weakest * clipScale - .94f) / .06f);
    const float32x4_t neutralize = t * t * (3.f - 2.f * t);
    const float32x4_t scale = pianoIspToneScale(peak, radius2, polish) * pianoIspShoulder(peak, .97f);
    r = (r + (peak - r) * neutralize) * scale;
    g = (g + (peak - g) * neutralize) * scale;
    b = (b + (peak - b) * neutralize) * scale;
  }
  const int32x4_t ri = vcvtq_s32_f32(pianoIspSaturate(r) * kPianoStillGammaSteps + .5f);
  const int32x4_t gi = vcvtq_s32_f32(pianoIspSaturate(g) * kPianoStillGammaSteps + .5f);
  const int32x4_t bi = vcvtq_s32_f32(pianoIspSaturate(b) * kPianoStillGammaSteps + .5f);
  for (uint32_t i = 0; i < 4; ++i) {
    out[i * 3] = gamma[ri[i]];
    out[i * 3 + 1] = gamma[gi[i]];
    out[i * 3 + 2] = gamma[bi[i]];
  }
}

static inline void pianoStillOutputRow(uint8_t *out, uint32_t width, const PianoIspPixel *center,
                                       const PianoIspPixel *above, const PianoIspPixel *below,
                                       const float gain[3], float clipScale, const uint8_t *gamma,
                                       const PianoIspPolish *polish, float radiusX, float radiusY)
{
  const float dx = 2.f / width;
  for (uint32_t x = 0; x < width; x += 8) {
    const int16x8x3_t original = vld3q_s16((const int16_t *)(center + x + 1));
    const int16x8x3_t c = pianoIspFilter(center + x + 1, above + x + 1, below + x + 1, polish);
    const float32x4_t u = ((float)x + (float32x4_t){.5f, 1.5f, 2.5f, 3.5f}) * dx - 1.f;
    pianoStillColorBlock(out + (size_t)x * 3, vget_low_s16(original.val[0]),
                         vget_low_s16(c.val[0]), vget_low_s16(c.val[1]), vget_low_s16(c.val[2]),
                         u * u * radiusX + radiusY, gain, clipScale, polish, gamma);
    if (width - x == 4) break;
    const float32x4_t v = u + 4.f * dx;
    pianoStillColorBlock(out + ((size_t)x + 4) * 3, vget_high_s16(original.val[0]),
                         vget_high_s16(c.val[0]), vget_high_s16(c.val[1]), vget_high_s16(c.val[2]),
                         v * v * radiusX + radiusY, gain, clipScale, polish, gamma);
  }
}

// Stream the full-sized image from five RAW rows and three demosaiced rows.
// Reuse Phase 1 metering and white balance. The caller checks the final close/flush.
static inline int pianoStillWritePpm(FILE *file, const uint8_t *raw, size_t rawBytes, uint32_t width,
                                     uint32_t height, uint32_t stride, uint32_t bayer, uint32_t black,
                                     const PianoIspStats *stats, float analogGain)
{
  PianoIspLayout layout;
  if (!file || !raw || !stats || bayer > 3 || black >= 1023 ||
      pianoIspLayout(width, height, stride, rawBytes, 1, &layout) ||
      !isfinite(analogGain) || analogGain < 0.f ||
      !(stats->digital >= 1.f && stats->digital <= 16.f)) return -1;
  for (int ch = 0; ch < 3; ++ch)
    if (!(stats->gain[ch] >= 0.25f && stats->gain[ch] <= 4.f)) return -1;

  const size_t colorSamples = pianoIspRowSamples(width), rawSamples = colorSamples + 2;
  const size_t rgbBytes = (size_t)width * 3;
  uint16_t *storage = (uint16_t *)malloc(5 * rawSamples * sizeof(*storage) +
                                       3 * colorSamples * sizeof(PianoIspPixel) + rgbBytes);
  if (!storage) return -1;
  PianoIspPixel *above = (PianoIspPixel *)(storage + 5 * rawSamples);
  PianoIspPixel *center = above + colorSamples, *below = center + colorSamples;
  uint8_t *rgb = (uint8_t *)(below + colorSamples);
  uint8_t gamma[kPianoStillGammaSteps + 1];
  for (int i = 0; i <= kPianoStillGammaSteps; ++i) gamma[i] = pianoSrgb8((float)i / kPianoStillGammaSteps);
  const int maxCode = (int)(1023 - black) * kPianoIspCodeScale;
  const float gain[3] = {stats->gain[0] * stats->digital / maxCode, stats->gain[1] * stats->digital / maxCode,
                         stats->gain[2] * stats->digital / maxCode};
  const float weakestClip = fminf(stats->gain[0], fminf(stats->gain[1], stats->gain[2])) * stats->digital;
  const float clipScale = analogGain > 0.f ? 1.f / fminf(1.f, weakestClip) : 0.f;
  const PianoIspPolish polish = pianoIspPolish(analogGain, stats->digital);
  const float radiusX = ((float)width * width) / ((float)width * width + (float)height * height);

  uint16_t *rows[5];
  for (int i = 0; i < 5; ++i) rows[i] = storage + (size_t)i * rawSamples;
  for (int i = 0; i < 4; ++i)
    pianoStillDecodeRow(rows[i], raw + (size_t)pianoStillMirror(i - 2, height) * stride, width, black);

  int error = fprintf(file, "P6\n%u %u\n255\n", width, height) < 0;
  for (uint32_t y = 0; !error && y < height; ++y) {
    pianoStillDecodeRow(rows[4], raw + (size_t)pianoStillMirror((int64_t)y + 2, height) * stride, width, black);
    pianoStillDemosaicRow(below, rows, width, bayer, y, maxCode);
    if (y) {
      const float v = (2.f * y - 1.f) / height - 1.f;
      pianoStillOutputRow(rgb, width, center, y > 1 ? above : center, below, gain, clipScale,
                          gamma, &polish, radiusX, v * v * (1.f - radiusX));
      error = fwrite(rgb, 1, rgbBytes, file) != rgbBytes;
    }

    PianoIspPixel *oldColor = above;
    above = center;
    center = below;
    below = oldColor;
    uint16_t *oldRaw = rows[0];
    memmove(rows, rows + 1, 4 * sizeof(*rows));
    rows[4] = oldRaw;
  }
  if (!error) {
    const float v = 1.f - 1.f / height;
    pianoStillOutputRow(rgb, width, center, above, center, gain, clipScale,
                        gamma, &polish, radiusX, v * v * (1.f - radiusX));
    error = fwrite(rgb, 1, rgbBytes, file) != rgbBytes;
  }
  free(storage);
  return error ? -1 : 0;
}
