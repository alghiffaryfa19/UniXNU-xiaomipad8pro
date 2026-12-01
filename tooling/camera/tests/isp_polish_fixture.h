// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <assert.h>
#include <stdio.h>

enum { polishWidth = 256, polishHeight = 192, polishStride = polishWidth * 5 / 4 };
enum PolishScene { FlatField, WarmShadows, ChromaEdge, SoftEdge };
typedef uint8_t *(*PolishRender)(void *context, const uint8_t *raw, float analog);

static void polishPack(uint8_t *raw, uint32_t x, uint32_t y, unsigned code)
{
  uint8_t *group = raw + y * polishStride + x / 4 * 5;
  const unsigned shift = 2 * (x & 3);
  group[x & 3] = code >> 2;
  group[4] = (uint8_t)((group[4] & ~(3u << shift)) | ((code & 3) << shift));
}

static int polishNoise(uint32_t i, unsigned amplitude)
{
  i = (i ^ (i >> 16)) * UINT32_C(0x7feb352d);
  i = (i ^ (i >> 15)) * UINT32_C(0x846ca68b);
  return (int)((i ^ (i >> 16)) % (2 * amplitude + 1)) - (int)amplitude;
}

static void polishScene(uint8_t *raw, unsigned bayer, unsigned step, const float neutral[3],
                        float radiusX, enum PolishScene scene, int noisy)
{
  for (unsigned y = 0; y < polishHeight; ++y)
    for (unsigned x = 0; x < polishWidth; ++x) {
      const int ch = pianoBayerChannel(bayer, y, x);
      float signal;
      if (scene == FlatField) {
        const float u = (2.f * x + 1.f) / polishWidth - 1.f;
        const float v = (2.f * y + 1.f) / polishHeight - 1.f;
        // Synthetic cos^4 falloff, 11% attenuation at the corners.
        const float invCos2 = 1.f + .06f * (radiusX * u * u + (1.f - radiusX) * v * v);
        signal = 440.f * neutral[ch] / (invCos2 * invCos2);
      } else if (scene == WarmShadows) {
        const float gray = x < polishWidth / 2 ? 38.f : (x / (2 * step) & 1) ? 92.f : 34.f;
        signal = gray * neutral[ch];
        if (noisy) {
          // Independent sample noise plus a correlated color component over two output pixels.
          const unsigned block = x / (2 * step) + (y / (2 * step)) * polishWidth + 17000 * ch;
          signal += polishNoise(y * polishWidth + x + 235, ch == 1 ? 9 : 13) +
                    polishNoise(block + 161, ch == 1 ? 3 : 6);
        }
      } else if (scene == ChromaEdge) {
        const int side = x < polishWidth / 2 ? -1 : 1;
        signal = 96.f * neutral[ch] + (ch == 0 ? 65 * side : ch == 2 ? -35 * side : 0);
      } else {
        static const int ramp[] = {0, 0, 0, 10, 35, 145, 250, 278, 286, 286};
        int i = (int)(x / step) - polishWidth / (2 * (int)step) + 5;
        i = i < 0 ? 0 : i > 9 ? 9 : i;
        signal = (140.f + ramp[i]) * neutral[ch];
      }
      // A bright neutral strip fixes live metering and AWB independently of the test region.
      if (y < 24 && x >= 104 && x < 152) signal = 825.f * neutral[ch];
      polishPack(raw, x, y, 64 + (unsigned)lroundf(fminf(959.f, fmaxf(0.f, signal))));
    }
}

static const uint8_t *polishPixel(const uint8_t *rgb, unsigned step, unsigned x, unsigned y)
{
  return rgb + (y * (polishWidth / step) + x) * 3;
}

static double polishLuma(const uint8_t *p)
{
  return .2126 * p[0] + .7152 * p[1] + .0722 * p[2];
}

static double polishCornerGap(const uint8_t *rgb, unsigned step)
{
  const unsigned w = polishWidth / step, h = polishHeight / step;
  const double center = polishLuma(polishPixel(rgb, step, w / 2, h / 2));
  double gap = 0;
  for (unsigned y = 0; y < 4 / step; ++y)
    for (unsigned x = 0; x < 4 / step; ++x) {
      gap += center - polishLuma(polishPixel(rgb, step, x, y));
      gap += center - polishLuma(polishPixel(rgb, step, w - 1 - x, y));
      gap += center - polishLuma(polishPixel(rgb, step, x, h - 1 - y));
      gap += center - polishLuma(polishPixel(rgb, step, w - 1 - x, h - 1 - y));
    }
  return gap / (4 * (4 / step) * (4 / step));
}

