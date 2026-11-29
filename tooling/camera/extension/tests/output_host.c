// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
#include "../CameraOutput.h"
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

// An independent reference checks all active bytes, including different colors
// inside a 2x2 chroma block, unequal row pitches, padding and allocation canaries.
static void nv12(void)
{
  enum { w = 640, h = 480, ss = w * 4 + 28, yr = w + 64, cr = w + 128 };
  uint8_t *src = malloc(ss * h), *ys = malloc(yr * h + 32), *uv = malloc(cr * h / 2 + 32);
  assert(src && ys && uv);
  for (unsigned frame = 0; frame < 6; ++frame) {
    memset(ys, 0xa5, yr * h + 32); memset(uv, 0xa5, cr * h / 2 + 32);
    for (unsigned y = 0; y < h; ++y) for (unsigned x = 0; x < w; ++x) {
      uint8_t *p = src + y * ss + x * 4;
      p[0] = (uint8_t)(x + frame * 17); p[1] = (uint8_t)(y + frame * 31);
      p[2] = (uint8_t)(x ^ y ^ frame); p[3] = 255;
    }
    assert(pianoOutputBGRAto420v(src, w, h, ss, ys, yr, uv, cr));
    for (unsigned y = 0; y < h; ++y) {
      for (unsigned x = 0; x < w; ++x) {
        const uint8_t *p = src + y * ss + x * 4;
        double l = .2126 * p[2] + .7152 * p[1] + .0722 * p[0];
        assert(abs(ys[y * yr + x] - (int)lround(16 + 219 * l / 255)) <= 1);
        if (!(x & 1) && !(y & 1)) {
          double sumU = 0, sumV = 0;
          for (unsigned dy = 0; dy < 2; ++dy) for (unsigned dx = 0; dx < 2; ++dx) {
            const uint8_t *q = src + (y + dy) * ss + (x + dx) * 4;
            double ql = .2126 * q[2] + .7152 * q[1] + .0722 * q[0];
            sumU += 128 + (q[0] - ql) * 224 / (510 * (1 - .0722));
            sumV += 128 + (q[2] - ql) * 224 / (510 * (1 - .2126));
          }
          assert(abs(uv[(y / 2) * cr + x] - (int)lround(sumU / 4)) <= 1);
          assert(abs(uv[(y / 2) * cr + x + 1] - (int)lround(sumV / 4)) <= 1);
        }
      }
      for (size_t x = w; x < yr; ++x) assert(ys[y * yr + x] == 0xa5);
      if (!(y & 1)) for (size_t x = w; x < cr; ++x) assert(uv[(y / 2) * cr + x] == 0xa5);
    }
    for (unsigned x = 0; x < 32; ++x) assert(ys[yr * h + x] == 0xa5 && uv[cr * h / 2 + x] == 0xa5);
  }
  assert(!pianoOutputBGRAto420v(src, w - 1, h, ss, ys, yr, uv, cr));
  assert(!pianoOutputBGRAto420v(src, w, h - 1, ss, ys, yr, uv, cr));
  assert(!pianoOutputBGRAto420v(src, w, h, w * 4 - 1, ys, yr, uv, cr));
  assert(!pianoOutputBGRAto420v(src, w, h, ss, ys, w - 1, uv, cr));
  assert(!pianoOutputBGRAto420v(src, w, h, ss, ys, yr, uv, w - 1));
  assert(!pianoOutputBGRAto420v(src, w, h, SIZE_MAX, ys, yr, uv, cr));
  free(src); free(ys); free(uv);

  // An unaligned 2x2 block with odd pitches and no padding after the final row.
  const uint8_t block[] = {0xa5, 0, 0, 0, 1, 255, 255, 255, 2, 0xa5, 0, 0, 0, 3, 255, 255, 255, 4};
  uint8_t yCodes[] = {0xa5, 0, 0, 0xa5, 0, 0}, uvCodes[] = {0xa5, 0, 0};
  assert(pianoOutputBGRAto420v(block + 1, 2, 2, 9, yCodes + 1, 3, uvCodes + 1, 3));
  const uint8_t expectedY[] = {0xa5, 16, 235, 0xa5, 16, 235}, expectedUV[] = {0xa5, 128, 128};
  assert(memcmp(yCodes, expectedY, sizeof yCodes) == 0 && memcmp(uvCodes, expectedUV, sizeof uvCodes) == 0);
  puts("camera CPU 420v all-plane reference/padded-pitches/canaries PASS");
}

