// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host doubles for NativeGopDisplay::runCursorJob (test_gop_cursor_path.py): the cursor swap path from the family's slots
// (GopLayerRoles.h) through the pipeline (GopCompose.h) to the DMA4 request and the plane_swaps/plane_moves counters.
#pragma once
#include "../GopCompose.h"
#include "../GopLayerRoles.h"
#include "../GopDirectScanout.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

#define OSSafeReleaseNULL(p) ((p) = nullptr)
using gopcompose::Rect;
struct IOMemoryDescriptor {
  void retain() {}
};
struct IOSurface {
  uint32_t format = 'BGRA';
  uint64_t width = 128, height = 128, rowBytes = 512;
  uint32_t seed = 1;
  IOMemoryDescriptor memory;
};
uint32_t ioSurfacePlaneCount(const IOSurface *) { return 0; }
uint32_t ioSurfacePixelFormat(const IOSurface *s) { return s->format; }
IOMemoryDescriptor *ioSurfaceMemory(IOSurface *s) { return &s->memory; }
uint64_t ioSurfacePlaneOffset(const IOSurface *, unsigned) { return 0; }
uint64_t ioSurfaceBaseOffset(const IOSurface *) { return 0; }
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *s, unsigned) { return s->rowBytes; }
uint64_t ioSurfaceBytesPerRow(const IOSurface *s) { return s->rowBytes; }
bool ioSurfaceLinear(const IOSurface *, uint32_t) { return true; }
uint64_t ioSurfaceWidth(const IOSurface *s) { return s->width; }
uint64_t ioSurfaceHeight(const IOSurface *s) { return s->height; }
uint32_t ioSurfaceUnlockSeed(const IOSurface *s) { return s->seed; }
struct IOLock {};
IOLock *gCursorPlaneLock;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
bool gEnabled = true;
bool cursorPlaneEnabled() { return gEnabled; }
uint64_t mach_absolute_time() { return 1; }

struct DpuModel {   // PianoDpu's DMA4 answer: a flush per shown request, a move when the origin changes, a new surface/seed
  std::vector<PianoDpuCursorRequest> calls;
  const void *surface = nullptr;
  uint32_t seed = 0;
  int32_t x = 0, y = 0;
  bool visible = false;
  bool refuseNext = false;   // one DPU route refusal: NativeGopDisplay must compose the cursor into the desktop
};

struct NativeGopDisplay {
  using Job = gopcompose::Job;
  unsigned fCursorMode = 1;
  bool fCursorPlaneShown = false, fCursorDisplayOff = false, fRelbufInfo = false;
  uint64_t fScaledPixels = 0, fRelbufInfoLatch = 0, fLosslessFlips = 0;
  uint64_t fPlaneSwaps = 0, fPlaneMoves = 0, fPlaneSurfaceChanges = 0, fPlaneSeedChanges = 0;
  uint32_t fPlaneCacheMode = 0;
  unsigned refusals[unsigned(PianoDpuCursorResult::count)] = {};
  gopcompose::PanelState fPanel;
  DpuModel dpu;
  IOMemoryDescriptor frameMemory;
  IOMemoryDescriptor *fillFlip(IOSurface *base, PianoDpuFlipRequest &r, bool &normalized)
  {
    normalized = false;
    r.surface = base;
    r.width = base->width;
    r.height = base->height;
    r.format = base->format;
    return &frameMemory;
  }
  bool callCursor(PianoDpuCursorRequest &c)
  {
    assert(!c.glyph.surface || (c.glyph.width <= 128 && c.glyph.height <= 128 && "a desktop is never sent as the DMA4 glyph"));
    dpu.calls.push_back(c);
    if (dpu.refuseNext) {
      dpu.refuseNext = false;
      c.result = PianoDpuCursorResult::route;
      return false;
    }
    c.result = PianoDpuCursorResult::shown;
    c.flushed = true;
    const bool show = c.glyph.surface != nullptr;
    c.moved = show && dpu.visible && (c.x != dpu.x || c.y != dpu.y);
    c.newSurface = show && c.glyph.surface != dpu.surface;
    c.newSeed = show && !c.newSurface && c.glyphSeed != dpu.seed;
    dpu.visible = show;
    if (show) {
      dpu.surface = c.glyph.surface;
      dpu.seed = c.glyphSeed;
      dpu.x = c.x;
      dpu.y = c.y;
    }
    return true;
  }
  void cursorRefusal(PianoDpuCursorResult r) { ++refusals[unsigned(r)]; }
  bool runCursorJob(const Job &job, IOSurface *base, IOSurface *glyph, const gopcompose::Overlay &o, const Rect &onPanel,
                    bool covered, bool &flipped);
};
