// SPDX-License-Identifier: GPL-2.0-or-later
// c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -I .. dpu_overlay_plan_host.cpp -o /tmp/dpu_overlay_plan_host && /tmp/dpu_overlay_plan_host
#include "DpuOverlayPlan.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace pianodpu::overlay;

static void assertLegacy(const Plan &p, unsigned lm, uint32_t layer, uint32_t ext = 0, uint32_t ext2 = 0)
{
  const auto words = legacyLayers(p, lm);
  assert(words.word[0] == layer && words.word[1] == ext && words.word[2] == ext2);
  assert(words.word[3] == 0 && words.word[4] == 0);
}

static void registers()
{
  constexpr Topology stageOne{true, 1};  // foreground register index 0, above border
  constexpr Plan base = makePlan(stageOne);
  static_assert(base.ok && base.fetchActive == 0x30000 && base.pipeActive == 0x30000);
  static_assert(base.layerActive == 3 && base.flush == 0x200c3);
  static_assert(base.base[0].srcSize() == 0x08580640 && base.base[1].srcXY() == 1600);
  static_assert(base.base[1].outXY() == 1600 && base.base[1].outSize() == 0x08580640);
  static_assert(base.lm[0].opMode == 0 && base.lm[1].opMode == 0x80000000);
  assert(!makePlan({}).ok);
  assert(!makePlan({true, 12}).ok);
  for (unsigned lm = 0; lm < 2; ++lm) {
    assert(base.lm[lm].bgSource == 0xc0c0);
    assert(base.lm[lm].fg[0].source == 0x4140 && base.lm[lm].fg[0].op == 0x100);
    assert(base.lm[lm].fg[0].constAlpha == 0x03ff0000);
    assertLegacy(base, lm, 0x01000012);
  }

  constexpr Geometry across{{8, 10, 128, 64}, {1568, 24, 128, 64}, 256, 128};
  constexpr Plan dma = makePlan(stageOne, 0x3, &across);
  static_assert(dma.ok && dma.fetchActive == 0x30003 && dma.pipeActive == 0x30003 && dma.flush == 0x218c3);
  static_assert(dma.overlay[0].srcSize() == 0x00400020 && dma.overlay[1].srcSize() == 0x00400060);
  static_assert(dma.overlay[0].srcXY() == 0x000a0008 && dma.overlay[1].srcXY() == 0x000a0028);
  static_assert(dma.overlay[0].outXY() == 0x00180620 && dma.overlay[1].outXY() == 0x00180640);
  static_assert(dma.overlay[0].outSize() == 0x00400020 && dma.overlay[1].outSize() == 0x00400060);
  for (unsigned lm = 0; lm < 2; ++lm) {
    assert(dma.lm[lm].fg[1].source == 0x0100 && dma.lm[lm].fg[1].op == 0x600);
    assert(dma.lm[lm].fg[1].constAlpha == 0x03ff0000);
    assertLegacy(dma, lm, 0x016c0012);
  }

  const Plan dma23 = makePlan(stageOne, 0xd, &across);  // DMA1 held by another owner
  assert(dma23.ok && dma23.fetchActive == 0x3000c && dma23.flush == 0x030200c3);
  assert(dma23.lm[0].fg[1].source == 0x0302);
  assertLegacy(dma23, 0, 0x01000012, 0, 0x33);
  const Plan vig23 = makePlan(stageOne, 0xc0009, &across);  // free pipes from two different DMA pairs
  assert(vig23.ok && vig23.fetchActive == 0xf0000 && vig23.flush == 0x600c7);
  assert(vig23.lm[1].fg[1].source == 0x4342);
  assertLegacy(vig23, 1, 0x0d0000d2);
  assert(!makePlan(stageOne, 0x30039, &across).ok);

  const Geometry left{{8, 10, 128, 64}, {1472, 24, 128, 64}, 256, 128};
  const Plan leftOnly = makePlan(stageOne, 0x1, &left);
  assert(leftOnly.ok && leftOnly.fetchActive == 0x30001 && leftOnly.flush == 0x208c3);
  assert(leftOnly.overlay[0].used() && !leftOnly.overlay[1].used());
  assert(leftOnly.lm[0].fg[1].source == 0xc000 && leftOnly.lm[1].fg[1].source == 0xc0c0);
  assertLegacy(leftOnly, 0, 0x010c0012);
  assertLegacy(leftOnly, 1, 0x01000012);
  assert(!makePlan(stageOne, 0x2, &left).ok);
  const Geometry right{{8, 10, 128, 64}, {1600, 24, 128, 64}, 256, 128};
  const Plan rightOnly = makePlan(stageOne, 0x2, &right);
  assert(rightOnly.ok && rightOnly.fetchActive == 0x30002 && rightOnly.flush == 0x210c3);
  assert(!rightOnly.overlay[0].used() && rightOnly.overlay[1].srcXY() == 0x000a0008);
  assert(rightOnly.overlay[1].outXY() == 0x00180640);
  assert(rightOnly.lm[0].fg[1].source == 0xc0c0 && rightOnly.lm[1].fg[1].source == 0xc001);
  assertLegacy(rightOnly, 0, 0x01000012);
  assertLegacy(rightOnly, 1, 0x01600012);
  assert(!makePlan(stageOne, 0x1, &right).ok);

  const Plan background = makePlan({true, 0}, 0x3, &across);
  assert(background.ok && background.lm[0].bgSource == 0x4140 && background.lm[0].fg[0].source == 0x0100);
  const Plan bootLike = makePlan({true, 6}, 0x3, &across);  // surveyed foreground indices 5 and 6
  assert(bootLike.ok && bootLike.lm[1].fg[5].source == 0x4140 && bootLike.lm[1].fg[6].source == 0x0100);
  assertLegacy(bootLike, 0, 0x0100003f, 0x00050000);
  const Plan last = makePlan({true, 11});
  assert(last.ok && last.lm[0].fg[10].source == 0x4140);
  assertLegacy(last, 1, 0x01000024, 0x5);
  assert(!makePlan({true, 11}, 0x3, &across).ok);

  assert(transition(dma, base).flush == 0x218c3 && transition(dma, base).retiredFetch == 3);
  assert(transition(dma, rightOnly).retiredFetch == 1);
  assert(transition(dma, dma23).flush == 0x030218c3 && transition(dma, dma23).retiredFetch == 3);
  assert(transition(base, dma).retiredFetch == 0);
  assert(transition(dma, {}).flush == 0);
  assertLegacy(base, 2, 0);
}