static void parallelNV12(void)
{
  const uint32_t widths[] = {1280, 1920, 20}, heights[] = {720, 1080, 722};
  for (unsigned i = 0; i < sizeof heights / sizeof *heights; ++i) {
    const uint32_t w = widths[i], h = heights[i];
    const size_t inputStride = w * 4 + 17, yStride = w + 23, uvStride = w + 31;
    const size_t yBytes = yStride * h, bytes = yBytes + uvStride * (h / 2) + 32;
    uint8_t *src = malloc(inputStride * h), *serial = malloc(bytes), *parallel = malloc(bytes);
    assert(src && serial && parallel);
    for (size_t j = 0; j < inputStride * h; ++j) src[j] = (uint8_t)(j ^ (j >> 5) ^ (j >> 11));
    memset(serial, 0xa5, bytes);
    memset(parallel, 0xa5, bytes);
    assert(!pianoOutputBGRAto420vParallel(src, w, h, inputStride, parallel, yStride, parallel + yBytes, w - 1));
    assert(!pianoOutputBGRAto420vParallel(src, w, h - 1, inputStride, parallel, yStride, parallel + yBytes, uvStride));
    assert(!memcmp(serial, parallel, bytes));
    assert(pianoOutputBGRAto420v(src, w, h, inputStride, serial, yStride, serial + yBytes, uvStride));
    assert(pianoOutputBGRAto420vParallel(src, w, h, inputStride, parallel, yStride, parallel + yBytes, uvStride));
    assert(!memcmp(serial, parallel, bytes));
    free(parallel); free(serial); free(src);
  }
  puts("PASS 3 serial/parallel 420v byte comparisons, including uneven strips and odd-height rejection");
}

static void geometry(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh,
                     uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
  PianoOutputRect r = pianoOutputFit(sw, sh, dw, dh);
  assert(r.x == x && r.y == y && r.width == w && r.height == h);
  if (r.width > 1 && r.height > 1) {
    assert((uint64_t)r.width * sh <= (uint64_t)r.height * sw + sw / 2);
    assert((uint64_t)r.height * sw <= (uint64_t)r.width * sh + sh / 2);
  }
  const size_t ss = sw * 4 + 12, ds = dw * 4 + 20;
  uint8_t *src = malloc(ss * sh), *dst = malloc(ds * dh + 32);
  assert(src && dst);
  memset(src, 0xdd, ss * sh);
  memset(dst, 0xee, ds * dh + 32);
  for (uint32_t sy = 0; sy < sh; ++sy)
    for (uint32_t sx = 0; sx < sw; ++sx) {
      uint8_t *p = src + sy * ss + sx * 4;
      p[0] = 91; p[1] = 157; p[2] = 37; p[3] = 255;
    }
  assert(!pianoOutputScaleBGRA(src, sw, sh, ss, dst, dw, dh, (size_t)dw * 4 - 1));
  if (sh > 1) assert(!pianoOutputScaleBGRA(src, sw, sh, SIZE_MAX, dst, dw, dh, ds));
  assert(!pianoOutputScaleBGRA(NULL, sw, sh, ss, dst, dw, dh, ds));
  assert(pianoOutputScaleBGRA(src, sw, sh, ss, dst, dw, dh, ds));
  for (uint32_t dy = 0; dy < dh; ++dy) {
    for (uint32_t dx = 0; dx < dw; ++dx) {
      const uint8_t *p = dst + dy * ds + dx * 4;
      assert(p[3] == 255);
      if (dx < r.x || dx >= r.x + r.width || dy < r.y || dy >= r.y + r.height)
        assert(p[0] == 0 && p[1] == 0 && p[2] == 0);
      else {
        assert(abs(p[0] - 91) <= 1 && abs(p[1] - 157) <= 1 && abs(p[2] - 37) <= 1);
      }
    }
    for (size_t i = dw * 4; i < ds; ++i) assert(dst[dy * ds + i] == 0xee);
  }
  for (size_t i = 0; i < 32; ++i) assert(dst[ds * dh + i] == 0xee);
  free(src); free(dst);
}

