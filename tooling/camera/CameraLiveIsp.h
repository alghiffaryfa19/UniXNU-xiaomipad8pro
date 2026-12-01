// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdlib.h>
#include <stddef.h>
#include "CameraIspPolish.h"
#include "../../package/PianoCamera/PianoCameraABI.h"

enum {
  kPianoLiveBlack = 64, kPianoLiveWhite = 1023, kPianoLiveRange = kPianoLiveWhite - kPianoLiveBlack,
  kPianoFrontWidth = 3264, kPianoFrontHeight = 1836, kPianoFrontStride = 4080,
  kPianoRearWidth = 4080, kPianoRearHeight = 3072, kPianoRearStride = 5104,
  kPianoLiveGammaSteps = 4096
};

typedef struct {
  int16_t unit[3];
  int16_t xyzToReference[2][3][3];
  int16_t forward[2][3][3];
  float radiusX;  // Horizontal share of squared corner radius.
} PianoLiveCalibration;

// Camera2 static metadata, in RGB channel order and units of 1/128.
// The per-device calibration is diagonal and identical at both endpoints.
// OV32D40: media_camera.txt:6980-7021; S5KJN1: media_camera.txt:726-767.
static const PianoLiveCalibration pianoLiveFront = {
  {128, 128, 129},
  {{{125, -32, -7}, {-9, 114, 21}, {22, 11, 60}},
   {{203, -102, 26}, {-52, 170, 42}, {17, -6, 151}}},
  {{{88, 44, -8}, {15, 154, -41}, {-25, -29, 159}},
   {{83, 39, 1}, {24, 118, -14}, {-21, -11, 138}}},
  .76f
};
static const PianoLiveCalibration pianoLiveRear = {
  {125, 128, 132},
  {{{122, -21, -19}, {-24, 152, -1}, {-7, 50, 43}},
   {{177, -60, -27}, {-41, 171, 6}, {-6, 32, 91}}},
  {{{84, 7, 32}, {15, 107, 6}, {-2, -92, 200}},
   {{84, 7, 32}, {15, 107, 6}, {-2, -92, 200}}},
  .64f
};

typedef float PianoLiveVector __attribute__((ext_vector_type(4)));

typedef struct {
  uint8_t gamma[kPianoLiveGammaSteps + 1];
  float neutral[2][3];  // Raw sensor RGB, relative to green, at D65 and Standard A.
  float warm;          // Interpolation fraction in reciprocal kelvin (6504 K to 2856 K).
} PianoLiveColor;

typedef PianoIspPixel PianoLiveQuad;

static inline size_t pianoLiveScratchCount(uint32_t width)
{
  return 6 * pianoIspRowSamples(width);
}

static inline void pianoLiveColorInit(PianoLiveColor *color, const PianoLiveCalibration *cal)
{
  static const float xyz[2][3] = {{0.95047f, 1, 1.08883f}, {1.09850f, 1, 0.35585f}};
  color->warm = -1.f;
  for (int i = 0; i < 2; ++i) {
    float unitWhite[3];
    for (int ch = 0; ch < 3; ++ch) {
      const int16_t *row = cal->xyzToReference[i][ch];
      unitWhite[ch] = cal->unit[ch] * (row[0] * xyz[i][0] + row[1] * xyz[i][1] + row[2] * xyz[i][2]);
    }
    for (int ch = 0; ch < 3; ++ch) color->neutral[i][ch] = unitWhite[ch] / unitWhite[1];
  }
  for (int i = 0; i <= kPianoLiveGammaSteps; ++i) color->gamma[i] = pianoSrgb8((float)i / kPianoLiveGammaSteps);
}

static inline float pianoLiveMix(float cool, float warm, float fraction)
{
  return cool + (warm - cool) * fraction;
}

