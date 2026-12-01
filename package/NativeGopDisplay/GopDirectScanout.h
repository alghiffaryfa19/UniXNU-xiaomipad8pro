// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string.h>
#include "GopCompose.h"
#include "../PianoDpu/DpuOverlayPlan.h"
#include "../PianoDpu/DpuSmmu.h"
#include "../PianoDpu/PianoDpuFlipClient.h"

namespace gopdirect {

namespace dpu = pianodpu::overlay;
using dpu::Rect;
using pianodpu::kPanelHeight;
using pianodpu::kPanelWidth;
constexpr unsigned kSlots = gopcompose::kLayers, kNoSlot = kSlots;
constexpr uint32_t kSingleLayerDetach = 0x1000;  // CA detach flags, before IOMFB flag translation

struct SurfaceKey {
  uint64_t id = 0;
  uint32_t seed = 0;
};

enum class Content { unknown, composed, detached, cursor };
enum class Blend { unknown, opaque, premultiplied };
enum class Layout { unknown, linear, tiled };
enum class Color { unknown, matchingSdr, hdr };
enum class Fence { missing, pending, retired };
enum class CacheMode { unknown, writeCombined, writeBack };

// The caller supplies proofs for this allocation and seed after the producer fence retires.
struct Visibility {
  CacheMode mode = CacheMode::unknown;
  bool pagesVerified = false;
  bool cleanEpoch = false;
  bool barrierComplete = false;
  bool cleanedAfterFence = false;