static void cadence(void)
{
  assert(!pianoOutputDiscontinuity(0, 1, UINT64_MAX, UINT64_MAX));
  // A real source every two 30 fps ticks: one unique and one repeated output per source.
  uint64_t source = 0, sequence = 0, published = 0, repeats = 0, lastSequence = 0;
  for (uint64_t tick = 0; tick < 30; ++tick) {
    uint64_t now = UINT64_C(1000000000) + tick * UINT64_C(1000000000) / 30;
    if (!(tick % 2)) { source = now; ++sequence; }
    if (pianoOutputSourceFresh(now, source)) {
      ++published;
      if (lastSequence == sequence) ++repeats;
      lastSequence = sequence;
    }
  }
  assert(published == 30 && sequence == 15 && repeats == 15);
  // No source means no frame. A stalled source expires after 250 ms, including across clock errors.
  assert(!pianoOutputSourceFresh(1, 0));
  assert(!pianoOutputSourceFresh(999, 1000));
  assert(pianoOutputSourceFresh(source + PIANO_OUTPUT_MAX_SOURCE_AGE_NS, source));
  assert(!pianoOutputSourceFresh(source + PIANO_OUTPUT_MAX_SOURCE_AGE_NS + 1, source));
  // The rear on the tablet (inst-v131w): a new converted frame every 66-143 ms (the CPU ISP pass). Counted from arrival, a 30 fps
  // output never sees a stale source; counted from the start of frame (about 140-250 ms earlier) it went stale before most arrivals.
  {
    static const uint64_t gaps_ms[] = {73, 66, 143, 80, 70, 120, 66, 90, 143, 73};
    uint64_t arrival = UINT64_C(2000000000), next = arrival, stale = 0, staleSof = 0;
    size_t k = 0;
    for (uint64_t tick = 0; tick < 300; ++tick) {
      const uint64_t now = UINT64_C(2000000000) + tick * UINT64_C(1000000000) / 30;
      while (next <= now) { arrival = next; next += gaps_ms[k++ % 10] * UINT64_C(1000000); }
      if (!pianoOutputSourceFresh(now, arrival)) ++stale;
      const uint64_t sof = arrival - UINT64_C(140000000) - (k % 3) * UINT64_C(50000000);
      if (!pianoOutputSourceFresh(now, sof)) ++staleSof;
    }
    assert(stale == 0);
    assert(staleSof > 30);
  }
}