static inline void pianoLiveMatrix(const PianoLiveCalibration *cal, const PianoLiveColor *color, float warm,
                                   float digital, float neutral[3], PianoLiveVector columns[3])
{
  // Bradford D50->D65 followed by XYZ D65->linear sRGB.
  static const float toRgb[3][3] = {{3.1338561f, -1.6168667f, -0.4906146f},
                                    {-0.9787684f, 1.9161415f, 0.0334540f},
                                    {0.0719453f, -0.2289914f, 1.4052427f}};
  static const float d50[3] = {0.96422f, 1.f, 0.82521f};
  float forward[3][3];
  for (int i = 0; i < 3; ++i) {
    float sum = 0;
    for (int ch = 0; ch < 3; ++ch) {
      forward[i][ch] = pianoLiveMix(cal->forward[0][i][ch], cal->forward[1][i][ch], warm);
      sum += forward[i][ch];
    }
    // The Camera2 values are quantized to 1/128. Restore the exact D50 row sums.
    for (int ch = 0; ch < 3; ++ch) forward[i][ch] *= d50[i] / sum;
  }
  for (int ch = 0; ch < 3; ++ch) {
    neutral[ch] = pianoLiveMix(color->neutral[0][ch], color->neutral[1][ch], warm);
    // Undo the unit calibration for both the pixel and the estimated neutral.
    const float referenceNeutral = neutral[ch] * 128.f / cal->unit[ch];
    const float gain = (128.f / cal->unit[ch]) / referenceNeutral * digital / kPianoLiveRange;
    columns[ch] = (PianoLiveVector){0};
    for (int i = 0; i < 3; ++i)
      for (int j = 0; j < 3; ++j) columns[ch][i] += toRgb[i][j] * forward[j][ch] * gain;
  }
}

static inline int pianoLiveCode(const uint8_t *line, uint32_t x)
{
  const int v = (int)pianoRaw10(line, x) - kPianoLiveBlack;
  return v > 0 ? v : 0;
}

// R/B locations are opposite corners of the Bayer quad (x is bit 0, y is bit 1).
static inline unsigned pianoLiveRedSite(uint32_t bayer)
{
  static const uint8_t site[] = {0, 1, 2, 3};
  return site[bayer];
}

static inline float pianoLiveMeter(PianoLiveColor *color, const uint8_t *raw, uint32_t w, uint32_t h,
                                  uint32_t stride, unsigned redSite)
{
  const uint32_t dx = 2 * ((w + 191) / 192), dy = 2 * ((h + 143) / 144);
  const unsigned rx = redSite & 1, bx = rx ^ 1;
  const float dr = color->neutral[1][0] - color->neutral[0][0];
  const float db = color->neutral[1][2] - color->neutral[0][2];
  const float locus = 1.f / (dr * dr + db * db);
  uint32_t hist[kPianoLiveRange + 1] = {0};
  enum { illuminantBins = 17 };
  float weights[illuminantBins] = {0}, estimates[illuminantBins] = {0};
  uint32_t n = 0, candidates = 0;
  for (uint32_t y = 0; y < h; y += dy) {
    const uint8_t *top = raw + (size_t)y * stride, *bottom = top + stride;
    const uint8_t *rRow = redSite & 2 ? bottom : top, *bRow = redSite & 2 ? top : bottom;
    for (uint32_t x = 0; x < w; x += dx) {
      const int gr = pianoLiveCode(rRow, x + bx), gb = pianoLiveCode(bRow, x + rx);
      const int g = (gr + gb + 1) / 2;
      ++hist[g];
      ++n;
      if (g < 32 || g > kPianoLiveRange - 32 || abs(gr - gb) > g / 12 + 4) continue;
      const int r = pianoLiveCode(rRow, x + rx), b = pianoLiveCode(bRow, x + bx);
      if (r < 12 || b < 12 || r > kPianoLiveRange - 24 || b > kPianoLiveRange - 24) continue;
      const float rr = (float)r / g - color->neutral[0][0], bb = (float)b / g - color->neutral[0][2];
      const float t = fminf(1.f, fmaxf(0.f, (rr * dr + bb * db) * locus));
      const float er = rr - t * dr, eb = bb - t * db;
      const float confidence = 1.f - (er * er + eb * eb) / (0.09f * 0.09f);
      if (confidence > 0.f) {
        const unsigned bin = (unsigned)(t * (illuminantBins - 1) + 0.5f);
        ++candidates;
        weights[bin] += confidence;
        estimates[bin] += confidence * t;
      }
    }
  }
  // Follow the dominant cluster of near-neutral samples, with a temporal filter.
  // A colored or very dark scene can leave the previous illuminant in place.
  if (candidates * 32 >= n) {
    unsigned peak = 0;
    for (unsigned i = 1; i < illuminantBins; ++i)
      if (weights[i] > weights[peak]) peak = i;
    float weight = 0, estimate = 0;
    for (unsigned i = peak ? peak - 1 : 0; i < illuminantBins && i <= peak + 1; ++i) {
      weight += weights[i];
      estimate += estimates[i];
    }
    if (weight >= fmaxf(0.25f, (float)n / 64.f)) {
      const float measured = estimate / weight;
      color->warm = color->warm < 0.f ? measured : pianoLiveMix(color->warm, measured, 0.20f);
    }
  }
  const uint32_t target = n - n / 100;
  uint32_t accumulated = 0;
  for (unsigned g = 0; g <= kPianoLiveRange; ++g) {
    accumulated += hist[g];
    if (accumulated >= target) return fminf(4.f, fmaxf(1.f, 720.f / (g + 1)));
  }
  return 1.f;
}