  constexpr bool ready() const
  {
    if (!pagesVerified) return false;
    if (mode == CacheMode::writeCombined) return cleanEpoch && barrierComplete;
    return mode == CacheMode::writeBack && cleanedAfterFence;
  }
};

struct Surface {
  SurfaceKey key;
  uint32_t fourcc = 0, planes = 0, bytesPerElement = 0;
  uint32_t width = 0, height = 0;  // plane 0 extent
  uint64_t offset = 0, rowBytes = 0, allocation = 0;
  Layout layout = Layout::unknown;
  Fence fence = Fence::missing;
  Visibility visibility;
};

struct Layer {
  Surface surface;
  Rect src, dst;
  Content content = Content::unknown;
  Blend blend = Blend::unknown;
  Color color = Color::unknown;
  uint32_t detachFlags = 0;
  bool identityTransform = false;
  bool zKnown = false;
  int32_t z = 0;
};

struct Layers {
  Layer slot[kSlots] = {};
};
struct Swap {
  uint32_t changed = 0;
  Layers layers;  // a changed slot with id 0 clears it; all other changed slots replace their prior metadata
};
struct Policy {
  bool enabled = false;
  unsigned maxNumLayers = 1;
};

enum class Reason {
  none, disabled, layerCount, roles, zOrder, detachPolicy, geometry, color, format, bounds,
  missingFence, pendingFence, visibility, hardware, inFlight, serialExhausted,
  cursor, slotMove, seedChanged, lease, count
};
enum class Route { hold, composed, single, dual };

struct Presentation {
  Route route = Route::hold;
  unsigned baseSlot = kNoSlot, overlaySlot = kNoSlot;
  // Captured layout, identity and producer metadata for the presented surfaces.
  Surface base, overlay;
  dpu::Plan hardware;
};
struct Admission {
  Reason reason = Reason::none;
  Presentation frame;
};

constexpr dpu::Geometry geometry(const Layer &l)
{
  return {l.src, l.dst, l.surface.width, l.surface.height};
}
constexpr bool fullPanel(Rect r)
{
  return r.x == 0 && r.y == 0 && r.w == int32_t(kPanelWidth) && r.h == int32_t(kPanelHeight);
}

constexpr dpu::BaseSize scaledBase(Rect src, Rect dst, uint64_t width, uint64_t height)
{
  if (!fullPanel(dst) || src.x || src.y || src.w <= 0 || src.h <= 0 ||
      uint64_t(src.w) != width || uint64_t(src.h) != height)
    return {};
  const dpu::BaseSize size{uint32_t(width), uint32_t(height)};
  return dpu::scaledStride(size) ? size : dpu::BaseSize{};
}
constexpr bool baseRole(const Layer &l)
{
  return (l.content == Content::composed || l.content == Content::detached) &&
         l.blend == Blend::opaque && fullPanel(l.dst);
}
constexpr bool overlayRole(const Layer &l)
{
  return l.blend == Blend::premultiplied &&
         (l.content == Content::cursor || l.content == Content::detached || l.content == Content::composed);
}

constexpr Reason validatePixels(const Layer &l, bool base)
{
  const Surface &s = l.surface;
  if (!l.identityTransform || !dpu::valid(geometry(l)) ||
      (base && (!fullPanel(l.src) || s.width != kPanelWidth || s.height != kPanelHeight)))
    return Reason::geometry;
  if (l.color != Color::matchingSdr) return Reason::color;
  const bool bgra = s.fourcc == gopcompose::kFormatBGRA && s.planes <= 1;
  const bool linearBga = s.fourcc == gopcompose::kFormatBGRALossless && s.planes == 1;
  if (s.layout != Layout::linear || s.bytesPerElement != 4 || (!bgra && !linearBga)) return Reason::format;

  // Same 64-byte pitch/offset policy and guarded 32 MiB window as the current flip.
  constexpr uint64_t guardGranule = 4096;
  constexpr uint64_t window = pianodpu::smmu::kSlotBytes - pianodpu::smmu::kGuardPages * guardGranule;
  const uint64_t rowPixels = uint64_t(s.width) * 4;
  if (s.rowBytes < rowPixels || s.rowBytes > 0xffff || s.rowBytes % 64 || s.offset % 64 ||
      s.offset >= s.allocation || s.allocation > window || s.offset >= window - guardGranule)
    return Reason::bounds;
  const uint64_t bytes = uint64_t(s.height - 1) * s.rowBytes + rowPixels;
  if (bytes > s.allocation - s.offset || bytes > window - guardGranule - s.offset) return Reason::bounds;

  if (s.fence == Fence::missing) return Reason::missingFence;
  if (s.fence != Fence::retired) return Reason::pendingFence;
  return Reason::none;
}

constexpr Reason validate(const Layer &l, bool base)
{
  const Reason why = validatePixels(l, base);
  if (why != Reason::none) return why;
  return l.surface.visibility.ready() ? Reason::none : Reason::visibility;
}

// A zero-plane allocation has no plane compression record. IOSurface
// still tracks the allocation's tiling flag and tile format independently.
constexpr bool readableLinear(bool queried, bool tiled, uint32_t tileFormat, uint32_t compression)
{
  return queried && !tiled && tileFormat == 0 && compression == 0;
}

constexpr bool supportedShadow(uint32_t active, bool hasCursor)
{
  return !(active & ~3u) && (!active || (active & 1u)) && (!(active & 2u) || hasCursor);
}

// The bands have joined. Transfer only their completed rectangles, and
// only if the producer and backing are still current.
template <class Current>
bool publishShadow(const gopcompose::Plan &plan, uint8_t *shadow, const uint8_t *staged, size_t stride, Current current)
{
  if (!current()) return false;
  for (unsigned i = 0; i < plan.count; ++i) {
    const auto &r = plan.rect[i];
    size_t offset = size_t(r.y) * stride + size_t(r.x) * 4;
    for (int32_t y = r.y; y < r.bottom(); ++y, offset += stride)
      memcpy(shadow + offset, staged + offset, size_t(r.w) * 4);
  }
  return true;
}

enum class ShadowResult { complete, unsupported, aborted };

// Used by the copy worker before it can finish a swap. An abort is retried
// with the same job and swap serial. A refused revision can keep the prior
// shadow image once its handoff has retired the live lease.
template <class Compose, class Restore, class Commit>
bool settleShadow(Compose compose, Restore restore, Commit commit)
{
  const auto result = compose();
  if (result == ShadowResult::aborted || !restore()) return false;
  if (result == ShadowResult::complete) commit();
  return true;
}

// The live single-layer compositor can prove this handoff independently of
// the CA detach contract. DPU proves backing and cache visibility after wiring.
constexpr Reason compositorHandoff(bool enabled, uint32_t active, uint32_t changed, const Layer &base)
{
  if (!enabled) return Reason::disabled;
  if ((active & ~3u) || (active && !(active & 1u))) return Reason::slotMove;
  if (active & 2u) return Reason::cursor;
  if (!dpu::singleBaseSwap(active, changed)) return Reason::roles;
  return validatePixels(base, true);
}

struct LeaseOutcome {
  Reason refusal;
  uint32_t result = kPianoDpuFlipOff;
  bool needsShadow() const { return result == kPianoDpuFlipShown || result == kPianoDpuFlipIndeterminate; }
};

template <class Acquire, class Present>
LeaseOutcome leasedHandoff(uint32_t active, uint32_t changed, const Layer &layer, Acquire acquire, Present present)
{
  if (!acquire()) return {Reason::lease};
  const auto reason = compositorHandoff(true, active, changed, layer);
  if (reason != Reason::none) return {reason};
  return {reason, present()};
}

constexpr Admission admit(const Layers &layers, Policy policy, dpu::Topology path, uint32_t freeFetch = 0)
{
  if (!policy.enabled) return {Reason::disabled, {}};
  if (policy.maxNumLayers != 1 && policy.maxNumLayers != 2) return {Reason::layerCount, {}};

  unsigned count = 0, base = kNoSlot, top = kNoSlot;
  for (unsigned i = 0; i < kSlots; ++i) {
    const Layer &l = layers.slot[i];
    if (!l.surface.key.id) continue;
    ++count;
    if (baseRole(l)) base = i;
    if (overlayRole(l)) top = i;
  }
  if (count == 0 || count > policy.maxNumLayers) return {Reason::layerCount, {}};
  if (base == kNoSlot || (count == 2 && top == kNoSlot)) return {Reason::roles, {}};

  const Layer &bottom = layers.slot[base];
  if (count == 1 && (bottom.content != Content::detached ||
                    (policy.maxNumLayers == 1 && !(bottom.detachFlags & kSingleLayerDetach))))
    return {Reason::detachPolicy, {}};
  if (const Reason why = validate(bottom, true); why != Reason::none) return {why, {}};

  Presentation out;
  out.route = Route::single;
  out.baseSlot = base;
  out.base = bottom.surface;
  out.base.fourcc = gopcompose::kFormatBGRA;
  if (count == 2) {
    const Layer &upper = layers.slot[top];
    if (!bottom.zKnown || !upper.zKnown || bottom.z >= upper.z) return {Reason::zOrder, {}};
    if (bottom.content != Content::detached && upper.content != Content::detached) return {Reason::detachPolicy, {}};
    if (upper.surface.key.id == bottom.surface.key.id) return {Reason::roles, {}};
    if (const Reason why = validate(upper, false); why != Reason::none) return {why, {}};
    const dpu::Geometry g = geometry(upper);
    out.hardware = dpu::makePlan(path, freeFetch, &g);
    out.route = Route::dual;
    out.overlaySlot = top;
    out.overlay = upper.surface;
    out.overlay.fourcc = gopcompose::kFormatBGRA;
  } else {
    out.hardware = dpu::makePlan(path);
  }
  if (!out.hardware.ok) return {Reason::hardware, {}};
  return {Reason::none, out};
}

struct ComposedFrame {
  // A ready, complete image of this revision, including layers that direct admission refused.
  uint64_t revision = 0;
  SurfaceKey key;
};
struct Decision {
  Reason reason = Reason::none;
  uint64_t transaction = 0;  // zero means keep displaying the last confirmed frame
  uint64_t revision = 0;
  Presentation frame;
  dpu::Transition hardware;
};
enum class Latch { confirmed, restored, unknown };

// The caller serializes calls, retains shown/pending scanout backing, and owns the initial visible target.
// A new swap may replace requested state while the current transaction awaits a latch.
class State {
  Layers requested_;
  Presentation shown_;
  Decision pending_;
  uint64_t revision_ = 0, serial_ = 0;

public:
  const Layers &requested() const { return requested_; }
  const Presentation &shown() const { return shown_; }
  uint64_t revision() const { return revision_; }