static void discontinuity(void)
{
  const uint64_t i30 = UINT64_C(1000000000) / 30, i15 = UINT64_C(1000000000) / 15, t = UINT64_C(5000000000);
  // The first sample, a regular cadence and a skipped tick or two (a dropped source or a pool miss) keep the timeline.
  assert(!pianoOutputDiscontinuity(0, 0, t, i30));
  assert(!pianoOutputDiscontinuity(0, t, t + i30, i30) && !pianoOutputDiscontinuity(0, t, t + 3 * i30, i30));
  assert(!pianoOutputDiscontinuity(0, t, t + PIANO_OUTPUT_MAX_SOURCE_AGE_NS + i30, i30));
  // A stall past the source age limit plus one interval, or any format/duration change, breaks it.
  assert(pianoOutputDiscontinuity(0, t, t + PIANO_OUTPUT_MAX_SOURCE_AGE_NS + i30 + 1, i30));
  assert(pianoOutputDiscontinuity(0, t, t + PIANO_OUTPUT_MAX_SOURCE_AGE_NS + i15 + 1, i15));
  assert(!pianoOutputDiscontinuity(0, t, t + PIANO_OUTPUT_MAX_SOURCE_AGE_NS + i15, i15));
  assert(pianoOutputDiscontinuity(1, 0, t, i30) && pianoOutputDiscontinuity(1, t, t + i30, i30));
  // Clock errors never invent a stall.
  assert(!pianoOutputDiscontinuity(0, t, t, i30) && !pianoOutputDiscontinuity(0, t, t - 1, i30));
  assert(kPianoDeliveryBuffers >= 24);
}

// The hardware NV12 source's helpers: frame layout, plane copies across strides, the centre crop and the resize.
static void hardwareNv12(void)
{
  assert(pianoNv12FrameValid(1920, 1080, 1920, 3110400) && pianoNv12FrameValid(1920, 1080, 1984, 1984u * 1080 * 3 / 2));
  assert(!pianoNv12FrameValid(1920, 1080, 1918, 1918u * 1080 * 3 / 2) && !pianoNv12FrameValid(1920, 1080, 1920, 3110399));
  assert(!pianoNv12FrameValid(1919, 1080, 1920, 3110400) && !pianoNv12FrameValid(0, 0, 0, 0));
  PianoOutputRect r = pianoNv12Crop(1920, 1080, 1280, 720);
  assert(r.x == 0 && r.y == 0 && r.width == 1920 && r.height == 1080);
  r = pianoNv12Crop(1920, 1080, 640, 480);    // 4:3 from 16:9: the middle 1440 columns
  assert(r.x == 240 && r.y == 0 && r.width == 1440 && r.height == 1080);
  r = pianoNv12Crop(1920, 1080, 1080, 1920);  // a portrait request: the middle columns, even
  assert(r.y == 0 && r.height == 1080 && r.width == 606 && r.x == 656);
  r = pianoNv12Crop(1920, 1440, 1920, 1080);  // 16:9 from 4:3: the middle rows
  assert(r.x == 0 && r.width == 1920 && r.height == 1080 && r.y == 180);

  enum { sw = 64, sh = 36, ss = 80, dw = 32, dh = 24, ds = 48 };
  uint8_t sy[ss * sh], suv[ss * sh / 2], dy[ds * dh], duv[ds * dh / 2], copy[sw * sh];
  memset(sy, 0xee, sizeof sy);
  memset(suv, 0xee, sizeof suv);
  for (unsigned y = 0; y < sh; ++y)
    for (unsigned x = 0; x < sw; ++x) sy[y * ss + x] = (uint8_t)(x < sw / 2 ? 40 : 200);
  for (unsigned y = 0; y < sh / 2; ++y)
    for (unsigned x = 0; x < sw; ++x) suv[y * ss + x] = (uint8_t)(x & 1 ? 160 : 100);
  pianoCopyRows(sy, ss, copy, sw, sw, sh);
  for (unsigned y = 0; y < sh; ++y)
    for (unsigned x = 0; x < sw; ++x) assert(copy[y * sw + x] == sy[y * ss + x]);
  memset(dy, 7, sizeof dy);
  memset(duv, 7, sizeof duv);
  assert(pianoNv12Scale(sy, ss, suv, ss, sw, sh, dy, ds, duv, ds, dw, dh));
  // Away from the edge every output pixel is the picture's (never the stride padding 0xee, never left unwritten); the output's
  // own padding is not touched.
  for (unsigned y = 0; y < dh; ++y) {
    for (unsigned x = 0; x < dw; ++x) {
      const uint8_t v = dy[y * ds + x];   // (the resampling filter rings for a few pixels at the edge between the halves)
      if (x + 4 < dw / 2) assert(v == 40);
      if (x >= dw / 2 + 4) assert(v == 200);
    }
    for (unsigned x = dw; x < ds; ++x) assert(dy[y * ds + x] == 7);
  }
  for (unsigned y = 0; y < dh / 2; ++y)
    for (unsigned x = 0; x < dw; x += 2) assert(duv[y * ds + x] == 100 && duv[y * ds + x + 1] == 160);
  assert(!pianoNv12Scale(sy, ss, suv, ss, sw + 1, sh, dy, ds, duv, ds, dw, dh));
  assert(!pianoNv12Scale(sy, sw - 2, suv, ss, sw, sh, dy, ds, duv, ds, dw, dh));
  assert(!pianoNv12Scale(NULL, ss, suv, ss, sw, sh, dy, ds, duv, ds, dw, dh));
}