// Load four complete RAW10 groups without touching the following row or padding.
static inline uint16x8x2_t pianoLiveUnpack(const uint8_t *raw)
{
  const uint8x16x2_t packed = {{vld1q_u8(raw), vld1q_u8(raw + 4)}};
  const uint8x16_t hi = vqtbl2q_u8(packed, (uint8x16_t){0, 2, 5, 7, 10, 12, 15, 29,
                                                        1, 3, 6, 8, 11, 13, 28, 30});
  const uint8x16_t low = vqtbl2q_u8(packed, (uint8x16_t){4, 4, 9, 9, 14, 14, 31, 31,
                                                         4, 4, 9, 9, 14, 14, 31, 31});
  const int8x16_t shifts = {0, -4, 0, -4, 0, -4, 0, -4, -2, -6, -2, -6, -2, -6, -2, -6};
  const uint8x16_t lo = vshlq_u8(low, shifts) & vdupq_n_u8(3);
  const uint16x8_t black = vdupq_n_u16(kPianoLiveBlack);
  return (uint16x8x2_t){{vqsubq_u16(vshll_n_u8(vget_low_u8(hi), 2) | vmovl_u8(vget_low_u8(lo)), black),
                         vqsubq_u16(vshll_high_n_u8(hi, 2) | vmovl_high_u8(lo), black)}};
}

static inline void pianoLiveDecode(PianoLiveQuad *dst, const uint8_t *raw, uint32_t width, uint32_t stride,
                                   unsigned redSite, int rn, int bn)
{
  const unsigned rx = redSite & 1, bx = rx ^ 1;
  const uint8_t *r = redSite & 2 ? raw + stride : raw, *b = redSite & 2 ? raw : raw + stride;
  // Average the two greens for luma; store white-balanced-relative chroma for phase alignment.
  uint32_t x = 0;
  for (; x + 16 <= width; x += 16) {
    const uint16x8x2_t rr = pianoLiveUnpack(r + (size_t)x * 5 / 4);
    const uint16x8x2_t bb = pianoLiveUnpack(b + (size_t)x * 5 / 4);
    const int16x8_t g = (int16x8_t)vrhaddq_u16(rr.val[bx], bb.val[rx]);
    const int16x8_t twice = vshlq_n_s16(g, 1);
    const int16x8x3_t quads = {{g, (int16x8_t)rr.val[rx] - vqrdmulhq_s16(twice, vdupq_n_s16(rn * 64)),
                                  (int16x8_t)bb.val[bx] - vqrdmulhq_s16(twice, vdupq_n_s16(bn * 64))}};
    vst3q_s16((int16_t *)(dst + x / 2 + 1), quads);
  }
  for (; x < width; x += 2) {
    const int g = (pianoLiveCode(r, x + bx) + pianoLiveCode(b, x + rx) + 1) / 2;
    dst[x / 2 + 1] = (PianoLiveQuad){g, pianoLiveCode(r, x + rx) - ((rn * g + 128) >> 8),
                                      pianoLiveCode(b, x + bx) - ((bn * g + 128) >> 8)};
  }
  pianoIspPadRow(dst, width / 2);
}

