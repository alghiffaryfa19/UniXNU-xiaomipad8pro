// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <arm_neon.h>
#include "../../package/PianoCamera/CameraIsp.h"

enum { kPianoIspFractionBits = 4, kPianoIspCodeScale = 1 << kPianoIspFractionBits };

typedef struct {
  int16_t green, redChroma, blueChroma;
} PianoIspPixel;

typedef struct {
  int luma, chroma, lumaLimit, chromaLimit, sharpen, coring;
  float shading, shadow;
} PianoIspPolish;

static inline float pianoIspAnalogGain(uint32_t gain, uint32_t unit)
{
  return unit ? fmaxf(1.f, (float)gain / unit) : 1.f;
}

static inline PianoIspPolish pianoIspPolish(float analog, float digital)
{
  if (analog == 0.f) return (PianoIspPolish){0};  // RAW color bars and reference renders.
  analog = fmaxf(1.f, analog);
  const float noise = fminf(1.f, (fmaxf(analog, digital) - 1.f) / 6.f);
  return (PianoIspPolish){
    .luma = (int)(28.f * noise + .5f), .chroma = (int)(48.f * noise + .5f),
    .lumaLimit = (int)((40.f + 88.f * noise) * kPianoIspCodeScale),
    .chromaLimit = (int)((56.f + 112.f * noise) * kPianoIspCodeScale),
    .sharpen = (int)(12.f - 10.f * noise + .5f), .coring = (int)((3.f + 9.f * noise) * kPianoIspCodeScale),
    .shading = .14f / (1.f + .30f * (analog - 1.f) + .60f * (digital - 1.f)),
    .shadow = .06f + .06f * noise,
  };
}

static inline size_t pianoIspRowSamples(uint32_t width)
{
  return (((size_t)width + 7) & ~(size_t)7) + 2;
}

static inline void pianoIspPadRow(PianoIspPixel *row, uint32_t width)
{
  row[0] = row[1];
  for (size_t i = (size_t)width + 1; i < pianoIspRowSamples(width); ++i) row[i] = row[width];
}

static inline int16x8_t pianoIspCrossMean(int16x8_t left, int16x8_t right, int16x8_t up, int16x8_t down)
{
  return vrhaddq_s16(vrhaddq_s16(left, right), vrhaddq_s16(up, down));
}

static inline int16x8_t pianoIspCrossDelta(int16x8_t c, int16x8_t l, int16x8_t r, int16x8_t u, int16x8_t d)
{
  return vmaxq_s16(vmaxq_s16(vabdq_s16(c, l), vabdq_s16(c, r)), vmaxq_s16(vabdq_s16(c, u), vabdq_s16(c, d)));
}

static inline int16x8_t pianoIspPositive(int16x8_t v)
{
  return vmaxq_s16(v, vdupq_n_s16(0));
}

// Weights are in units of 1/64. Linear samples have four fractional bits.
static inline int16x8_t pianoIspWeighted(int16x8_t delta, int16x8_t weight)
{
  return vqrdmulhq_s16(delta, vshlq_n_s16(weight, 9));
}

static inline int16x8_t pianoIspEdgeDistance(int16x8_t center, int16x8_t neighbor, uint16x8_t darken)
{
  const int16x8_t difference = vsubq_s16(neighbor, center);
  const int16x8_t distance = vbslq_s16(darken, vnegq_s16(difference), difference);
  return vbslq_s16(vcgtzq_s16(distance), distance, vdupq_n_s16(INT16_MAX));
}

