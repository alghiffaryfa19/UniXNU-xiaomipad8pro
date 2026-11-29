// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Direct output (VideoDirect.h): the pixel buffer attributes that make CoreVideo allocate the VPU's linear layout. No
// dependencies: the VideoToolbox endpoint and its host tests include it alone.
// Checked against CoreVideo on a Mac (27.2.1; the same call reproduces the tablet's 27.3 layout for today's attributes):
//   3840x2160 x420, BytesPerRowAlignment 256, PlaneAlignment 4096, ExtendedPixelsBottom 16
//     -> plane 0 at 4096, 7680 bytes a row; plane 1 at 4096 + 7680 x 2176; allocation 25073536
//   today (64 / 256 / none) -> plane 0 at 512, plane 1 at 512 + 7680 x 2160: not the VPU's layout, copied.
#pragma once
#include <stdint.h>

namespace pianovideo
{
namespace session
{
struct DirectAttributes {
  uint32_t bytesPerRowAlignment = 0, planeAlignment = 0, extendedPixelsBottom = 0;
};
// The pixel buffer attributes that make CoreVideo allocate the VPU's layout for an active width x height picture.
inline DirectAttributes directAttributes(uint32_t height, uint32_t depth)
{
  DirectAttributes a;
  a.bytesPerRowAlignment = depth == 10 ? 256 : 128;
  a.planeAlignment = 4096;
  a.extendedPixelsBottom = ((height + 31) & ~31u) - height;
  return a;
}

} // namespace session
} // namespace pianovideo
