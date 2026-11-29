// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of CameraPix.h: the pixel path's geometry, buffer slots and register plan against values worked out by hand from
// the register formats (private/host-checks/20261129-cam-full/ANALYSIS.md section 6).
#include <cassert>
#include <cstdio>
#include <cstring>
#include "CameraPix.h"

using namespace pianocamera::pix;

static const Write *find(const Write *w, unsigned n, uint32_t off, unsigned nth = 0)
{
  for (unsigned i = 0; i < n; ++i)
    if (w[i].off == off && !nth--) return &w[i];
  return nullptr;
}

int main()
{
  Geometry rear, front, g;
  // Rear binned 4:3 -> 1080p: scale to 1920x1446 (ratio 2.125), crop 1080 lines from an even offset.
  assert(plan(4080, 3072, 1920, 1080, rear));
  assert(rear.scaleW == 1920 && rear.scaleH == 1446 && rear.cropX == 0 && rear.cropY == 182);
  assert(rear.stride == 1920 && rear.yBytes == 2073600 && rear.cBytes == 1036800 && rear.frameBytes == 3110400);
  // Front binned 16:9 -> 1080p: exactly 1.7, no crop.
  assert(plan(3264, 1836, 1920, 1080, front));
  assert(front.scaleW == 1920 && front.scaleH == 1080 && !front.cropX && !front.cropY);
  // The sizes Ubuntu runs (4:3, 1920x1440) and 720p.
  assert(plan(4080, 3072, 1920, 1440, g) && g.scaleH == 1446 && g.cropY == 2);
  assert(plan(3264, 2448, 1920, 1440, g) && g.scaleH == 1440 && g.cropY == 0);
  assert(plan(4080, 3072, 1280, 720, g) && g.scaleW == 1280 && g.scaleH == 964 && g.cropY == 122);
  // A source wider than the output aspect: fit the height, crop the sides.
  assert(plan(3264, 1836, 640, 480, g) && g.scaleH == 480 && g.scaleW == 854 && g.cropX == 106);
  // Refused: wider than the proven FD output, upscaling, odd sizes, the full-resolution modes (BDS2 needed).
  assert(!plan(4080, 3072, 3840, 2160, g));
  assert(!plan(1280, 720, 1920, 1080, g));
  assert(!plan(4080, 3072, 1918, 1080, g));
  assert(!plan(8160, 6144, 1920, 1080, g));
  assert(!plan(0, 0, 0, 0, g));

  // Five 1080p NV12 frames fit today's 16 MiB reserve behind its 256 KiB guard; one RAW10 frame filled it.
  assert(frameSlotBytes(rear) == 3112960);
  assert(frameSlots(rear, 16u << 20, 256u << 10) == 5);
  assert(frameSlots(rear, 256u << 10, 256u << 10) == 0);
  uint32_t y = 0, c = 0;
  assert(frameAddr(rear, 0x10000000, 1, y, c) && y == (0x10000000u + 3112960u) >> 8 && c == (0x10000000u + 3112960u + 2073600u) >> 8);
  assert(!frameAddr(rear, 0x10000080, 0, y, c));

  // Fixed-point words.
  assert(mndsStep(4080, 1920) == 0xc0440000u);          // 2.125 in Q21, range 3
  assert(mndsStep(4080, 960) == 0xc0880000u);           // chroma: 4.25
  assert(mndsStep(3072, 1446) == (0xc0000000u | 4455360u));
  assert(mndsStep(4080, 120) >> 30 == 1 && mndsStep(4080, 200) >> 30 == 2 && mndsStep(8000, 100) >> 30 == 0);
  assert(wbGain(1024, 1024) == 68 && wbGain(2048, 1024) == 136 && wbGain(1024, 8192) == 544);
  assert(wbGain(1u << 20, 1u << 20) == 0x7fff);
  assert(kSrgb[0] == 0 && kSrgb[1] == 135 && kSrgb[32] == 752 && kSrgb[64] == 1023);
  for (unsigned i = 0; i < kGlutEntries; ++i) assert(kSrgb[i] < kSrgb[i + 1] && kSrgb[i + 1] - kSrgb[i] < 0x400);
  assert(glutEntry(0, 0) == 135u << 10);
  assert(tone(0, 256) == 0 && tone(64, 256) == 1023 && tone(1, 256) < kSrgb[1] && tone(63, 256) > kSrgb[63]);
  assert(ippCfg0(false) == 0x002b2260u && ippCfg0(true) == 0x802b2260u);

  // CSID IPP: the rear's GRBG and the front's BGGR.
  Write ipp[kCsidIppWrites];
  assert(csidIpp(1, ipp) == kCsidIppWrites);
  assert(find(ipp, kCsidIppWrites, kCsidIppCamifFrameCfg)->val == 1u << 24);
  assert(find(ipp, kCsidIppWrites, kCsidIppPixStore)->val == 9 && find(ipp, kCsidIppWrites, kCsidIppCompCfg0)->val == 0x11);
  csidIpp(3, ipp);
  assert(find(ipp, kCsidIppWrites, kCsidIppCamifFrameCfg)->val == 2u << 24);

  // The start program: identity colour, unity gains.
  static Write w[kStartWrites];
  Controls ctl;
  const unsigned n = start(rear, ctl, w);
  assert(n == kStartWrites && n == 308);
  assert(w[0].off == 0x808 && w[0].val == 0x7ffffff && w[1].off == 0x928 && w[2].off == 0x924);
  for (unsigned i = 0; i < n; ++i) assert(!(w[i].off & 3) && w[i].off >= 0x800 && w[i].off < 0x10000);
  assert(find(w, n, kWbGainG)->val == 68 && find(w, n, kWbGainB)->val == 68 && find(w, n, kWbGainR)->val == 68);
  assert(find(w, n, kWbOffset)->val == 1024 && find(w, n, kWbOffset + 12)->val == 0);
  // BT.601 full range, inputs (G, B, R): Y = 601 G + 117 B + 306 R; Cb = -339 G + 512 B - 173 R; Cr = -429 G - 83 B + 512 R.
  assert(find(w, n, 0x6d68)->val == 0x00750259u && find(w, n, 0x6d6c)->val == 0x132);
  assert(find(w, n, 0x6d80)->val == 0x02001eadu && find(w, n, 0x6d84)->val == 0x1f53);
  assert(find(w, n, 0x6d98)->val == 0x1fad1e53u && find(w, n, 0x6d9c)->val == 0x200);
  assert(find(w, n, 0x6d70)->val == 0 && find(w, n, 0x6d88)->val == 0x200 && find(w, n, 0x6da0)->val == 0x200 &&
         find(w, n, 0x6d7c)->val == 0x3ff && find(w, n, 0x6dac)->val == 0x3ff);
  // Gamma: three tables of 64 entries through the DMI port, then enabled.
  unsigned dmi = 0;
  for (unsigned i = 0; i < n; ++i) dmi += w[i].off == kGlutDmiData;
  assert(dmi == 192 && find(w, n, kGlutDmiSel, 2)->val == 3 && find(w, n, kGlutDmiSel, 3)->val == 0 && find(w, n, kGlutEn)->val == 1);
  // Scalers and crop.
  assert(find(w, n, kMndsY + 0x68)->val == (4079u << 16 | 3071u) && find(w, n, kMndsY + 0x6c)->val == 0xc0440000u);
  assert(find(w, n, kMndsC + 0x6c)->val == 0xc0880000u && find(w, n, kMndsC + 0x74)->val == mndsStep(3072, 723));
  assert(find(w, n, kCrcY + 0x68)->val == (182u << 16 | 1261u) && find(w, n, kCrcY + 0x6c)->val == 1919u);
  assert(find(w, n, kCrcC + 0x68)->val == (91u << 16 | 630u) && find(w, n, kCrcC + 0x6c)->val == 959u);
  // Write masters 7 (Y) and 8 (C), line mode, hardware context 0; the enable is each one's last word.
  assert(find(w, n, 0x140c)->val == (1080u << 16 | 1920u) && find(w, n, 0x1408)->val == 8100 && find(w, n, 0x1400)->val == 1);
  assert(find(w, n, 0x150c)->val == (540u << 16 | 1920u) && find(w, n, 0x1508)->val == 4050 && find(w, n, 0x1518)->val == 3);
  assert(w[n - 1].off == 0x1500 && w[n - 1].val == 1);

  // No scaling (a same-size request): both scalers written off, the rest unchanged.
  assert(plan(1920, 1080, 1920, 1080, g));
  const unsigned m = start(g, ctl, w);
  assert(m == 308 - 18 && find(w, m, kMndsY + 0x60)->val == 0 && !find(w, m, kMndsY + 0x6c));

  // Controls: red/blue/digital gain, saturation 0 (grey: zero chroma rows), a camera matrix (Ubuntu's rear mean).
  Write u[kUpdateWrites];
  Controls warm;
  warm.redGain = 2048;
  warm.blueGain = 1536;
  warm.digitalGain = 2048;
  warm.saturation = 0;
  assert(update(warm, u) == kUpdateWrites);
  assert(find(u, kUpdateWrites, kWbGainG)->val == 136 && find(u, kUpdateWrites, kWbGainR)->val == 272 &&
         find(u, kUpdateWrites, kWbGainB)->val == 204);
  assert(find(u, kUpdateWrites, 0x6d80)->val == 0 && find(u, kUpdateWrites, 0x6d9c)->val == 0);
  Controls matrix;
  const int32_t rearCcm[9] = {1732, -667, -40, -230, 1337, -82, -93, -989, 2106};
  memcpy(matrix.ccm, rearCcm, sizeof rearCcm);
  update(matrix, u);
  // Y row: R 306*1732 + 601*-230 + 117*-93 = 380881 -> 372; G 306*-667 + 601*1337 + 117*-989 = 483722 -> 472;
  // B 306*-40 + 601*-82 + 117*2106 = 184880 -> 181 (each / 1024, rounded).
  assert(find(u, kUpdateWrites, 0x6d68)->val == (181u << 16 | 472u) && find(u, kUpdateWrites, 0x6d6c)->val == 372);
  puts("camera_pix_host: OK");
  return 0;
}
