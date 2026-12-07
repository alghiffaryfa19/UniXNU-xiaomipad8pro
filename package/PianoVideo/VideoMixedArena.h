// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include "VideoArena.h"
#include "../include/PianoExtraRam.h"

namespace pianovideo::session {

constexpr bool mixedArenaRequested(uint32_t master, uint32_t video, uint32_t hevc)
{
  return master == 1 && video == 1 && hevc == 1;
}

inline uint32_t mixedArenaLayout(Layout &layout)
{
  if (!layout.initHevc(kWideHevcWidth, kWideHevcCodedHeight, 8)) return 0;
  const uint32_t main = layout.arenaBytes();
  // The widest AVC layout (AVC-4K.md) shares the reservation, one session at a time: it must fit under the Main10 one.
  if (!layout.init(kWideAvcWidth, kWideAvcCodedHeight)) return 0;
  const uint32_t avc = layout.arenaBytes();
  if (!layout.initHevc(kWideHevcWidth, kWideHevcCodedHeight, 10)) return 0;
  const uint32_t main10 = layout.arenaBytes();
  if (!main || !main10 || !avc || main10 < main || main10 < avc) return 0;
  // Two independent equal apertures. A legacy AVC-only session still needs at
  // least 256 MiB; the widest single AVC layout must also fit either slot.
  const uint32_t dual = 2 * main10;
  return dual < kAvcArenaBytes || dual < 2 * avc ? 0 : dual;
}

// The dual 4K reservation: two Main10 3840x2176, eight-picture, one-scratch layouts rounded to 2 MiB. Either half also holds
// the widest AVC layout. Held means a level-6 boot reservation of at least this size, whatever backs it: XNU's window
// (piano-video-4k=1), the RAM16G mixed arena (region0 slabs + XNU), or region0 alone. extraBytes is the region0 part and never
// exceeds the whole. The 256 MiB legacy arena (and a mixed reservation that fell back to it) is not.
constexpr bool wideReservationHeld(uint32_t arenaBytes, uint32_t extraBytes)
{
  return arenaBytes >= kWideReservationBytes && extraBytes <= arenaBytes;
}

// The caller owns the returned slabs even if the managed allocation fails.
// It must unwind both staged owners before trying another reservation.
template <class Take, class Allocate>
bool allocateMixedArena(uint32_t bytes, unsigned freeSlabs, unsigned &slabs, Take take, Allocate allocate)
{
  if (!vsmmu::sessionTablePages(bytes)) return false;
  const unsigned wanted = bytes / pianoxram::kSlab;
  // Leave the golden 205 two-MiB slabs (410 MiB) to XNU in the wide reservation.
  constexpr unsigned maxExtra = kWideReservationBytes / pianoxram::kSlab - 205;
  const unsigned limit = wanted < maxExtra ? wanted : maxExtra;
  const unsigned extra = freeSlabs < limit ? freeSlabs : limit;
  if (extra && !take(extra)) return false;
  slabs = extra;
  const uint32_t managedBytes = bytes - extra * pianoxram::kSlab;
  return !managedBytes || allocate(managedBytes);
}

inline bool crossesArenaBoundary(const Buffer &buffer, uint32_t boundary)
{
  return buffer.off < boundary && boundary - buffer.off < buffer.size;
}

// Resolve the CPU alias independently before any writes. Sample both ends of
// each 4 KiB page, with all writes preceding reads so aliased pages fail.
// Return the first failing check for the boot report, or nullptr on success.
template <class Physical, class Sync>
const char *mixedAliasFailure(volatile uint64_t *alias, const uint64_t *pages, unsigned count, Physical physical, Sync sync,
                              int &failedPage, uint64_t &failedResolved)
{
  failedPage = -1;
  failedResolved = 0;
  for (unsigned i = 0; i < count; ++i) {
    const uint64_t resolved = physical(alias + i * 512);
    if (resolved != pages[i]) {
      failedResolved = resolved;
      failedPage = int(i);
      return "alias-translation";
    }
  }
  for (unsigned i = 0; i < count; ++i) {
    alias[i * 512] = pianoxram::patternAt(pages[i]);
    alias[i * 512 + 511] = pianoxram::patternAt(pages[i] + 4088);
  }
  sync();
  for (unsigned i = 0; i < count; ++i) {
    if (alias[i * 512] != pianoxram::patternAt(pages[i]) ||
        alias[i * 512 + 511] != pianoxram::patternAt(pages[i] + 4088)) {
      failedPage = int(i);
      failedResolved = pages[i]; // verified in the translation pass
      break;
    }
  }
  if (failedPage >= 0) {
    for (unsigned i = 0; i < count; ++i) {
      alias[i * 512] = 0;
      alias[i * 512 + 511] = 0;
    }
    sync();
    return "alias-pattern";
  }
  return nullptr;
}

} // namespace pianovideo::session
