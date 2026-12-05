// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>
#include "../VideoHw.h"

namespace pianovideo {
struct FrameClock {
  enum Source { None, Decode, Presentation, OutputPresentation, Arrival };
  Source source = None;
  int64_t us = 0, epoch = 0;

  uint32_t tickUs = 1;

  // The validated serializer payload is a native-endian CMTime on arm64.
  bool read(const uint8_t *p, Source kind) {
    int64_t value;
    int32_t scale;
    uint32_t flags;
    memcpy(&value,p,8); memcpy(&scale,p+8,4); memcpy(&flags,p+12,4);
    if (!(flags & 1) || scale <= 0) return false;
    const int64_t seconds = value / scale;
    // Leave headroom for the subtraction of two arbitrary converted times.
    if (seconds < -INT64_MAX/4000000 || seconds > INT64_MAX/4000000) return false;
    us = seconds*1000000 + (value % scale)*1000000/scale;
    memcpy(&epoch,p+16,8);
    tickUs = uint32_t((1000000ull+scale-1)/scale);
    source = kind;
    return true;
  }
};

struct HevcPacer {
  uint64_t readyUs = 0;

  // SM8750's four-pipe Stage 2 decoder vote (iris_platform_vpu3x.c,
  // iris_platform_sm8550.h, iris_vpu3x_vpu4x_calculate_frequency).
  static constexpr uint64_t intervalUs(uint32_t width, uint32_t height, uint32_t bytes) {
    const uint64_t macroblocks = ((width + 15) / 16) * ((height + 15) / 16);
    constexpr uint64_t fwVppCycles = 66234, fwCycles = 489583;
    uint64_t vppCycles = macroblocks * 200 / kVppPipes;
    const uint64_t overhead = vppCycles / 20;
    vppCycles += overhead > fwVppCycles ? overhead : fwVppCycles;
    vppCycles += vppCycles * 59 / 1000; // Multi-pipe overhead.
    vppCycles += vppCycles / 20;        // Stage 2 overhead.
    const uint64_t vspCycles = uint64_t(bytes) * 21 / 5;
    const uint64_t pixelCycles = vppCycles > fwCycles ? vppCycles : fwCycles;
    const uint64_t cycles = pixelCycles > vspCycles ? pixelCycles : vspCycles;
    return (cycles + kOppMHz[0] - 1) / kOppMHz[0];
  }

  void admitted(uint64_t nowUs, uint32_t width, uint32_t height, uint32_t bytes) {
    readyUs = nowUs + intervalUs(width,height,bytes);
  }
};

struct Cadence {
  static constexpr unsigned intervals = 16;
  FrameClock::Source source = FrameClock::None;
  int64_t epoch = 0, first = 0, last = 0;
  int64_t pending[16] = {};
  int64_t excess = 0;
  uint64_t windowUnits = 0;
  unsigned queued = 0, samples = 0, hot = 0;

  bool observe(FrameClock stamp, uint32_t &milliFps, unsigned reorder = 0,
               uint32_t units = 1, uint32_t unitsPerSecond = 60) {
    milliFps = 0;
    if (source != stamp.source || epoch != stamp.epoch) {
      queued = samples = hot = 0;
      excess = 0;
      source = stamp.source;
      epoch = stamp.epoch;
    }
    if (source == FrameClock::None) return false;
    // Sort PTS-only streams within their bounded DPB reorder depth. DTS,
    // when supplied, is already in decode order.
    if (source == FrameClock::Presentation || source == FrameClock::OutputPresentation) {
      if (reorder > 16) reorder = 16;
      if (samples && (stamp.us < last || stamp.us-last > 1000000)) {
        queued = samples = hot = 0;
        excess = 0;
      }
      if (queued < reorder) {
        pending[queued++] = stamp.us;
        return false;
      }
      for (unsigned i=0; i<queued; ++i) {
        if (pending[i] < stamp.us) {
          const auto earliest = pending[i];
          pending[i] = stamp.us;
          stamp.us = earliest;
        }
      }
    }
    if (!samples || stamp.us <= last || stamp.us-last > 1000000) {
      first = last = stamp.us;
      samples = 1;
      windowUnits = 0;
      hot = 0;
      excess = 0;
      return false;
    }
    last = stamp.us;
    windowUnits += units;
    if (++samples <= intervals) return false;
    const uint64_t span = uint64_t(last-first);
    first = last;
    samples = 1;
    milliFps = uint32_t((intervals*1000000000ull + span/2) / span);
    // Carry unresolved fractions across windows. For example, 60.001 fps in
    // a 1 kHz clock often advances by exactly as many ticks as 60 fps.
    excess += int64_t(windowUnits)*1000000 - int64_t(span)*unitsPerSecond;
    windowUnits = 0;
    const int64_t tolerance = (int64_t(stamp.tickUs)+2)*unitsPerSecond;
    if (excess < -tolerance) {
      hot = 0;
      excess = 0;
    } else if (excess > tolerance) {
      ++hot;
      excess = 0;
    }
    // Arrival measures offered work and needs longer evidence than media time.
    return hot >= (source == FrameClock::Arrival ? 8u : 2u);
  }
};
}
