// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "DpuOverlayPlan.h"

namespace pianodpu::scaler {

// SM8750 VIG QSEED3 v3.4 and SSPP rect-0 software pixel extension.
constexpr uint32_t kBlock = 0xa00, kMode = kBlock + 0x04;
constexpr uint32_t kStepX = kBlock + 0x10, kStepY = kBlock + 0x14;
constexpr uint32_t kPreload = kBlock + 0x20;
constexpr uint32_t kEnabled = 1u, kPixelExtensionOverride = 1u << 31;
constexpr uint32_t kRgbBilinear8 = (1u << 31) | (3u << 16) | (1u << 14) | kEnabled;
constexpr unsigned kPhaseBits = 21;
constexpr uint32_t phaseStep(uint32_t src, uint32_t dst)
{
  return uint32_t((uint64_t(src) << kPhaseBits) / dst);
}

// Layout order keeps the mode word last. Reading the same set saves the
// firmware state verbatim before any scaled presentation changes it.
constexpr uint32_t kRegisters[] = {
  kSrcSize, kSrcXy, kOutSize, kOutXy,
  0x100, 0x104, 0x108, 0x110, 0x114, 0x118, 0x120, 0x124, 0x128,
  kOpMode,
  kBlock + 0x90, kBlock + 0x94, kBlock + 0x98, kBlock + 0x9c,
  kStepX, kStepY, kBlock + 0x18, kBlock + 0x1c,
  kPreload, kBlock + 0x40, kBlock + 0x44, kBlock + 0x48, kMode,
};
constexpr unsigned kRegisterCount = sizeof kRegisters / sizeof kRegisters[0];
struct Registers {
  uint32_t value[kRegisterCount] = {};
  constexpr bool operator==(const Registers &) const = default;
};

struct Snapshot {
  bool active = false;
  uint32_t stride = 0;
  struct Pipe {
    uint32_t srcSize, srcXY, outSize, outXY, mode, xStep, yStep, preload;
  } pipe[2] = {};
};

constexpr Registers rgb(overlay::PipeRect rect, uint32_t opMode)
{
  const uint32_t src = rect.srcSize(), out = rect.outSize();
  const uint32_t x = phaseStep(uint32_t(rect.src.w), uint32_t(rect.dst.w));
  const uint32_t y = phaseStep(uint32_t(rect.src.h), uint32_t(rect.dst.h));
  // Integer origins, RGB without subsampling, 4/2 preload, no LUT upload
  // or detail enhancement. Pixel extension requests exactly the source.
  return {{src, rect.srcXY(), out, rect.outXY(),
           0, 0, src, 0, 0, src, 0, 0, src, opMode | kPixelExtensionOverride,
           0, 0, 0, 0, x, y, x, y, 0x02040204, src, src, out, kRgbBilinear8}};
}

template<class Hw>
Registers read(Hw &hw, unsigned pipe)
{
  Registers result;
  const uint64_t base = kMdp + kPipes[pipe].base;
  for (unsigned i = 0; i < kRegisterCount; ++i)
    result.value[i] = hw.rd(base + kRegisters[i]);
  return result;
}

template<class Hw>
void write(Hw &hw, unsigned pipe, const Registers &values)
{
  const uint64_t base = kMdp + kPipes[pipe].base;
  for (unsigned i = 0; i < kRegisterCount; ++i)
    hw.wr(base + kRegisters[i], values.value[i]);
}

} // namespace pianodpu::scaler
