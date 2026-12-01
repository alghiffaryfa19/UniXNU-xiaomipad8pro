// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuHw.h"

namespace pianodpu::overlay {

constexpr int32_t kSeam = kPanelWidth / 2;
constexpr unsigned kNoPipe = kPipeCount;
constexpr uint32_t kNoSource = 0xc0c0;
constexpr uint32_t kBaseFetch = (1u << kPipes[0].activeBit) | (1u << kPipes[1].activeBit);
constexpr uint32_t kOpaqueBlend = 0x100, kPremultipliedBlend = 0x600, kFullForegroundAlpha = 0x03ff0000;
constexpr uint32_t kMixerSideMask = 1u << 31;
constexpr uint32_t kVigMaxLineWidth = 8192; // SM8750 catalog
constexpr uint32_t kScaleLimit = 4;

struct Rect {
  int32_t x = 0, y = 0, w = 0, h = 0;
  constexpr bool operator==(const Rect &) const = default;
  constexpr int64_t right() const { return int64_t(x) + w; }
  constexpr int64_t bottom() const { return int64_t(y) + h; }
};
constexpr bool inside(Rect r, uint32_t width, uint32_t height)
{
  return r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 && r.right() <= width && r.bottom() <= height;
}
// Conservative integer/even rectangle policy.
constexpr bool even(Rect r) { return ((r.x | r.y | r.w | r.h) & 1) == 0; }

struct Geometry {
  Rect src, dst;
  uint32_t width = 0, height = 0;  // source plane extent
};
constexpr bool valid(Geometry g)
{
  return inside(g.src, g.width, g.height) && inside(g.dst, kPanelWidth, kPanelHeight) &&
         g.width <= 8192 && g.height <= 8192 && g.src.w == g.dst.w && g.src.h == g.dst.h &&
         even(g.src) && even(g.dst);
}

struct Topology {
  // A surveyed, exclusive video CTL with LM0/LM1 and VIG0/VIG1 at the same stage in both mixers.
  bool qualified = false;
  unsigned baseStage = 0;  // 0 = background, 1..11 = foreground indices 0..10
};

struct PipeRect {
  unsigned pipe = kNoPipe;
  Rect src, dst;  // dst is in the paired mixer's panel coordinates, including on the right
  bool scaler = false;
  constexpr bool used() const { return pipe < kPipeCount; }
  static constexpr uint32_t word(int32_t high, int32_t low) { return (uint32_t(high) << 16) | uint32_t(low); }
  constexpr uint32_t srcSize() const { return word(src.h, src.w); }
  constexpr uint32_t srcXY() const { return word(src.y, src.x); }
  constexpr uint32_t outSize() const { return word(dst.h, dst.w); }
  constexpr uint32_t outXY() const { return word(dst.y, dst.x); }
};

constexpr bool scaleAxis(uint32_t src, uint32_t dst)
{
  return src && dst && src <= uint64_t(dst) * kScaleLimit && dst <= uint64_t(src) * kScaleLimit;
}

constexpr bool valid(PipeRect r, uint32_t width, uint32_t height)
{
  if (!r.used() || !inside(r.src, width, height) || !inside(r.dst, kPanelWidth, kPanelHeight))
    return false;
  if (!r.scaler)
    return r.src.w == r.dst.w && r.src.h == r.dst.h && even(r.src) && even(r.dst);
  return kPipes[r.pipe].vig && r.src.w <= int32_t(kVigMaxLineWidth) &&
         scaleAxis(uint32_t(r.src.w), uint32_t(r.dst.w)) && scaleAxis(uint32_t(r.src.h), uint32_t(r.dst.h));
}

struct BaseSize {
  uint32_t width = 0, height = 0;
  constexpr bool operator==(const BaseSize &) const = default;
  constexpr bool scaled() const { return width || height; } // empty selects inherited geometry
};

constexpr PipeRect baseRect(unsigned side, BaseSize size = {})
{
  const Rect out{int32_t(side) * kSeam, 0, kSeam, kPanelHeight};
  if (!size.scaled())
    return {side, out, out};
  const int32_t left = int32_t(size.width / 2);
  const Rect src{side ? left : 0, 0, side ? int32_t(size.width) - left : left, int32_t(size.height)};
  return {side, src, out, true};
}

constexpr bool validBaseSize(BaseSize size)
{
  return scaleAxis(size.width, kPanelWidth) && scaleAxis(size.height, kPanelHeight) &&
         (size.width != kPanelWidth || size.height != kPanelHeight) &&
         valid(baseRect(0, size), size.width, size.height) && valid(baseRect(1, size), size.width, size.height);
}

// The boot splash carve-out is the CPU compositor's scanout backing. Keep a
// trailing guard for burst reads. A native-width pitch can be reused on upscale.
constexpr uint32_t scaledStride(BaseSize size)
{
  if (!validBaseSize(size)) return 0;
  const uint32_t stride = size.width <= kPanelWidth && size.height <= kPanelHeight ?
                          kSplashStride : (size.width * 4 + 127) & ~127u;
  return uint64_t(stride) * size.height <= kSplashBytes - 4096 ? stride : 0;
}

struct BlendStage {
  uint32_t source = kNoSource;
  uint32_t op = 0;
  uint32_t constAlpha = 0;
};

struct Mixer {
  uint32_t opMode = 0;  // SPLIT_LEFT_RIGHT under kMixerSideMask
  uint32_t bgSource = kNoSource;
  BlendStage fg[kLmStages] = {};
};

struct Plan {
  bool ok = false;
  unsigned baseStage = 0;
  PipeRect base[2], overlay[2];
  Mixer lm[2];
  uint32_t fetchActive = 0, pipeActive = 0, layerActive = 0, flush = 0;
};

constexpr uint32_t fetchBit(unsigned pipe) { return 1u << kPipes[pipe].activeBit; }
constexpr uint32_t flushBit(unsigned pipe) { return 1u << kPipes[pipe].flushBit; }
constexpr uint32_t sourceByte(PipeRect r)
{
  if (!r.used()) return 0xc0;
  const Pipe &p = kPipes[r.pipe];
  return (p.vig ? 0x40u : 0u) | p.id;  // solo/rect 0
}
constexpr uint32_t sourceWord(const PipeRect (&r)[2])
{
  // A single source occupies the first byte on either mixer. For a split, left precedes right.
  if (!r[0].used()) return 0xc000 | sourceByte(r[1]);
  return sourceByte(r[0]) | (sourceByte(r[1]) << 8);
}

constexpr unsigned kCursorPipe = 8, kCursorStage = 6;
constexpr uint32_t kCursorFetch = fetchBit(kCursorPipe), kCursorFlush = flushBit(kCursorPipe);
constexpr uint32_t kCursorStageFlush = kCursorFlush | (1u << 17) | (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]);
constexpr uint32_t kCursorSource = 0xc000 | sourceByte(PipeRect{kCursorPipe, {}, {}});
constexpr uint32_t kCursorBlend = kPremultipliedBlend | (1u << 30); // v12 color_out3

