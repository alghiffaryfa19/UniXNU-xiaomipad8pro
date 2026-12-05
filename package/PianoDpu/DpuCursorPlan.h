// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuOverlayPlan.h"

namespace pianodpu::overlay {

constexpr uint32_t kCursorFormat = 0x000237ff, kCursorUnpack = 0x03020001, kCursorOpMode = 1u << 31;
constexpr uint64_t kCursorSspp = kMdp + kPipes[kCursorPipe].base;
constexpr uint32_t kCursorPixelExt[] = {0x100, 0x110, 0x120}; // C0, C1/C2, C3

struct CursorTarget {
  PipeRect rect;
  uint32_t addr = 0, stride = 0, seed = 0;
  int slot = -1;
  bool pixelsChanged = false;
  bool visible() const { return rect.used(); }
};

inline uint32_t cursorFlush(const CursorTarget &shown, const CursorTarget &next)
{
  if (shown.visible() != next.visible()) return kCursorStageFlush;
  if (!next.visible()) return 0;
  return shown.addr != next.addr || shown.stride != next.stride || shown.seed != next.seed || next.pixelsChanged ||
         shown.rect.src != next.rect.src || shown.rect.dst != next.rect.dst ? kCursorFlush : 0;
}

template<class Io>
bool cursorPipe(Io &io, const CursorTarget &shown, const CursorTarget &next)
{
  const uint64_t pipe = kCursorSspp;
  const auto set = [&](uint32_t reg, uint32_t value, bool changed) {
    if (changed) io.wr(pipe + reg, value);
    return io.rd(pipe + reg) == value;
  };
  const bool start = !shown.visible();
  bool ok = set(kSrc0Addr, next.addr, start || shown.addr != next.addr);
  ok &= set(kSrc1Addr, 0, start);
  ok &= set(kSrc2Addr, 0, start);
  ok &= set(kSrc3Addr, 0, start);
  ok &= set(kYStride0, next.stride, start || shown.stride != next.stride);
  ok &= set(kYStride1, 0, start);
  ok &= set(kSrcSize, next.rect.srcSize(), start || shown.rect.srcSize() != next.rect.srcSize());
  ok &= set(kSrcXy, next.rect.srcXY(), start || shown.rect.srcXY() != next.rect.srcXY());
  ok &= set(kOutSize, next.rect.outSize(), start || shown.rect.outSize() != next.rect.outSize());
  ok &= set(kOutXy, next.rect.outXY(), start || shown.rect.outXY() != next.rect.outXY());
  for (uint32_t ext : kCursorPixelExt) {
    ok &= set(ext, 0, start);
    ok &= set(ext + 4, 0, start);
    ok &= set(ext + 8, next.rect.srcSize(), start || shown.rect.srcSize() != next.rect.srcSize());
  }
  ok &= set(kMultirect, 0, start);
  ok &= set(kSrcFormat, kCursorFormat, start);
  ok &= set(kUnpack, kCursorUnpack, start);
  ok &= set(kOpMode, kCursorOpMode, start);
  return ok;
}

constexpr uint32_t withoutCursor(uint32_t sources)
{
  for (unsigned shift = 0; shift < 16; shift += 8)
    if (((sources >> shift) & 0xcfu) == kPipes[kCursorPipe].id)
      sources = (sources & ~(0xffu << shift)) | (0xc0u << shift);
  return sources;
}

// On unwind preserve any unrelated selector or active bit a changed route
// may now own. The two cursor selectors and the CTL fetch are removed together.
template<class Io>
void cursorStage(Io &io, uint64_t ctl, bool show)
{
  constexpr uint64_t left = kMdp + kLmBase + lmStage(kCursorStage);
  constexpr uint64_t stages[] = {left, left + kLmStride};
  constexpr uint32_t activeRegs[] = {kCtlFetchActive, kCtlPipeActive};
  for (uint64_t stage : stages) {
    if (show) {
      io.wr(stage + kLmConstAlpha, kFullForegroundAlpha);
      io.wr(stage + kLmBlendOp, kCursorBlend);
    } else {
      const uint32_t source = io.rd(stage + kLmFgSrcSel);
      io.wr(stage + kLmFgSrcSel, withoutCursor(source));
    }
  }
  for (uint32_t reg : activeRegs) {
    const uint32_t active = io.rd(ctl + reg);
    io.wr(ctl + reg, show ? active | kCursorFetch : active & ~kCursorFetch);
  }
  if (show)
    for (uint64_t stage : stages) io.wr(stage + kLmFgSrcSel, kCursorSource);
}

template<class Io>
bool cursorStageReads(Io &io, uint64_t ctl, bool show)
{
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t stage = kMdp + kLmBase + side * kLmStride + lmStage(kCursorStage);
    const uint32_t source = io.rd(stage + kLmFgSrcSel);
    if (!show) {
      if (source != withoutCursor(source) || source == UINT32_MAX) return false;
    } else if (source != kCursorSource || io.rd(stage + kLmBlendOp) != kCursorBlend ||
               io.rd(stage + kLmConstAlpha) != kFullForegroundAlpha) {
      return false;
    }
  }
  return ((io.rd(ctl + kCtlFetchActive) & kCursorFetch) != 0) == show &&
         ((io.rd(ctl + kCtlPipeActive) & kCursorFetch) != 0) == show;
}

} // namespace pianodpu::overlay
