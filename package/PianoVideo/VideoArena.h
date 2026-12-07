// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang. The same V3 bank, with independent backed session pages and invalid guards.
#pragma once
#include "VideoOps.h"
#include "VideoBuffers.h"
#include "VideoSmmu.h"
#include "../include/PianoDspMemory.h"
namespace pianovideo
{
namespace session
{
inline bool fastRpcOverlapsExtraArena(uint32_t sensorsLevel, uint64_t rpcPa)
{
  return sensorsLevel >= 2 && rpcPa && rpcPa < kExtraArenaEnd &&
         rpcPa + PIANO_DSP_MEMORY_SENSORS_BYTES > kExtraArenaBase;
}

// The extra-RAM mapping can have Device attributes. Arena bases and lengths
// are page-aligned, so use volatile aligned stores throughout the clear.
inline void zeroDeviceArena(volatile uint8_t *arena, uint32_t bytes)
{
  auto *words = reinterpret_cast<volatile uint64_t *>(arena);
  for (uint32_t i = 0; i < bytes / sizeof(*words); ++i) words[i] = 0;
}

inline bool buildArena(vsmmu::Tables &t, const Layout &layout, const uint64_t *pages, uint32_t backingBytes = 0)
{
  const uint32_t arenaBytes = layout.arenaBytes();
  if (!backingBytes) backingBytes = arenaBytes;
  const unsigned tablePages = vsmmu::sessionTablePages(backingBytes);
  if (!vsmmu::validTableStorage(t) || !pages || !tablePages || t.pageCount != tablePages ||
      !arenaBytes || layout.bytes > arenaBytes || layout.base < kArenaBase ||
      ((layout.base - kArenaBase) & ((2 * 1024 * 1024) - 1)) ||
      layout.base - kArenaBase > backingBytes || arenaBytes > backingBytes - (layout.base - kArenaBase))
    return false;
  const unsigned firstTable = (layout.base - kArenaBase) / (2 * 1024 * 1024);
  const uint32_t apertureBytes = layout.apertureBytes ? layout.apertureBytes : backingBytes - (layout.base - kArenaBase);
  if (!apertureBytes || (apertureBytes & ((2 * 1024 * 1024) - 1)) || apertureBytes > backingBytes - (layout.base - kArenaBase) ||
      arenaBytes > apertureBytes)
    return false;
  const unsigned arenaTables = apertureBytes / (2 * 1024 * 1024);
  const unsigned arenaPages = arenaTables * 512;
  uint64_t *l2 = t.cpu + 512;
  static_assert(((kArenaBase >> 21) & 511u) + kWideReservationBytes / (2 * 1024 * 1024) <= 512, "dual arena fits one L2");
  static_assert(vsmmu::kSessionTablePages == 4 + kAvcArenaBytes / (2 * 1024 * 1024), "AVC arena L3 table coverage");
  static_assert(vsmmu::kMaxSessionTablePages == 4 + kWideReservationBytes / (2 * 1024 * 1024), "dual HEVC arena L3 coverage");
  for (unsigned i = 0; i < arenaPages; ++i)
    if (layout.mapped(i) && !arenaPagePa(pages[i]))   // XNU pages or the RAM16G extra-RAM run (VideoHw.h)
      return false;
  // A resident core keeps the UC mappings, the other session's leaves and all
  // L2 links. Only this layout's aperture is rebuilt.
  for (unsigned i = 0; i < arenaTables; ++i) {
    auto &link = l2[((kArenaBase >> 21) & 511u) + firstTable + i];
    const uint64_t want = vsmmu::tableDesc(t.pa + (vsmmu::kTablePages + firstTable + i) * 4096);
    if (link != want) link = want;
  }
  for (unsigned i = 0; i < arenaPages; ++i) {
    auto &leaf = t.cpu[vsmmu::kTablePages * 512 + (firstTable * 512) + i];
    const uint64_t want = layout.mapped(i) ? vsmmu::pageDesc(pages[i]) : 0;
    if (leaf != want) leaf = want;
  }
  for (unsigned i = 0; i < arenaPages; ++i)
    if (vsmmu::walk(t, layout.base + 4096 * i) != (layout.mapped(i) ? pages[i] : 0))
      return false;
  const uint64_t end = uint64_t(layout.base) + 4096ull * arenaPages;
  return layout.base - kArenaBase + apertureBytes < backingBytes || vsmmu::walk(t, uint32_t(end)) == 0;
}
} // namespace session
} // namespace pianovideo