static inline uint8_t pianoLiveGamma(const PianoLiveColor *color, float linear)
{
  const float clipped = fminf(1.f, fmaxf(0.f, linear));
  return color->gamma[(unsigned)(clipped * kPianoLiveGammaSteps + 0.5f)];
}

// Phase-align R and B to the green-centered 2x2 samples before spatial denoise.
static inline void pianoLiveAlign(PianoLiveQuad *dst, uint32_t width, const PianoLiveQuad *center,
                                  const PianoLiveQuad *redRow, const PianoLiveQuad *blueRow, int redStep)
{
  for (uint32_t x = 1; x <= width; x += 8) {
    int16x8x3_t c = vld3q_s16((const int16_t *)(center + x));
    const int16x8x3_t left = vld3q_s16((const int16_t *)(center + x - redStep));
    const int16x8x3_t right = vld3q_s16((const int16_t *)(center + x + redStep));
    const int16x8x3_t r = vld3q_s16((const int16_t *)(redRow + x));
    const int16x8x3_t b = vld3q_s16((const int16_t *)(blueRow + x));
    const int16x8x3_t rd = vld3q_s16((const int16_t *)(redRow + x + redStep));
    const int16x8x3_t bd = vld3q_s16((const int16_t *)(blueRow + x - redStep));
    c.val[1] = vmlaq_n_s16(rd.val[1], c.val[1], 9) + 3 * (right.val[1] + r.val[1]);
    c.val[2] = vmlaq_n_s16(bd.val[2], c.val[2], 9) + 3 * (left.val[2] + b.val[2]);
    // Keep all four fractional bits through filtering and color conversion.
    c.val[0] = vshlq_n_s16(c.val[0], kPianoIspFractionBits);
    vst3q_s16((int16_t *)(dst + x), c);
  }
  pianoIspPadRow(dst, width);
}

static inline float32x4_t pianoLiveFloat(int16x4_t code)
{
  return vcvtq_n_f32_s32(vmovl_s16(code), kPianoIspFractionBits);
}

static inline int32x4_t pianoLiveGammaIndex(float32x4_t linear)
{
  return vcvtq_s32_f32(pianoIspSaturate(linear) * kPianoLiveGammaSteps + .5f);
}

static inline void pianoLiveStorePixel(uint8_t *out, const uint8_t *gamma, int r, int g, int b)
{
  const uint32_t pixel = (uint32_t)gamma[b] | (uint32_t)gamma[g] << 8 |
                         (uint32_t)gamma[r] << 16 | UINT32_C(0xff000000);
  memcpy(out, &pixel, sizeof pixel);
}

static inline void pianoLiveColorBlock(uint8_t *out, uint32_t count, int step, float32x4_t g,
                                       float32x4_t cr, float32x4_t cb, float32x4_t radius2,
                                       const float neutral[3], const float clipScale[3],
                                       const PianoLiveVector *matrix, const PianoLiveColor *color,
                                       const PianoIspPolish *polish)
{
  const float32x4_t r = cr + g * neutral[0], b = cb + g * neutral[2];
  float32x4_t rgb[3];
  for (int ch = 0; ch < 3; ++ch) rgb[ch] = matrix[0][ch] * r + matrix[1][ch] * g + matrix[2][ch] * b;
  const float32x4_t peak = vmaxq_f32(rgb[0], vmaxq_f32(rgb[1], rgb[2]));
  // Use the same first-sensor-clip neutralization and common shoulder as Phase 2.
  const float32x4_t weakest = vminq_f32(g * clipScale[1], vminq_f32(r * clipScale[0], b * clipScale[2]));
  const float32x4_t t = pianoIspSaturate((weakest - .94f) / .06f);
  const float32x4_t neutralize = t * t * (3.f - 2.f * t);
  const float32x4_t scale = pianoIspToneScale(peak, radius2, polish) * pianoIspShoulder(peak, .75f);
  const int32x4_t ri = pianoLiveGammaIndex((rgb[0] + (peak - rgb[0]) * neutralize) * scale);
  const int32x4_t gi = pianoLiveGammaIndex((rgb[1] + (peak - rgb[1]) * neutralize) * scale);
  const int32x4_t bi = pianoLiveGammaIndex((rgb[2] + (peak - rgb[2]) * neutralize) * scale);

  pianoLiveStorePixel(out, color->gamma, ri[0], gi[0], bi[0]);
  if (count > 1) pianoLiveStorePixel(out + step, color->gamma, ri[1], gi[1], bi[1]);
  if (count > 2) pianoLiveStorePixel(out + 2 * step, color->gamma, ri[2], gi[2], bi[2]);
  if (count > 3) pianoLiveStorePixel(out + 3 * step, color->gamma, ri[3], gi[3], bi[3]);
}