// A split mixer pair shares its source coordinate space. Keeping the
// selector on both LMs lets the cursor cross the seam with an SSPP-only flush.
constexpr PipeRect cursorRect(Rect glyph, int32_t x, int32_t y)
{
  const int64_t left = int64_t(x) + glyph.x, top = int64_t(y) + glyph.y;
  const int64_t right = left + glyph.w, bottom = top + glyph.h;
  const int64_t l = left < 0 ? 0 : left, t = top < 0 ? 0 : top;
  const int64_t r = right > kPanelWidth ? kPanelWidth : right;
  const int64_t b = bottom > kPanelHeight ? kPanelHeight : bottom;
  if (l >= r || t >= b) return {};
  const int32_t w = int32_t(r - l), h = int32_t(b - t);
  return {kCursorPipe, {int32_t(l - x), int32_t(t - y), w, h}, {int32_t(l), int32_t(t), w, h}};
}

// freeFetch uses CTL_FETCH_PIPE_ACTIVE bit numbering. Both used members of a pair must be leased.
// The caller may count already-owned overlay pipes as free for transition to another frame.
constexpr Plan makePlan(Topology path, uint32_t freeFetch = 0, const Geometry *g = nullptr, BaseSize size = {})
{
  if (!path.qualified || path.baseStage > kLmStages || (g && (!valid(*g) || path.baseStage == kLmStages)) ||
      (size.scaled() && !validBaseSize(size)))
    return {};

  Plan out;
  if (g) {
    const bool left = g->dst.x < kSeam, right = g->dst.right() > kSeam;
    // Prefer unscaled DMA, then the remaining VIG pair. Reserve the cursor-specific DMA4/5.
    constexpr unsigned pairs[][2] = {{4, 5}, {6, 7}, {2, 3}};
    for (const auto &pair : pairs) {
      const uint32_t needed = (left ? fetchBit(pair[0]) : 0) | (right ? fetchBit(pair[1]) : 0);
      if ((freeFetch & needed) != needed) continue;
      const int32_t leftWidth = left && right ? kSeam - g->dst.x : left ? g->dst.w : 0;
      if (left)
        out.overlay[0] = {pair[0], {g->src.x, g->src.y, leftWidth, g->src.h},
                                  {g->dst.x, g->dst.y, leftWidth, g->dst.h}};
      if (right)
        out.overlay[1] = {pair[1], {g->src.x + leftWidth, g->src.y, g->src.w - leftWidth, g->src.h},
                                  {g->dst.x + leftWidth, g->dst.y, g->dst.w - leftWidth, g->dst.h}};
      break;
    }
    if (!out.overlay[0].used() && !out.overlay[1].used()) return {};
  }

  out.ok = true;
  out.baseStage = path.baseStage;
  out.fetchActive = kBaseFetch;
  out.layerActive = 3;  // LM0 and LM1
  out.flush = (1u << 17) | (1u << kLmFlushBit[0]) | (1u << kLmFlushBit[1]) | flushBit(0) | flushBit(1);
  for (unsigned side = 0; side < 2; ++side) {
    out.base[side] = baseRect(side, size);
    if (out.overlay[side].used()) {
      out.fetchActive |= fetchBit(out.overlay[side].pipe);
      out.flush |= flushBit(out.overlay[side].pipe);
    }
  }
  out.pipeActive = out.fetchActive;
  for (unsigned side = 0; side < 2; ++side) {
    Mixer &lm = out.lm[side];
    lm.opMode = side ? kMixerSideMask : 0;
    if (path.baseStage)
      lm.fg[path.baseStage - 1] = {sourceWord(out.base), kOpaqueBlend, kFullForegroundAlpha};
    else
      lm.bgSource = sourceWord(out.base);
    if (out.overlay[side].used())
      lm.fg[path.baseStage] = {sourceWord(out.overlay), kPremultipliedBlend, kFullForegroundAlpha};
  }
  return out;
}

