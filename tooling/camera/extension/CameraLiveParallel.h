// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <dispatch/dispatch.h>
#include "../CameraLiveIsp.h"

enum { kPianoLiveStrips = 6 };

static inline size_t pianoLiveParallelScratchCount(uint32_t width)
{
  return kPianoLiveStrips * pianoLiveScratchCount(width);
}

typedef struct {
  const PianoLiveRenderFrame *frame;
  PianoLiveQuad *scratch;
  size_t stripSamples;
  uint32_t strips;
} PianoLiveStripJob;

static inline void pianoLiveRenderStrip(void *context, size_t index)
{
  const PianoLiveStripJob *job = context;
  const uint32_t height = job->frame->height;
  pianoLiveRenderRows(job->frame, job->scratch + index * job->stripSamples,
                      (uint32_t)(index * height / job->strips), (uint32_t)((index + 1) * height / job->strips));
}

static inline int pianoLiveRenderParallel(const uint8_t *raw, size_t rawBytes,
                                          uint32_t width, uint32_t height, uint32_t stride, uint32_t bayer, int rotate,
                                          const PianoLiveCalibration *cal, PianoLiveColor *color, float analogGain,
                                          PianoLiveQuad *scratch, size_t scratchCount, uint8_t *dst, size_t pitch)
{
  PianoLiveRenderFrame frame;
  if (!scratch || scratchCount < pianoLiveParallelScratchCount(width / 2) ||
      !pianoLivePrepare(&frame, raw, rawBytes, width, height, stride, bayer, rotate, cal, color, analogGain, dst, pitch)) return 0;
  const uint32_t strips = frame.height < kPianoLiveStrips ? frame.height : kPianoLiveStrips;
  PianoLiveStripJob job = {&frame, scratch, pianoLiveScratchCount(frame.width), strips};
  // Each worker writes separate output rows even when rotated. The join keeps
  // both the RAW ring lease and the pixel buffer lock held for every worker.
  dispatch_apply_f(strips, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), &job, pianoLiveRenderStrip);
  return 1;
}