static inline void pianoLiveRow(uint8_t *out, uint32_t width, int rotate, const PianoLiveQuad *center,
                                const PianoLiveQuad *above, const PianoLiveQuad *below, const float neutral[3],
                                const float clipScale[3], const PianoLiveVector matrix[3],
                                const PianoLiveColor *color, const PianoIspPolish *polish, float radiusX, float radiusY)
{
  const float dx = 2.f / width;
  const int step = rotate ? -4 : 4;
  for (uint32_t x = 0; x < width; x += 8) {
    const int16x8x3_t c = pianoIspFilter(center + x + 1, above + x + 1, below + x + 1, polish);
    const float32x4_t u = ((float)x + (float32x4_t){.5f, 1.5f, 2.5f, 3.5f}) * dx - 1.f;
    uint8_t *pixel = out + (size_t)(rotate ? width - 1 - x : x) * 4;
    const uint32_t remaining = width - x;
    pianoLiveColorBlock(pixel, remaining < 4 ? remaining : 4, step, pianoLiveFloat(vget_low_s16(c.val[0])),
                        pianoLiveFloat(vget_low_s16(c.val[1])), pianoLiveFloat(vget_low_s16(c.val[2])),
                        u * u * radiusX + radiusY, neutral, clipScale, matrix, color, polish);
    if (remaining <= 4) break;
    const float32x4_t v = u + 4.f * dx;
    pianoLiveColorBlock(pixel + 4 * step, remaining < 8 ? remaining - 4 : 4, step, pianoLiveFloat(vget_high_s16(c.val[0])),
                        pianoLiveFloat(vget_high_s16(c.val[1])), pianoLiveFloat(vget_high_s16(c.val[2])),
                        v * v * radiusX + radiusY, neutral, clipScale, matrix, color, polish);
  }
}

typedef struct {
  const uint8_t *raw;
  uint8_t *dst;
  size_t pitch;
  uint32_t width, height, stride; // Width and height in output pixels.
  unsigned site;
  int rotate, rn, bn;
  const PianoLiveColor *color;
  float neutral[3], clipScale[3], radiusX;
  PianoLiveVector matrix[3];
  PianoIspPolish polish;
} PianoLiveRenderFrame;

// Meter once on the capture queue. The prepared parameters and gamma table
// stay read-only until all rows of this frame have been rendered.
static inline int pianoLivePrepare(PianoLiveRenderFrame *frame, const uint8_t *raw, size_t rawBytes,
                                   uint32_t width, uint32_t height, uint32_t stride, uint32_t bayer, int rotate,
                                   const PianoLiveCalibration *cal, PianoLiveColor *color, float analogGain,
                                   uint8_t *dst, size_t pitch)
{
  PianoIspLayout layout;
  if (!raw || !cal || !color || !dst || bayer > 3 || (height & 1) ||
      width > kPianoRearWidth || height > kPianoRearHeight ||
      !isfinite(analogGain) || analogGain < 0.f ||
      pianoIspLayout(width, height, stride, rawBytes, 1, &layout) ||
      pitch < (size_t)layout.width * 4 ||
      pitch > SIZE_MAX / layout.height) return 0;

  const unsigned site = pianoLiveRedSite(bayer);
  const float digital = pianoLiveMeter(color, raw, width, height, stride, site);
  *frame = (PianoLiveRenderFrame){.raw = raw, .dst = dst, .pitch = pitch,
      .width = layout.width, .height = layout.height, .stride = stride, .site = site, .rotate = rotate,
      .color = color, .radiusX = cal->radiusX, .polish = pianoIspPolish(analogGain, digital)};
  const float warm = fmaxf(0.f, color->warm);
  const float *neutral = frame->neutral;
  pianoLiveMatrix(cal, color, warm, digital, frame->neutral, frame->matrix);
  const float firstClip = kPianoLiveRange / fmaxf(neutral[1], fmaxf(neutral[0], neutral[2]));
  for (unsigned ch = 0; ch < 3; ++ch) frame->clipScale[ch] = 1.f / (firstClip * neutral[ch]);
  frame->rn = (int)(neutral[0] * 256.f + 0.5f);
  frame->bn = (int)(neutral[2] * 256.f + 0.5f);
  return 1;
}