struct Transition {
  uint32_t flush = 0;
  uint32_t retiredFetch = 0;  // ownership may be released after this transition latches
};
constexpr Transition transition(const Plan &shown, const Plan &next)
{
  if (!next.ok) return {};
  Transition t{next.flush, shown.fetchActive & ~next.fetchActive};
  for (const Pipe &p : kPipes)
    if (t.retiredFetch & (1u << p.activeBit)) t.flush |= 1u << p.flushBit;
  return t;
}

// The live compositor can reconstruct only slot 0 and a cursor. A new
// fullscreen surface in any other slot is not a base-plane handoff.
constexpr bool singleBaseSwap(uint32_t active, uint32_t changed)
{
  return active == 1 && (changed & 1u) && !(changed >> 4);
}

// Match the inherited single-plane crossbar without staging any LM writes.
template<class Read>
bool matchesSingleBase(const Plan &base, unsigned ctl, Read rd, uint32_t allowedPending = 0, uint32_t reservedFetch = 0)
{
  if (!base.ok || ctl >= kCtlCount) return false;
  for (unsigned i = 0; i < kCtlCount; ++i) {
    const uint64_t b = kMdp + kCtlBase + i * kCtlStride;
    if (i == ctl) {
      if (rd(b + kCtlIntfActive) != 6 || (rd(b + kCtlTop) & (1u << 17)) ||
          rd(b + kCtlFetchActive) != base.fetchActive || rd(b + kCtlPipeActive) != base.pipeActive ||
          rd(b + kCtlLayerActive) != base.layerActive || rd(b + kCtlWbActive) || rd(b + kCtlCwbActive) ||
          (rd(b + kCtlFlush) & ~allowedPending)) return false;
    } else if ((rd(b + kCtlIntfActive) & 6u) || (rd(b + kCtlLayerActive) & base.layerActive) ||
               ((rd(b + kCtlFetchActive) | rd(b + kCtlPipeActive)) & (base.fetchActive | reservedFetch))) {
      return false;
    }
  }
  for (unsigned side = 0; side < 2; ++side) {
    const uint64_t lm = kMdp + kLmBase + side * kLmStride;
    const Mixer &m = base.lm[side];
    if ((rd(lm + kLmOpMode) & kMixerSideMask) != m.opMode ||
        rd(lm + kLmOutSize) != base.base[side].outSize() || rd(lm + kLmBgSrcSel) != m.bgSource) return false;
    for (unsigned i = 0; i < kLmStages; ++i) {
      const uint64_t stage = lm + lmStage(i);
      const BlendStage &fg = m.fg[i];
      if (rd(stage + kLmFgSrcSel) != fg.source ||
          (fg.source != kNoSource && (rd(stage + kLmBlendOp) != fg.op || rd(stage + kLmConstAlpha) != fg.constAlpha)))
        return false;
    }
    const auto &rect = base.base[side];
    const uint64_t pipe = kMdp + kPipes[side].base;
    if (rd(pipe + kMultirect) || rd(pipe + kSrcSize) != rect.srcSize() || rd(pipe + kSrcXy) != rect.srcXY() ||
        rd(pipe + kOutSize) != rect.outSize() || rd(pipe + kOutXy) != rect.outXY()) return false;
  }
  return true;
}

