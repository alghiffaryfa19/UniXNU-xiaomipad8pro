// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Direct output (piano-video-direct): the decoder's linear RAW picture is written by the VPU straight into the client's
// destination IOSurface instead of an arena RAW buffer that the CPU then copies (20-35 ms for one 3840x2160 P010 picture).
//
// How: a RAW slot keeps its IOVA, index and size, so the firmware sees the same buffer as before. Only the slot's level-3
// leaves change: they name the surface's own 4 KiB frames from plane 0 on (the tail of the slot, if the surface is shorter,
// stays on the arena's pages). That needs the surface to have exactly the VPU's linear layout:
//   plane 0 on a 4 KiB boundary, both planes at the VPU's byte stride, plane 1 at stride x scanlines after plane 0.
// CoreVideo builds that layout from ordinary pixel buffer attributes (BytesPerRowAlignment = the VPU's stride alignment,
// PlaneAlignment = 4096, ExtendedPixelsBottom = scanlines - height): attributes() below. Anything else is copied as before.
//
// Portable: tests/direct_host.cpp. The kernel side (wiring, cache maintenance, TLB) is PianoVideo.cpp's.
#pragma once
#include <stdint.h>
#include "VideoArena.h"
#include "VideoDirectAttributes.h"

namespace pianovideo
{
namespace session
{
// The first slot is never retargeted: pictures without a destination (do-not-output, a refused layout) decode into it.
constexpr unsigned kDirectArenaSlot = 0;

struct DirectSurface {
  uint64_t size = 0;                      // the surface's allocation, from its first byte
  uint64_t offset[2] = {}, stride[2] = {};
};
struct DirectPlan {
  uint64_t offset = 0;                    // of plane 0 in the surface: a 4 KiB multiple
  uint32_t pages = 0;                     // 4 KiB frames of the surface under the slot, from plane 0
  const char *refused = nullptr;
};
// stride/scanlines/rawBytes are the session's adopted VPU geometry (VideoGeometry.h): UV at stride x scanlines, the picture
// stride x scanlines x 3/2 bytes long, rawBytes its 4 KiB round-up.
inline DirectPlan directPlan(const DirectSurface &s, uint32_t stride, uint32_t scanlines, uint32_t rawBytes)
{
  DirectPlan p;
  const uint64_t uv = uint64_t(stride) * scanlines, picture = uv + uint64_t(stride) * (scanlines / 2);
  if (!stride || !scanlines || (scanlines & 31) || !rawBytes || (rawBytes & 4095) || picture > rawBytes || rawBytes - picture >= 4096) {
    p.refused = "geometry";
    return p;
  }
  if (s.stride[0] != stride || s.stride[1] != stride) { p.refused = "stride"; return p; }
  if (s.offset[0] & 4095) { p.refused = "plane-0-not-on-4KiB"; return p; }
  if (s.offset[1] < s.offset[0] || s.offset[1] - s.offset[0] != uv) { p.refused = "uv-offset"; return p; }
  if (s.size < s.offset[0] || s.size - s.offset[0] < picture) { p.refused = "short"; return p; }
  // Whole frames only: a partial last frame would put the picture's tail on an arena page.
  const uint64_t whole = (s.size - s.offset[0]) / 4096, need = (picture + 4095) / 4096;
  if (whole < need) { p.refused = "partial-last-frame"; return p; }
  p.offset = s.offset[0];
  p.pages = uint32_t(whole < rawBytes / 4096 ? whole : rawBytes / 4096);
  return p;
}

// Rewrite one RAW slot's leaves: the first `count` name `foreign` frames, the rest the arena's own. count 0 restores the
// slot. The caller guarantees the firmware does not own the buffer, then cleans the changed table lines and synchronizes
// the bank's TLB before queueing it again. When supplied, leaves is set once the table was written, even if the
// resulting walk fails verification. The caller must keep the named pages wired in that case.
inline bool retargetRaw(vsmmu::Tables &t, const Layout &layout, const Buffer &b, const uint64_t *arenaPages,
                        const uint64_t *foreign, unsigned count, unsigned *firstLeaf = nullptr, unsigned *leaves = nullptr)
{
  if (!vsmmu::validTableStorage(t) || !arenaPages || b.type != Raw || (b.off & 4095) || !b.capacity ||
      b.capacity > layout.arenaBytes() || b.off > layout.arenaBytes() - b.capacity || b.base < kArenaBase ||
      ((b.base - kArenaBase) & 4095))
    return false;
  const unsigned localFirst = b.off / 4096, first = (b.base - kArenaBase + b.off) / 4096,
               pages = unsigned((uint64_t(b.capacity) + 4095) / 4096);
  if (count > pages || (count && !foreign) || uint64_t(vsmmu::kTablePages) * 512 + first + pages > uint64_t(t.pageCount) * 512)
    return false;
  for (unsigned i = 0; i < count; ++i)
    if ((foreign[i] & 4095) || foreign[i] < kXnuDramBase || foreign[i] >= kXnuDramEnd) return false;
  for (unsigned i = count; i < pages; ++i)
    if (!arenaPagePa(arenaPages[localFirst + i])) return false;
  for (unsigned i = 0; i < pages; ++i) {
    auto &leaf = t.cpu[vsmmu::kTablePages * 512 + first + i];
    const uint64_t want = vsmmu::pageDesc(i < count ? foreign[i] : arenaPages[localFirst + i]);
    if (leaf != want) leaf = want;
  }
  if (firstLeaf) *firstLeaf = vsmmu::kTablePages * 512 + first;
  if (leaves) *leaves = pages;
  for (unsigned i = 0; i < pages; ++i)
    if (vsmmu::walk(t, b.iova() + 4096 * i) != (i < count ? foreign[i] : arenaPages[localFirst + i])) return false;
  return true;
}

// Which slot takes a destination: the one that already names it, else a free one never used, else the least recently used
// free one. Slot 0 is the arena's. `busy` slots (queued to the firmware or lent to the consumer) are never chosen.
struct DirectSlots {
  static constexpr unsigned Max = 16;
  uint64_t identity[Max] = {};            // 0 = arena pages
  uint64_t stamp[Max] = {};
  uint64_t clock = 0;
  int choose(uint64_t wanted, unsigned slots, const bool *busy)
  {
    if (!wanted || slots > Max) return -1;
    int best = -1;
    for (unsigned i = kDirectArenaSlot + 1; i < slots; ++i) {
      if (busy[i]) continue;
      if (identity[i] == wanted) { best = int(i); break; }
      if (best < 0 || (!identity[i] && identity[best]) || (!identity[i] == !identity[best] && stamp[i] < stamp[best])) best = int(i);
    }
    if (best >= 0) stamp[best] = ++clock;
    return best;
  }
};
} // namespace session
} // namespace pianovideo
