// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Leo Zhang.
// Output-only geometry and pacing. ABI 2 paces RAW publication at about 15 fps.
#pragma once
#include <Accelerate/Accelerate.h>
#include <dispatch/dispatch.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum { kPianoNativeFps = 15, kPianoCompatMaxFps = 30, kPianoCompatWidth = 640, kPianoCompatHeight = 480 };
enum { kPianoOutputNative, kPianoOutputVga, kPianoOutput720p, kPianoOutput1080p, kPianoOutputFormatCount };
enum { kPiano720pWidth = 1280, kPiano720pHeight = 720 };
enum { kPiano1080pWidth = 1920, kPiano1080pHeight = 1080 };
#define PIANO_OUTPUT_MAX_SOURCE_AGE_NS UINT64_C(250000000)

// Buffers a client may hold from one delivery pool at once. The only avc1 encoder on this system (VideoToolbox's software H.264)
// returns its first frame after 14-15 inputs and keeps them until then; a capture graph queues a few more. With 4 the encoder
// starved: 4 frames sent, every later tick found the pool empty (QuickTime "High" could not record). Pools allocate on demand:
// at most 24 x 0.46/1.38/3.11 MB for VGA/720p/1080p 420v, or 24 x 6.0/12.5 MB for native front/rear BGRA, before alignment.
enum { kPianoDeliveryBuffers = 24 };

// A dropped-sample discontinuity tells the client its timeline breaks (QuickTime restarts its compressor and cuts the movie's edit
// list). Only a real format/duration change or a stall flags one: kernel source drops are covered by repeating the latest frame,
// and an output gap counts as a stall only past the source age limit plus one frame interval.
static inline int pianoOutputDiscontinuity(int formatChanged, uint64_t lastNs, uint64_t nowNs, uint64_t intervalNs)
{
  if (formatChanged) return 1;
  if (!lastNs || nowNs <= lastNs) return 0;
  const uint64_t gap = nowNs - lastNs;
  return gap > intervalNs && gap - intervalNs > PIANO_OUTPUT_MAX_SOURCE_AGE_NS;
}

typedef struct {
  uint32_t width, height, minFps, maxFps;
} PianoOutputFormat;

typedef struct {
  uint32_t x, y, width, height;
} PianoOutputRect;

static inline PianoOutputFormat pianoOutputFormat(uint32_t nativeWidth, uint32_t nativeHeight, unsigned index)
{
  PianoOutputFormat f = {nativeWidth, nativeHeight, kPianoNativeFps, kPianoNativeFps};
  if (index == kPianoOutputVga) {
    f.width = kPianoCompatWidth;
    f.height = kPianoCompatHeight;
    f.maxFps = kPianoCompatMaxFps;
  } else if (index == kPianoOutput720p) {
    f.width = kPiano720pWidth;
    f.height = kPiano720pHeight;
    f.maxFps = kPianoCompatMaxFps;
  } else if (index == kPianoOutput1080p) {
    f.width = kPiano1080pWidth;
    f.height = kPiano1080pHeight;
    f.maxFps = kPianoCompatMaxFps;
  }
  return f;
}

static inline int pianoOutputDurationValid(unsigned index, int64_t value, int32_t timescale)
{
  if (index >= kPianoOutputFormatCount || value <= 0 || timescale <= 0) return 0;
  const int maxFps = index ? kPianoCompatMaxFps : kPianoNativeFps;
  return (__int128)value * maxFps >= timescale && (__int128)value * kPianoNativeFps <= timescale;
}

static inline int pianoOutputSourceFresh(uint64_t now, uint64_t source)
{
  return source && now >= source && now - source <= PIANO_OUTPUT_MAX_SOURCE_AGE_NS;
}

// Fit the entire source, rounding at most half a pixel, then center black letterboxing.
static inline PianoOutputRect pianoOutputFit(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  PianoOutputRect r = {0, 0, 0, 0};
  if (!sw || !sh || !dw || !dh) return r;
  if ((uint64_t)dw * sh <= (uint64_t)dh * sw) {
    r.width = dw;
    r.height = (uint32_t)(((uint64_t)sh * dw + sw / 2) / sw);
    if (!r.height) r.height = 1;
  } else {
    r.height = dh;
    r.width = (uint32_t)(((uint64_t)sw * dh + sh / 2) / sh);
    if (!r.width) r.width = 1;
  }
  r.x = (dw - r.width) / 2;
  r.y = (dh - r.height) / 2;
  return r;
}