int main(void)
{
  PianoOutputFormat native = pianoOutputFormat(1632, 918, 0), compat = pianoOutputFormat(1632, 918, 1);
  assert(native.width == 1632 && native.height == 918 && native.minFps == 15 && native.maxFps == 15);
  assert(compat.width == 640 && compat.height == 480 && compat.minFps == 15 && compat.maxFps == 30);
  assert(pianoOutputDurationValid(0, 2, 30));
  assert(!pianoOutputDurationValid(0, 1, 30));
  assert(pianoOutputDurationValid(1, 1, 15) && pianoOutputDurationValid(1, 1, 24));
  assert(pianoOutputDurationValid(1, 1, 30) && pianoOutputDurationValid(1, 1001, 30000));
  assert(!pianoOutputDurationValid(1, 1, 31) && !pianoOutputDurationValid(1, 1, 14));
  assert(!pianoOutputDurationValid(1, INT64_MAX, INT32_MAX));
  assert(!pianoOutputDurationValid(1, -1, 30) && !pianoOutputDurationValid(1, 1, 0));
  const PianoOutputFormat hd = pianoOutputFormat(1632, 918, kPianoOutput720p);
  assert(hd.width == 1280 && hd.height == 720 && hd.minFps == 15 && hd.maxFps == 30);
  assert(pianoOutputDurationValid(kPianoOutput720p, 1001, 30000));
  assert(!pianoOutputDurationValid(kPianoOutput720p, 1, 31));
  const PianoOutputFormat fullHD = pianoOutputFormat(1632, 918, kPianoOutput1080p);
  assert(fullHD.width == 1920 && fullHD.height == 1080 && fullHD.minFps == 15 && fullHD.maxFps == 30);
  assert(pianoOutputDurationValid(kPianoOutput1080p, 1001, 30000));
  assert(!pianoOutputDurationValid(kPianoOutputFormatCount, 1, 15));
  geometry(1632, 918, 640, 480, 0, 60, 640, 360);
  geometry(2040, 1536, 640, 480, 1, 0, 638, 480);
  geometry(1632, 918, 1280, 720, 0, 0, 1280, 720);
  geometry(2040, 1536, 1280, 720, 162, 0, 956, 720);
  geometry(1632, 918, 1920, 1080, 0, 0, 1920, 1080);
  geometry(2040, 1536, 1920, 1080, 243, 0, 1434, 1080);
  geometry(1632, 918, 1632, 918, 0, 0, 1632, 918);
  geometry(1280, 720, 640, 480, 0, 60, 640, 360);
  geometry(1, 1000, 640, 480, 319, 0, 1, 480);
  geometry(5, 3, 7, 5, 0, 0, 7, 4);
  cadence();
  discontinuity();
  nv12();
  parallelNV12();
  hardwareNv12();
  puts("camera output geometry/durations/freshness/cadence/discontinuity PASS");
  return 0;
}