static void allHorizontalIntervals()
{
  // Every allowed horizontal interval, including 2-pixel spans either side of the seam.
  for (int x = 0; x < 3200; x += 2) {
    for (int end = x + 2; end <= 3200; end += 2) {
      const Geometry g{{4, 2, end - x, 2}, {x, 2134, end - x, 2}, 3204, 4};
      const Plan p = makePlan({true, 0}, 3, &g);
      assert(p.ok && p.overlay[0].used() == (x < 1600) && p.overlay[1].used() == (end > 1600));
      int covered = x;
      uint32_t mask = 0x30000;
      for (unsigned side = 0; side < 2; ++side) {
        const auto &r = p.overlay[side];
        if (!r.used()) continue;
        assert(r.dst.x == covered && r.src.x == 4 + covered - x && r.src.w == r.dst.w);
        assert(r.src.y == 2 && r.dst.y == 2134 && r.src.h == 2 && r.dst.h == 2);
        assert(r.dst.x >= int(side) * 1600 && r.dst.right() <= int(side + 1) * 1600);
        assert(r.pipe == 4 + side);
        covered += r.dst.w;
        mask |= 1u << side;
      }
      assert(covered == end && p.fetchActive == mask && p.pipeActive == mask);
    }
  }
}

static void invalidGeometry()
{
  const Rect rect{0, 0, 64, 64};
  for (const Rect bad : {Rect{-2, 0, 64, 64}, Rect{0, 2080, 64, 64}, Rect{0, 0, 0, 64},
                        Rect{0, 0, 63, 64}, Rect{1, 0, 64, 64}, Rect{0, 0, 32, 64},
                        Rect{INT32_MAX, 0, INT32_MAX, 64}, Rect{0, 0, 64, INT32_MIN}}) {
    const Geometry src{bad, rect, 64, 64}, dst{rect, bad, 64, 64};
    assert(!makePlan({true, 0}, 3, &src).ok && !makePlan({true, 0}, 3, &dst).ok);
  }
}

static void scaledBase()
{
  constexpr Topology path{true, 6};
  const auto native = makePlan(path);
  assert(native.ok && !native.base[0].scaler && !native.base[1].scaler);
  for (const BaseSize size : {BaseSize{2700, 1800}, {3600, 2400}, {2701, 1801}, {3201, 2136}, {12800, 534}, {800, 8544}}) {
    const auto plan = makePlan(path, 0, nullptr, size);
    assert(plan.ok && scaledStride(size) && plan.flush == native.flush && plan.fetchActive == native.fetchActive);
    assert(plan.base[0].src.x == 0 && plan.base[0].src.w == int32_t(size.width / 2));
    assert(plan.base[0].src.right() == plan.base[1].src.x);
    assert(plan.base[1].src.right() == size.width);
    for (unsigned side = 0; side < 2; ++side) {
      const auto &rect = plan.base[side];
      assert(rect.pipe == side && rect.scaler && rect.src.bottom() == size.height);
      assert(rect.outSize() == native.base[side].outSize() && rect.outXY() == native.base[side].outXY());
      auto invalid = rect;
      invalid.pipe = 4;
      assert(!valid(invalid, size.width, size.height));
    }
  }
  const auto rect = baseRect(0, {2700, 1800});
  assert(!valid(PipeRect{rect.pipe, rect.src, rect.dst}, 2700, 1800));
  assert(!valid(PipeRect{0, {0, 0, int32_t(kVigMaxLineWidth + 1), 1000}, rect.dst, true}, 9000, 1800));
  for (const BaseSize invalid : {BaseSize{799, 534}, {800, 533}, {12801, 534}, {800, 8545}, {0, 1800},
                                 {UINT32_MAX, 1800}, {3200, 2136}})
    assert(!makePlan(path, 0, nullptr, invalid).ok && !scaledStride(invalid));
  assert(validBaseSize({12800, 8544}) && !scaledStride({12800, 8544}));
  assert(scaledStride({2700, 1800}) == 12800 && scaledStride({3600, 2400}) == 14464);
}

int main()
{
  registers();
  allHorizontalIntervals();
  invalidGeometry();
  scaledBase();
  std::puts("DPU overlay plan OK");
}