static void polishCheck(const char *camera, void *context, PolishRender render, unsigned bayer,
                         unsigned step, const float neutral[3], float radiusX)
{
  uint8_t raw[polishStride * polishHeight] = {0};
  const unsigned cx = polishWidth / (2 * step), cy = polishHeight / (2 * step);

  polishScene(raw, bayer, step, neutral, radiusX, FlatField, 0);
  uint8_t *base = render(context, raw, 0.f), *active = render(context, raw, 1.f);
  uint8_t *high = render(context, raw, 12.f);
  const double gap = polishCornerGap(base, step), corrected = polishCornerGap(active, step);
  const double highGain = polishCornerGap(high, step);
  printf("  %s corner luma gap %.2f -> %.2f codes (gain 1x), %.2f at 12x\n", camera, gap, corrected, highGain);
  assert(gap > 6 && corrected >= 0 && corrected < .55 * gap && highGain > corrected && highGain <= gap);
  free(high);
  free(active);
  free(base);

  polishScene(raw, bayer, step, neutral, radiusX, WarmShadows, 0);
  uint8_t *clean[] = {render(context, raw, 0.f), render(context, raw, 8.f)};
  polishScene(raw, bayer, step, neutral, radiusX, WarmShadows, 1);
  uint8_t *noise[] = {render(context, raw, 0.f), render(context, raw, 8.f)};
  double luma[2] = {0}, chroma[2] = {0}, modulation[2] = {0};
  for (unsigned arm = 0; arm < 2; ++arm) {
    for (unsigned y = cy / 2; y < cy + cy / 2; ++y)
      for (unsigned x = cx / 4; x < cx * 3 / 4; ++x) {
        const uint8_t *p = polishPixel(noise[arm], step, x, y);
        const uint8_t *q = polishPixel(clean[arm], step, x, y);
        const double dy = polishLuma(p) - polishLuma(q);
        const int dr = (p[0] - p[1]) - (q[0] - q[1]);
        const int db = (p[2] - p[1]) - (q[2] - q[1]);
        luma[arm] += dy * dy;
        chroma[arm] += dr * dr + db * db;
      }
    for (unsigned x = cx + 16; x < 2 * cx - 16; ++x) {
      const uint8_t *p = polishPixel(clean[arm], step, x, cy);
      modulation[arm] += (x / 2 & 1 ? 1 : -1) * polishLuma(p);
    }
  }
  const double lumaDb = 10 * log10(luma[0] / luma[1]), chromaDb = 10 * log10(chroma[0] / chroma[1]);
  const double retention = 100 * modulation[1] / modulation[0];
  const double lift = polishLuma(polishPixel(clean[1], step, cx / 2, cy)) -
                      polishLuma(polishPixel(clean[0], step, cx / 2, cy));
  printf("  %s warm-shadow SNR %+.2f dB chroma, %+.2f dB luma; bar modulation %.1f%%; toe %+.2f codes\n",
         camera, chromaDb, lumaDb, retention, lift);
  assert(chromaDb > 1 && lumaDb > .2 && retention > 95 && retention < 105 && lift > .2 && lift < 4);
  for (unsigned arm = 0; arm < 2; ++arm) {
    free(noise[arm]);
    free(clean[arm]);
  }

  polishScene(raw, bayer, step, neutral, radiusX, ChromaEdge, 0);
  base = render(context, raw, 0.f);
  active = render(context, raw, 8.f);
  double edge[2];
  for (unsigned arm = 0; arm < 2; ++arm) {
    const uint8_t *rgb = arm ? active : base;
    const uint8_t *p = polishPixel(rgb, step, cx - 2, cy), *q = polishPixel(rgb, step, cx + 1, cy);
    edge[arm] = (q[0] - q[2]) - (p[0] - p[2]);
  }
  printf("  %s constant-green chroma edge contrast %.1f%% of baseline\n", camera, 100 * edge[1] / edge[0]);
  assert(edge[0] > 30 && edge[1] > .95 * edge[0]);
  free(active);
  free(base);

  polishScene(raw, bayer, step, neutral, radiusX, SoftEdge, 0);
  base = render(context, raw, 0.f);
  active = render(context, raw, 1.f);
  const double before = polishLuma(polishPixel(base, step, cx + 1, cy)) -
                        polishLuma(polishPixel(base, step, cx - 1, cy));
  const double after = polishLuma(polishPixel(active, step, cx + 1, cy)) -
                       polishLuma(polishPixel(active, step, cx - 1, cy));
  double last = polishLuma(polishPixel(active, step, cx - 12, cy));
  const double max = polishLuma(polishPixel(active, step, cx + 12, cy));
  for (unsigned x = cx - 11; x <= cx + 12; ++x) {
    const double value = polishLuma(polishPixel(active, step, x, cy));
    assert(value >= last - 1.5 && value <= max + 1.5);
    last = value;
  }
  printf("  %s soft-edge luma slope %.2f -> %.2f codes across two pixels\n", camera, before, after);
  assert(before > 15 && after >= before && after < 1.15 * before);
  free(active);
  free(base);
}
