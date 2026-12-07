#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Drive the cursor swap path (slot roles -> pipeline -> runCursorJob) and its plane counters on host doubles."""
from pathlib import Path
import os
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / 'NativeGopDisplay.cpp').read_text()
method = 'bool NativeGopDisplay::runCursorJob('
start = driver.index(method)
body = driver[start:driver.index('\n}', start) + 2]
main = r'''
using namespace gopcompose;
// One swap through the role mapping and the pipeline, then the copy thread's cursor step for it.
static bool present(NativeGopDisplay &d, LayerRoles &roles, Pipeline &pipe, const SwapLayers &in, const SlotKind kinds[kLayers],
                    Job *presented = nullptr)
{
  LayerChange change;
  const auto job = pipe.swapJob(roles.resolve(in, kinds, &pipe.layers), true, 1, true, &change);
  if (presented) *presented = job;
  if (job.kind == Job::kNone) return false;
  Overlay o{};
  auto *glyph = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
  if (glyph) {
    o.visible = true;
    o.x = job.x1;
    o.y = job.y1;
    o.glyph = {0, 0, int32_t(glyph->width), int32_t(glyph->height)};
  }
  const Rect onPanel = glyph ? Rect{job.x1, job.y1, int32_t(glyph->width), int32_t(glyph->height)} : Rect{};
  bool flipped = false;
  return d.runCursorJob(job, static_cast<IOSurface *>(const_cast<void *>(job.base)), glyph, o, onPanel, true, flipped);
}

int main()
{
  NativeGopDisplay d;
  LayerRoles roles;
  Pipeline pipe;
  IOSurface desktop{.format = 'BGRA', .width = 3200, .height = 2136, .rowBytes = 12800}, desktop2 = desktop;
  IOSurface arrow, beam;
  IOSurface lossless{.format = '&BGA', .width = 3200, .height = 2136, .rowBytes = 12800}, video{.format = '420v', .width = 3200, .height = 2136};
  auto kindsOf = [](const SwapLayers &s, SlotKind *k) {
    for (unsigned i = 0; i < kLayers; ++i) {
      const auto *surface = static_cast<const IOSurface *>(s.surface[i]);
      k[i] = surface ? slotKind(i, surface->format, surface->width, surface->height, 3200, 2136) : SlotKind::none;
    }
  };
  auto swap = [&](const SwapLayers &s) {
    SlotKind k[kLayers];
    kindsOf(s, k);
    return present(d, roles, pipe, s, k);
  };
  // The base frame with the cursor (0x3), then 120 pointer moves as cursor-only swaps (0x2): one DMA4 flush each, 119 moves
  // after the first show, the desktop flipped once and never recomposed for the pointer.
  assert(swap({.mask = 0x3, .surface = {&desktop, &arrow}, .x1 = 10, .y1 = 10, .dirty = {}}));
  assert(d.fPlaneSwaps == 1 && d.fPlaneMoves == 0 && d.fPlaneSurfaceChanges == 1 && d.fPanel.flipped && d.dpu.calls[0].flipFrame);
  for (int i = 1; i <= 120; ++i)
    assert(swap({.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 10 + i, .y1 = 10 + 2 * i, .dirty = {}}));
  assert(d.fPlaneSwaps == 121 && d.fPlaneMoves == 120 && d.fPlaneSurfaceChanges == 1);
  for (size_t i = 1; i < d.dpu.calls.size(); ++i) assert(!d.dpu.calls[i].flipFrame);
  // A glyph change (I-beam) is a new surface, not a move; a redraw of the same glyph a new seed.
  assert(swap({.mask = 0x2, .surface = {nullptr, &beam}, .x1 = 130, .y1 = 250, .dirty = {}}));
  beam.seed = 2;
  assert(swap({.mask = 0x2, .surface = {nullptr, &beam}, .x1 = 130, .y1 = 250, .dirty = {}}));
  assert(d.fPlaneSurfaceChanges == 2 && d.fPlaneSeedChanges == 1 && d.fPlaneMoves == 120);
  // Swap 1952's shape: slot 0 cleared, the '&BGA' desktop on slot 1, video on slot 2. The desktop is flipped as the base, the
  // DMA4 plane hides (never handed the desktop), nothing goes black.
  const size_t before = d.dpu.calls.size();
  assert(swap({.mask = 0x7, .surface = {nullptr, &lossless, &video}, .dirty = {}}));
  assert(d.dpu.calls.size() == before + 1 && d.dpu.calls.back().flipFrame && d.dpu.calls.back().frame.surface == &lossless &&
         !d.dpu.calls.back().glyph.surface && !d.fCursorPlaneShown);
  // The desktop returns to slot 0 with the pointer on slot 1: moves resume.
  assert(swap({.mask = 0x3, .surface = {&desktop2, &arrow}, .x1 = 1, .y1 = 1, .dirty = {}}));
  assert(swap({.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 2, .y1 = 1, .dirty = {}}));
  assert(d.fPlaneMoves == 121 && d.fCursorPlaneShown);
  // The runtime switch off: the copy thread draws the pointer itself, the counters stay.
  gEnabled = false;
  const auto swaps = d.fPlaneSwaps;
  assert(!swap({.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 3, .y1 = 1, .dirty = {}}));
  assert(d.fPlaneSwaps == swaps);
  for (unsigned r = 0; r < unsigned(PianoDpuCursorResult::count); ++r) assert(!d.refusals[r]);
  gEnabled = true;

  // A real DMA4 route refusal takes the same automatic fallback: no plane counter advances, the current job becomes a full
  // single-plane composition with the pointer baked in, and the boot framebuffer returns to the panel.
  const SwapLayers refusedSwap{.mask = 0x2, .surface = {nullptr, &arrow}, .x1 = 4, .y1 = 1, .dirty = {}};
  SlotKind refusedKinds[kLayers];
  kindsOf(refusedSwap, refusedKinds);
  Job refusedJob;
  d.dpu.refuseNext = true;
  assert(!present(d, roles, pipe, refusedSwap, refusedKinds, &refusedJob));
  assert(d.refusals[unsigned(PianoDpuCursorResult::route)] == 1 && d.fPlaneSwaps == swaps);
  const Rect refusedCursor{4, 1, 128, 128};
  const auto fallback = planJob(d.fPanel, refusedJob, refusedCursor, Rect{0, 0, 3200, 2136});
  assert(fallback.full && fallback.cursorForced && fallback.bootBack && !fallback.tryFlip);
  commitJob(d.fPanel, fallback, false, refusedCursor);
  assert(!d.fPanel.flipped && d.fPanel.current && !d.fPanel.cursor.empty());

  // Review agy Diff B P1: a detached non-BGRA surface on slot 1 (video) is not the cursor.
  assert(slotKind(1, '420v', 1920, 1080, 3200, 2136) == SlotKind::other);
  assert(slotKind(1, 'RGhA', 64, 64, 3200, 2136) == SlotKind::other);
  assert(slotKind(1, kFormatBGRA, 128, 128, 3200, 2136) == SlotKind::cursor);
  {
    LayerRoles r;
    IOSurface clip{.format = '420v', .width = 1920, .height = 1080};
    SwapLayers s{.mask = 0x3, .surface = {&desktop, &clip}, .dirty = {}};
    SlotKind k[kLayers];
    kindsOf(s, k);
    const auto out = r.resolve(s, k);
    assert(out.surface[0] == &desktop && !out.surface[1]);
  }

  // Role resolution is by format and geometry, not CA's slot number: base and glyph may arrive reversed, and a glyph on a
  // high slot is still the pointer. A small non-BGRA surface is never promoted over the real desktop.
  {
    LayerRoles r;
    const SwapLayers reversed{.mask = 0x3, .surface = {&arrow, &desktop}, .x1 = 19, .y1 = 21, .dirty = {},
                              .destination = {{5, 6, 128, 128}}, .geometryMask = 1};
    SlotKind k[kLayers];
    kindsOf(reversed, k);
    const auto out = r.resolve(reversed, k);
    assert(k[0] == SlotKind::cursor && k[1] == SlotKind::base && r.baseSlot == 1);
    assert((out.mask & 3) == 3 && out.surface[0] == &desktop && out.surface[1] == &arrow && out.x1 == 5 && out.y1 == 6);
    const SwapLayers highGlyph{.mask = 0x4, .surface = {nullptr, nullptr, &beam}, .dirty = {},
                               .destination = {{}, {}, {22, 23, 128, 128}}, .geometryMask = 4};
    kindsOf(highGlyph, k);
    const auto high = r.resolve(highGlyph, k);
    assert(k[2] == SlotKind::cursor && (high.mask & 2) && high.surface[1] == &beam && high.x1 == 22 && high.y1 == 23);
    const SwapLayers wrongVideo{.mask = 0x3, .surface = {&video, &desktop2}, .dirty = {}};
    kindsOf(wrongVideo, k);
    const auto safe = r.resolve(wrongVideo, k);
    assert(k[0] == SlotKind::other && k[1] == SlotKind::base && safe.surface[0] == &desktop2);
  }

  // A desktop delivered before its slot becomes active is retained, then promoted when the old base clears. No third swap or
  // later B frame is required; the second swap must produce a full job for B with balanced taken/released references.
  {
    LayerRoles r;
    Pipeline p;
    IOSurface a{.format = 'BGRA', .width = 3200, .height = 2136, .rowBytes = 12800}, b = a;
    SlotKind k[kLayers];
    LayerChange change;
    const SwapLayers first{.mask = 0x1, .surface = {&a}, .dirty = {}};
    kindsOf(first, k);
    auto job = p.swapJob(r.resolve(first, k, &p.layers, 1), true, 1, true, &change);
    assert(job.kind == Job::kFull && job.base == &a && r.baseSlot == 0);
    const SwapLayers deliverB{.mask = 0x2, .surface = {nullptr, &b}, .dirty = {}};
    kindsOf(deliverB, k);
    job = p.swapJob(r.resolve(deliverB, k, &p.layers, 0), true, 1, true, &change);
    assert(job.kind == Job::kNone && r.baseSlot == 0 && p.layers.surface[0] == &a && p.layers.surface[2] == &b &&
           change.taken[2] == &b && !(uint8_t(r.kind[1]) & LayerRoles::kReady) && r.readyRoles() == 1 &&
           "the inactive desktop must be retained even though it is not shown yet");
    const SwapLayers clearA{.mask = 0x1, .surface = {}, .dirty = {}};
    kindsOf(clearA, k);
    job = p.swapJob(r.resolve(clearA, k, &p.layers, 2), true, 1, true, &change);
    assert(job.kind == Job::kFull && job.base == &b && p.layers.surface[0] == &b && r.baseSlot == 1 && r.readyRoles() == 1);
    assert(change.base && change.taken[0] == &b && change.released[0] == &a && change.released[2] == &b);
  }

  // Review agy Diff B P0: direct scanout must judge the role view, not CA's raw slots. Swap 1952 (slot 0 cleared, desktop on
  // slot 1, video on slot 2, family ready bits 0x6): the raw view is an unsupported layout (runDirectJob dropped the swap) and
  // names no source for the job's base (directSourcesCurrent false: native recovery retried forever).
  {
    LayerRoles r;
    const SwapLayers s{.mask = 0x7, .surface = {nullptr, &lossless, &video}, .dirty = {}};
    SlotKind k[kLayers];
    kindsOf(s, k);
    SwapLayers view = r.resolve(s, k);
    view.mask &= 3u;   // as program_hardware_gated: slots 2 and 3 are not part of the scanout view
    uint8_t rawActive = 0, active = 0, ready = 0;
    for (unsigned i = 0; i < kLayers; ++i)
      if (s.surface[i]) rawActive |= 1u << i;
    assert(!gopdirect::supportedShadow(rawActive, false) && "the raw slots are what dropped the swap");
    assert(rawActive == 0x6 && !s.surface[0]);
    const uint8_t changes = trackDirectSlots(view, roleReadySlots(0x6, r.baseSlot, r.cursorSlot()), true, active, ready);
    assert(changes == 1 && active == 1 && ready == 1 && "an unmasked slot-2 pointer must not poison direct state");
    assert(gopdirect::supportedShadow(active, view.surface[1] != nullptr));
    assert(view.surface[0] == &lossless && "the scanout source of layer 0 is the composed desktop");
    assert(roleReadySlots(0x6, r.baseSlot, r.cursorSlot()) == 0x1 && roleReadySlots(0x3, 1, 0) == 0x3 &&
           roleReadySlots(0x1, 0) == 0x1 && roleReadySlots(0x5, 2) == 0x1);
    // Clearing only the video cannot leave its high active/ready bits behind; an ordinary desktop swap then remains supported.
    const SwapLayers clearVideo{.mask = 0x4, .surface = {}, .dirty = {}};
    kindsOf(clearVideo, k);
    view = r.resolve(clearVideo, k);
    view.mask &= 3u;
    trackDirectSlots(view, roleReadySlots(0, r.baseSlot, r.cursorSlot()), true, active, ready);
    assert(active == 1 && ready == 1);
    const SwapLayers ordinary{.mask = 0x3, .surface = {&desktop2, &arrow}, .x1 = 7, .y1 = 8, .dirty = {}};
    kindsOf(ordinary, k);
    view = r.resolve(ordinary, k);
    view.mask &= 3u;
    trackDirectSlots(view, roleReadySlots(0x3, r.baseSlot, r.cursorSlot()), true, active, ready);
    assert(active == 3 && ready == 3 && gopdirect::supportedShadow(active, true));
    // With detached YUV refused by the published capabilities, a video-only follow-up reaches the driver as a new composed RGB
    // base on slot 0. It is a full presentation job, not an ignored reference-only update on slot 2.
    const SwapLayers videoOnly{.mask = 0x1, .surface = {&lossless}, .dirty = {}};
    kindsOf(videoOnly, k);
    auto next = r.resolve(videoOnly, k, nullptr, 1);
    next.mask &= 3u;
    LayerChange videoChange;
    Pipeline videoPipe;
    const auto videoJob = videoPipe.swapJob(next, true, 1, true, &videoChange);
    assert((next.mask & 1) && next.surface[0] == &lossless && videoJob.kind == Job::kFull && videoChange.base);
    // The driver's wiring of that view (masks, ready bits, sources, no handoff of a promoted or covered desktop).
    const std::string driver = DRIVER_SOURCE;
    for (const char *needle : {"trackDirectSlots(scanoutView, readySlots, roleMapped, fDirectSlots, fDirectReadySlots)",
                               "static_cast<const IOSurface *>(scanoutView.surface[i])",
                               "job.base && !fRoles.baseSlot && !detachedOther"})
      assert(driver.find(needle) != std::string::npos);
    assert(driver.find("composedJob = composed;   // retain pending/high-slot references") < driver.find("composed.mask &= 3u;") &&
           "production must retain pending surfaces before stripping the direct view's high mask bits");
  }
  std::puts("NativeGopDisplay cursor path: 120 cursor-only moves -> 120 plane_moves, glyph/seed changes, DMA4-refusal composition fallback, swap-1952 desktop on slot 1, slot-1 video not a cursor, role scanout view passed");
}
'''
with tempfile.TemporaryDirectory() as temp:
    source = Path(temp) / 'cursor_path.cpp'
    source.write_text('#include "cursor_path_fixture.h"\n#include <string>\n#define DRIVER_SOURCE R"DRV(' + driver[driver.index('void NativeGopDisplay::program_hardware_gated()'):driver.index('void NativeGopDisplay::program_hardware_gated()') + 20000] + ')DRV"\n' + body + main)
    binary = source.with_suffix('')
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', tests,
                    source, '-o', binary], check=True)
    subprocess.run([binary], check=True)