static inline int pianoOutputRowsValid(size_t stride, uint64_t rowBytes, uint32_t height)
{
  return rowBytes && rowBytes <= stride && height && stride <= SIZE_MAX / height;
}

// Source is immutable, opaque BGRA. vImage's Lanczos-3 filter reduces aliasing when shrinking the live source.
static inline int pianoOutputScaleBGRA(const uint8_t *src, uint32_t sw, uint32_t sh, size_t ss,
                                       uint8_t *dst, uint32_t dw, uint32_t dh, size_t ds)
{
  if (!src || !dst || !pianoOutputRowsValid(ss, (uint64_t)sw * 4, sh) ||
      !pianoOutputRowsValid(ds, (uint64_t)dw * 4, dh)) return 0;
  const PianoOutputRect r = pianoOutputFit(sw, sh, dw, dh);
  if (sw == dw && sh == dh) {
    for (uint32_t y = 0; y < dh; ++y) memcpy(dst + y * ds, src + y * ss, (size_t)dw * 4);
    return 1;
  }
  if (r.width != dw || r.height != dh) {
    const Pixel_8888 black = {0, 0, 0, 255};
    const vImage_Buffer canvas = {dst, dh, dw, ds};
    if (vImageBufferFill_ARGB8888(&canvas, black, kvImageDoNotTile)) return 0;
  }
  const vImage_Buffer source = {(void *)src, sh, sw, ss};
  const vImage_Buffer fit = {dst + r.y * ds + (size_t)r.x * 4, r.height, r.width, ds};
  return vImageScale_ARGB8888(&source, &fit, NULL, kvImageDoNotTile) == kvImageNoError;
}

// ---- NV12 from the hardware ISP (the kext's pixel path: PianoCameraABI.h kPianoCameraNV12). The frame is already demosaiced,
// colour corrected and scaled; the provider only copies it into an IOSurface, or resizes it for the smaller formats.
enum { kPianoPixWidth = 1920, kPianoPixHeight = 1080, kPianoPixFps = 30 };

static inline int pianoNv12FrameValid(uint32_t width, uint32_t height, uint32_t stride, uint64_t bytes)
{
  return width && height && !(width & 1) && !(height & 1) && stride >= width && (uint64_t)stride * height * 3 / 2 == bytes;
}

static inline void pianoCopyRows(const uint8_t *src, size_t ss, uint8_t *dst, size_t ds, size_t rowBytes, uint32_t rows)
{
  if (ss == ds && ss == rowBytes) {
    memcpy(dst, src, rowBytes * rows);
    return;
  }
  for (uint32_t y = 0; y < rows; ++y) memcpy(dst + (size_t)y * ds, src + (size_t)y * ss, rowBytes);
}

// The centre of the source with the output's aspect, on even coordinates (4:2:0): the picture fills the format, no bars.
static inline PianoOutputRect pianoNv12Crop(uint32_t sw, uint32_t sh, uint32_t dw, uint32_t dh)
{
  PianoOutputRect r = {0, 0, sw, sh};
  if (!sw || !sh || !dw || !dh) return r;
  if ((uint64_t)sw * dh > (uint64_t)sh * dw) r.width = (uint32_t)((uint64_t)sh * dw / dh) & ~1u;
  else r.height = (uint32_t)((uint64_t)sw * dh / dw) & ~1u;
  r.x = ((sw - r.width) / 2) & ~1u;
  r.y = ((sh - r.height) / 2) & ~1u;
  return r;
}

static inline int pianoNv12Scale(const uint8_t *sy, size_t sys, const uint8_t *suv, size_t suvs, uint32_t sw, uint32_t sh,
                                 uint8_t *dy, size_t dys, uint8_t *duv, size_t duvs, uint32_t dw, uint32_t dh)
{
  if (!sy || !suv || !dy || !duv || (sw & 1) || (sh & 1) || (dw & 1) || (dh & 1) || !pianoOutputRowsValid(sys, sw, sh) ||
      !pianoOutputRowsValid(suvs, sw, sh / 2) || !pianoOutputRowsValid(dys, dw, dh) || !pianoOutputRowsValid(duvs, dw, dh / 2)) return 0;
  const PianoOutputRect r = pianoNv12Crop(sw, sh, dw, dh);
  if (r.width < 2 || r.height < 2) return 0;
  const vImage_Buffer srcY = {(void *)(sy + (size_t)r.y * sys + r.x), r.height, r.width, sys}, dstY = {dy, dh, dw, dys};
  const vImage_Buffer srcC = {(void *)(suv + (size_t)(r.y / 2) * suvs + r.x), r.height / 2, r.width / 2, suvs},
                      dstC = {duv, dh / 2, dw / 2, duvs};
  return vImageScale_Planar8(&srcY, &dstY, NULL, kvImageNoFlags) == kvImageNoError &&
         vImageScale_CbCr8(&srcC, &dstC, NULL, kvImageNoFlags) == kvImageNoError;
}