  bool update(const Swap &swap)
  {
    if (swap.changed >> kSlots) return false;
    if (!swap.changed) return true;
    if (revision_ == UINT64_MAX) return false;
    for (unsigned i = 0; i < kSlots; ++i) {
      if (!(swap.changed & (1u << i))) continue;
      const Layer &l = swap.layers.slot[i];
      requested_.slot[i] = l.surface.key.id ? l : Layer{};
    }
    ++revision_;
    return true;
  }

  Decision prepare(Policy policy, dpu::Topology path, uint32_t freeFetch = 0, ComposedFrame composed = {})
  {
    if (pending_.transaction) return {Reason::inFlight, 0, revision_, {}, {}};
    if (serial_ == UINT64_MAX) return {Reason::serialExhausted, 0, revision_, {}, {}};
    Admission a = admit(requested_, policy, path, freeFetch);
    if (shown_.hardware.ok && a.frame.hardware.ok && shown_.hardware.baseStage != a.frame.hardware.baseStage)
      a = {Reason::hardware, {}};
    if (a.reason != Reason::none) {
      if (!composed.key.id || composed.revision != revision_) return {a.reason, 0, revision_, {}, {}};
      a.frame.route = Route::composed;
      a.frame.base.key = composed.key;
      if (shown_.hardware.ok) a.frame.hardware = dpu::makePlan({true, shown_.hardware.baseStage});
    }
    pending_ = {a.reason, ++serial_, revision_, a.frame, dpu::transition(shown_.hardware, a.frame.hardware)};
    return pending_;
  }

  bool complete(uint64_t transaction, Latch latch)
  {
    if (!transaction || transaction != pending_.transaction) return false;
    if (latch == Latch::confirmed) shown_ = pending_.frame;
    else if (latch != Latch::restored) return false;
    pending_ = {};
    return true;
  }
};

}  // namespace gopdirect