// Logical equivalent for pre-v12 register dumps only. DPU 12 stages in the LM crossbar.
// Word order is LAYER, EXT, EXT2, EXT3, EXT4. None of these words is a DPU 12 write.
struct LegacyLayers {
  uint32_t word[5] = {};
};
constexpr LegacyLayers legacyLayers(const Plan &plan, unsigned mixer)
{
  if (!plan.ok || mixer > 1) return {};
  LegacyLayers result{{1u << 24}};  // border output
  // Single-rect stage fields for VIG0..3 and DMA0..3, in kPipes order.
  constexpr unsigned layerShift[] = {0, 3, 6, 26, 18, 21};
  constexpr unsigned extShift[] = {0, 2, 4, 6, 16, 18};
  const auto stage = [&](const PipeRect (&pipes)[2], unsigned code) {
    for (const PipeRect &r : pipes) {
      if (!r.used()) continue;
      if (r.pipe < 6) {
        result.word[0] |= (code & 7u) << layerShift[r.pipe];
        result.word[1] |= (code >> 3) << extShift[r.pipe];
      } else if (r.pipe < 8) {
        result.word[2] |= code << (4 * (r.pipe - 6));
      }
    }
  };
  stage(plan.base, plan.baseStage + 1);
  if (plan.overlay[mixer].used()) stage(plan.overlay, plan.baseStage + 2);
  return result;
}

}  // namespace pianodpu::overlay