// BT.709 video-range NV12. Complete both CPU planes before publishing the buffer;
// the compatibility mode must not require a downstream GPU color conversion.
// Each UV pair averages the same 2x2 block as the four individually written Y codes.
static inline void pianoOutput420vRows(const uint8_t *src, uint32_t w, uint32_t first, uint32_t end, size_t ss,
                                       uint8_t *ys, size_t yStride, uint8_t *uv, size_t uvStride)
{
  for (uint32_t y = first; y < end; y += 2) {
    for (uint32_t x = 0; x < w; x += 2) {
      int r = 0, g = 0, b = 0;
      for (unsigned dy = 0; dy < 2; ++dy) {
        for (unsigned dx = 0; dx < 2; ++dx) {
          const uint8_t *p = src + (y + dy) * ss + (size_t)(x + dx) * 4;
          ys[(y + dy) * yStride + x + dx] =
              (uint8_t)(16 + (11966 * p[2] + 40254 * p[1] + 4064 * p[0] + 32768) / 65536);
          b += p[0]; g += p[1]; r += p[2];
        }
      }
      uint8_t *chroma = uv + (y / 2) * uvStride + x;
      chroma[0] = (uint8_t)((128 * 262144 - 6596 * r - 22188 * g + 28784 * b + 131072) / 262144);
      chroma[1] = (uint8_t)((128 * 262144 + 28784 * r - 26145 * g - 2639 * b + 131072) / 262144);
    }
  }
}

static inline int pianoOutput420vValid(const uint8_t *src, uint32_t w, uint32_t h, size_t ss,
                                       uint8_t *ys, size_t yStride, uint8_t *uv, size_t uvStride)
{
  return src && ys && uv && !(w & 1) && !(h & 1) && pianoOutputRowsValid(ss, (uint64_t)w * 4, h) &&
      pianoOutputRowsValid(yStride, w, h) && pianoOutputRowsValid(uvStride, w, h / 2);
}

static inline int pianoOutputBGRAto420v(const uint8_t *src, uint32_t w, uint32_t h, size_t ss,
                                       uint8_t *ys, size_t yStride, uint8_t *uv, size_t uvStride)
{
  if (!pianoOutput420vValid(src, w, h, ss, ys, yStride, uv, uvStride)) return 0;
  pianoOutput420vRows(src, w, 0, h, ss, ys, yStride, uv, uvStride);
  return 1;
}

typedef struct {
  const uint8_t *src;
  uint8_t *ys, *uv;
  size_t ss, yStride, uvStride;
  uint32_t width, chromaRows;
} PianoOutput420vJob;

enum { kPianoOutput420vStrips = 4 };

static inline void pianoOutput420vStrip(void *context, size_t index)
{
  const PianoOutput420vJob *job = (const PianoOutput420vJob *)context;
  // Partition by chroma rows so each 2x2 block belongs to a single worker.
  const uint32_t first = (uint32_t)(index * job->chromaRows / kPianoOutput420vStrips) * 2;
  const uint32_t end = (uint32_t)((index + 1) * job->chromaRows / kPianoOutput420vStrips) * 2;
  pianoOutput420vRows(job->src, job->width, first, end, job->ss, job->ys, job->yStride, job->uv, job->uvStride);
}

static inline int pianoOutputBGRAto420vParallel(const uint8_t *src, uint32_t w, uint32_t h, size_t ss,
                                               uint8_t *ys, size_t yStride, uint8_t *uv, size_t uvStride)
{
  if (h < kPiano720pHeight) return pianoOutputBGRAto420v(src, w, h, ss, ys, yStride, uv, uvStride);
  if (!pianoOutput420vValid(src, w, h, ss, ys, yStride, uv, uvStride)) return 0;
  PianoOutput420vJob job = {src, ys, uv, ss, yStride, uvStride, w, h / 2};
  dispatch_apply_f(kPianoOutput420vStrips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &job, pianoOutput420vStrip);
  return 1;
}