static inline int16x8x3_t pianoIspFilter(const PianoIspPixel *center, const PianoIspPixel *above,
                                        const PianoIspPixel *below, const PianoIspPolish *t)
{
  const int16x8x3_t c = vld3q_s16((const int16_t *)center);
  const int16x8x3_t l = vld3q_s16((const int16_t *)(center - 1));
  const int16x8x3_t r = vld3q_s16((const int16_t *)(center + 1));
  const int16x8x3_t u = vld3q_s16((const int16_t *)above);
  const int16x8x3_t d = vld3q_s16((const int16_t *)below);
  const int16x8_t g = c.val[0];
  const int16x8_t shadow = pianoIspPositive(vsubq_s16(vdupq_n_s16(154), vshrq_n_s16(g, kPianoIspFractionBits)));
  const int16x8_t lumaSpan = pianoIspCrossDelta(g, l.val[0], r.val[0], u.val[0], d.val[0]);
  const int16x8_t lumaRoom = vqsubq_s16(vdupq_n_s16(t->lumaLimit), vqaddq_s16(lumaSpan, lumaSpan));
  const int16x8_t chromaSpan = vmaxq_s16(pianoIspCrossDelta(c.val[1], l.val[1], r.val[1], u.val[1], d.val[1]),
                                       pianoIspCrossDelta(c.val[2], l.val[2], r.val[2], u.val[2], d.val[2]));
  const int16x8_t chromaRoom = vqsubq_s16(vdupq_n_s16(t->chromaLimit), vqaddq_s16(chromaSpan, chromaSpan));
  const int16x8_t chromaWeight = vminq_s16(vminq_s16(shadow, vdupq_n_s16(t->chroma)),
      pianoIspPositive(vshrq_n_s16(vminq_s16(lumaRoom, chromaRoom), kPianoIspFractionBits)));
  const int16x8_t lumaWeight = vminq_s16(vminq_s16(shadow, vdupq_n_s16(t->luma)),
      pianoIspPositive(vshrq_n_s16(vqsubq_s16(lumaRoom, lumaSpan), kPianoIspFractionBits)));

  // Near-flat parts of a rising or falling edge can ring if adjacent samples
  // sharpen past each other. Bound each move by the midpoint in its direction.
  const int16x8_t detail = vsubq_s16(g, pianoIspCrossMean(l.val[0], r.val[0], u.val[0], d.val[0]));
  const uint16x8_t darken = vcltzq_s16(detail);
  const int16x8_t distance = vminq_s16(
      vminq_s16(pianoIspEdgeDistance(g, l.val[0], darken), pianoIspEdgeDistance(g, r.val[0], darken)),
      vminq_s16(pianoIspEdgeDistance(g, u.val[0], darken), pianoIspEdgeDistance(g, d.val[0], darken)));
  const int16x8_t midpoint = vbslq_s16(darken, vshrq_n_s16(distance, 1), vrshrq_n_s16(distance, 1));
  const int16x8_t edge = vminq_s16(vdupq_n_s16(32 * kPianoIspCodeScale),
      pianoIspPositive(vsubq_s16(vabsq_s16(detail), vdupq_n_s16(t->coring))));
  const int16x8_t sharpen = vminq_s16(midpoint, pianoIspWeighted(edge, vdupq_n_s16(t->sharpen)));
  const int16x8_t delta = vsubq_s16(vbslq_s16(darken, vnegq_s16(sharpen), sharpen),
                                   pianoIspWeighted(detail, lumaWeight));
  const int16x8_t low = vminq_s16(g, vminq_s16(vminq_s16(l.val[0], r.val[0]), vminq_s16(u.val[0], d.val[0])));
  const int16x8_t high = vmaxq_s16(g, vmaxq_s16(vmaxq_s16(l.val[0], r.val[0]), vmaxq_s16(u.val[0], d.val[0])));
  int16x8x3_t result = c;
  result.val[0] = vminq_s16(high, vmaxq_s16(low, vaddq_s16(g, delta)));
  for (int ch = 1; ch < 3; ++ch) {
    const int16x8_t average = pianoIspCrossMean(l.val[ch], r.val[ch], u.val[ch], d.val[ch]);
    result.val[ch] = vaddq_s16(c.val[ch], pianoIspWeighted(vsubq_s16(average, c.val[ch]), chromaWeight));
  }
  return result;
}

static inline float32x4_t pianoIspSaturate(float32x4_t v)
{
  return vminq_f32(vmaxq_f32(v, vdupq_n_f32(0.f)), vdupq_n_f32(1.f));
}

static inline float32x4_t pianoIspToneScale(float32x4_t peak, float32x4_t radius2, const PianoIspPolish *t)
{
  // The radial polynomial has a flat center and smooth onset toward the rim.
  // Fade it in above black and out before the shoulder. The shared RGB gain
  // preserves channel ratios and stays below the available highlight headroom.
  const float32x4_t rim = pianoIspSaturate((radius2 - .64f) / .36f);
  const float32x4_t headroom = pianoIspSaturate((.75f - peak) * 5.f);
  const float32x4_t signal = pianoIspSaturate((peak - .035f) * 12.f);
  const float32x4_t toe = pianoIspSaturate(1.f - 12.5f * peak);
  const float32x4_t toeSignal = pianoIspSaturate(60.f * (peak - .006f));
  return 1.f + t->shading * rim * rim * rim * headroom * signal + t->shadow * toe * toe * toeSignal;
}

static inline float32x4_t pianoIspShoulder(float32x4_t peak, float knee)
{
  const float32x4_t top = vmaxq_f32(peak, vdupq_n_f32(knee));
  const float room = 1.f - knee;
  const float32x4_t span = top - (knee - room);
  const float32x4_t denominator = top * span;
  float32x4_t reciprocal = vrecpeq_f32(denominator);
  reciprocal *= vrecpsq_f32(denominator, reciprocal);
  reciprocal *= vrecpsq_f32(denominator, reciprocal);
  return vbslq_f32(vcgtq_f32(peak, vdupq_n_f32(knee)), (span - room * room) * reciprocal, vdupq_n_f32(1.f));
}