// Render [first, end) in sensor row order using private scratch. Phase alignment
// and filtering each need one neighbor on either side, so prime the strip with
// its preceding RAW and aligned rows. Clamp only at the frame edges.
static inline void pianoLiveRenderRows(const PianoLiveRenderFrame *frame, PianoLiveQuad *scratch,
                                       uint32_t first, uint32_t end)
{
  const uint32_t w = frame->width, h = frame->height, stride = frame->stride;
  const unsigned site = frame->site;
  const int rn = frame->rn, bn = frame->bn, rotate = frame->rotate;
  const uint8_t *raw = frame->raw;
  uint8_t *dst = frame->dst;
  const size_t pitch = frame->pitch;
  const size_t rowSamples = pianoIspRowSamples(w);
  PianoLiveQuad *prev = scratch, *curr = prev + rowSamples, *next = curr + rowSamples;
  PianoLiveQuad *above = next + rowSamples, *center = above + rowSamples, *below = center + rowSamples;
  const uint32_t firstAligned = first ? first - 1 : 0;
  if (firstAligned) pianoLiveDecode(prev, raw + (size_t)(firstAligned - 1) * 2 * stride, w * 2, stride, site, rn, bn);
  pianoLiveDecode(curr, raw + (size_t)firstAligned * 2 * stride, w * 2, stride, site, rn, bn);
  for (uint32_t y = firstAligned; y < h && y <= end; ++y) {
    if (y + 1 < h) pianoLiveDecode(next, raw + (size_t)(y + 1) * 2 * stride, w * 2, stride, site, rn, bn);
    const PianoLiveQuad *top = y ? prev : curr, *bottom = y + 1 < h ? next : curr;
    // A lower/right site is interpolated toward samples above/left, and vice versa.
    pianoLiveAlign(below, w, curr, site & 2 ? top : bottom, site & 2 ? bottom : top, site & 1 ? -1 : 1);
    if (y > first) {
      const uint32_t row = y - 1;
      const float v = (2.f * row + 1.f) / h - 1.f;
      pianoLiveRow(dst + (rotate ? h - 1 - row : row) * pitch, w, rotate, center, row ? above : center, below,
                   frame->neutral, frame->clipScale, frame->matrix, frame->color, &frame->polish,
                   frame->radiusX, v * v * (1.f - frame->radiusX));
    }
    PianoLiveQuad *recycle = above;
    above = center;
    center = below;
    below = recycle;
    recycle = prev;
    prev = curr;
    curr = next;
    next = recycle;
  }
  if (end == h) {
    const float v = 1.f - 1.f / h;
    pianoLiveRow(dst + (rotate ? 0 : h - 1) * pitch, w, rotate, center, h > 1 ? above : center, center,
                 frame->neutral, frame->clipScale, frame->matrix, frame->color, &frame->polish,
                 frame->radiusX, v * v * (1.f - frame->radiusX));
  }
}

static inline int pianoLiveRender(const uint8_t *raw, size_t rawBytes, uint32_t width, uint32_t height, uint32_t stride,
                                  uint32_t bayer, int rotate, const PianoLiveCalibration *cal, PianoLiveColor *color,
                                  float analogGain, PianoLiveQuad *scratch, size_t scratchCount, uint8_t *dst, size_t pitch)
{
  PianoLiveRenderFrame frame;
  if (!scratch || scratchCount < pianoLiveScratchCount(width / 2) ||
      !pianoLivePrepare(&frame, raw, rawBytes, width, height, stride, bayer, rotate, cal, color, analogGain, dst, pitch)) return 0;
  pianoLiveRenderRows(&frame, scratch, 0, frame.height);
  return 1;
}
