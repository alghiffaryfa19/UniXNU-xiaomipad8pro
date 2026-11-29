// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of CameraPix.h: the pixel path's geometry, buffer slots and register plan against values worked out by hand from
// the register formats (the register plan of docs/drivers/camera.md section 4.6).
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

// The stream's own parts (CameraStream.h's pixel path uses them as they are): facts, slot rotation, metering, white balance.
static void streamParts()
{
  // ---- the stream's facts: both sensors' blocks and clocks, the CFA order per orientation.
  assert(kTfe[0].csid == 0x0ad27000 && kTfe[0].tfe == 0x0ac86000 && kTfe[1].csid == 0x0ad2a000 && kTfe[1].tfe == 0x0ac96000);
  assert(kTfe[0].pll == 0x3000 && kTfe[1].pll == 0x4000 && kTfe[0].rcg == 0x11018 && kTfe[1].rcg == 0x11098);
  assert(kTfe[0].branch[4] == kCamnocRtTfeMain[0] && kTfe[1].branch[4] == kCamnocRtTfeMain[1]);
  assert((kTfePllL & 0xffff) == 0x25 && kTfeRcgCfg == 0x601);
  // 19.2 MHz x (0x25 + 0x8777 / 65536) / 2 = 360.28 MHz, the reference's first TFE rate.
  const uint64_t tfeHz = 19200000ull * ((0x25ull << 16) + kTfePllAlpha) >> 17;
  assert(tfeHz > 360270000 && tfeHz < 360290000);
  assert(kIppCfa[kRearBayerByFlip[0]] == 1 && kIppCfa[kRearBayerByFlip[3]] == 3 && kRearBayerByFlip[3] == 2);

  // ---- slot rotation: one armed at a time, round robin, never a held slot, re-arm possible while the last frame is held.
  Slots slots;
  slots.reset(5);
  assert(slots.count() == 5 && slots.armed() == Slots::kNone && slots.complete() == Slots::kNone);
  assert(slots.arm() == 0 && slots.arm() == Slots::kNone && slots.armed() == 0);
  unsigned previous = Slots::kNone;
  for (unsigned i = 0; i < 23; ++i) {
    const unsigned done = slots.complete();          // BUF_DONE
    assert(done == i % 5 && slots.held(done) && slots.armed() == Slots::kNone);
    const unsigned next = slots.arm();               // the next target at once, the completed one still held
    assert(next == (i + 1) % 5 && next != done && !slots.held(next));
    if (previous != Slots::kNone) assert(!slots.held(previous));
    slots.release(done);                             // after the copy
    previous = done;
  }
  // A slow reader: with every other slot held, arming skips them; with all held nothing can be armed.
  slots.reset(3);
  assert(slots.arm() == 0 && slots.complete() == 0 && slots.arm() == 1 && slots.complete() == 1);
  assert(slots.arm() == 2 && slots.complete() == 2 && slots.arm() == Slots::kNone);
  slots.release(1);
  assert(slots.arm() == 1 && slots.complete() == 1);
  slots.release(7);                                  // out of range: ignored
  slots.reset(99);
  assert(slots.count() == Slots::kMax);

  // ---- the tone curve's inverse and the meter.
  static Linear lin;
  linearTable(0, lin);
  assert(lin.of[0] == 0 && lin.of[255] >= 1000 && lin.of[255] <= 1023);
  for (unsigned v = 1; v < 256; ++v) assert(lin.of[v] >= lin.of[v - 1]);
  // 18 % grey is sRGB 118: about 184 of 1023.
  assert(lin.of[118] >= 170 && lin.of[118] <= 200);
  static Linear contrast;
  linearTable(kDefaultContrast, contrast);
  for (unsigned v = 1; v < 256; ++v) assert(contrast.of[v] >= contrast.of[v - 1]);
  for (unsigned i = 0; i <= 64; i += 8) {             // the inverse undoes the curve the plan loads, within a segment
    const unsigned encoded = tone(i, kDefaultContrast) * 255 / 1023, back = contrast.of[encoded];
    assert(back + 20 >= i * 16 && back <= i * 16 + 20);
  }
  enum { w = 1920, h = 1080 };
  static uint8_t y[w * h], uv[w * h / 2];
  const auto fill = [&](uint8_t Y, uint8_t U, uint8_t V) {
    memset(y, Y, sizeof y);
    for (unsigned i = 0; i < sizeof uv; i += 2) {
      uv[i] = U;
      uv[i + 1] = V;
    }
  };
  Meter m;
  fill(118, 128, 128);
  meter(y, uv, w, w, h, lin, m);
  assert(m.samples > 1500 && m.linearMean == lin.of[118] && m.brightPermille == 0 && m.rgbSamples == m.samples);
  assert(m.r == m.g && m.g == m.b && m.p99 >= lin.of[118] && m.p99 < lin.of[118] + 16u);
  Controls c;
  assert(!whiteBalance(m, c) && c.redGain == kGainUnity && c.blueGain == kGainUnity);   // neutral: no change
  fill(255, 128, 128);
  meter(y, uv, w, w, h, lin, m);
  assert(m.brightPermille == 1000 && m.rgbSamples == 0 && !whiteBalance(m, c));          // clipped: no colour evidence
  meter(nullptr, uv, w, w, h, lin, m);
  assert(m.samples == 0);
  // A warm cast (red up, blue down): the gains move the other way, bounded per step, and settle when repeated on a scene whose
  // cast shrinks with them.
  fill(118, 110, 150);
  meter(y, uv, w, w, h, lin, m);
  assert(m.r > m.g && m.b < m.g);
  c = Controls{};
  assert(whiteBalance(m, c) && c.redGain < kGainUnity && c.redGain >= kGainUnity * 9 / 10 && c.blueGain > kGainUnity &&
         c.blueGain <= kGainUnity * 11 / 10);
  double red = 1.5, blue = 0.7;                       // the scene's cast as the sensor sees it
  c = Controls{};
  for (unsigned i = 0; i < 60; ++i) {
    Meter s;
    s.rgbSamples = 1000;
    s.g = 100000;
    s.r = uint64_t(100000 * red * c.redGain / kGainUnity);
    s.b = uint64_t(100000 * blue * c.blueGain / kGainUnity);
    whiteBalance(s, c);
  }
  assert(c.redGain > 1024 / 1.5 * 0.97 && c.redGain < 1024 / 1.5 * 1.03 && c.blueGain > 1024 / 0.7 * 0.97 && c.blueGain < 1024 / 0.7 * 1.03);
  Meter extreme;
  extreme.rgbSamples = 1000;
  extreme.g = 1000000;
  extreme.r = extreme.b = 1;
  c = Controls{};
  for (unsigned i = 0; i < 200; ++i) whiteBalance(extreme, c);
  assert(c.redGain == 4 * kGainUnity && c.blueGain == 4 * kGainUnity);                   // bounded at 4x

  // ---- white balance from the near-neutral samples (piano-camera-awb-neutral): a correctly balanced scene whose left 60 % is a
  // red object. Grey-world pulls red down and blue up; the neutral rule sees the grey part alone and changes nothing.
  const auto split = [&](uint8_t U, uint8_t V) {
    fill(118, 128, 128);
    for (unsigned r = 0; r < h / 2; ++r)
      for (unsigned x = 0; x < w * 6 / 10; x += 2) {
        uv[r * w + x] = U;
        uv[r * w + x + 1] = V;
      }
  };
  split(108, 176);
  meter(y, uv, w, w, h, lin, m);
  assert(m.rgbSamples == m.samples && m.neutralSamples > m.samples * 35 / 100 && m.neutralSamples < m.samples * 45 / 100);
  assert(m.nr == m.ng && m.ng == m.nb && m.r > m.g);
  c = Controls{};
  assert(whiteBalance(m, c) && c.redGain < kGainUnity);                                  // the old rule: a cast is introduced
  c = Controls{};
  assert(!whiteBalance(m, c, true) && c.redGain == kGainUnity && c.blueGain == kGainUnity);
  // A real cast over the whole frame (grey reads warm, nothing qualifies as neutral): the whole frame is used, as before.
  fill(118, 100, 160);
  meter(y, uv, w, w, h, lin, m);
  assert(m.neutralSamples == 0);
  Controls a, b;
  assert(whiteBalance(m, a) && whiteBalance(m, b, true) && a.redGain == b.redGain && a.blueGain == b.blueGain);
  // A slight cast on the grey part beside the red object: the neutral rule corrects the grey (red down a little), not the object.
  split(108, 176);
  for (unsigned r = 0; r < h / 2; ++r)
    for (unsigned x = w * 6 / 10; x < w; x += 2) {
      uv[r * w + x] = 124;
      uv[r * w + x + 1] = 131;
    }
  meter(y, uv, w, w, h, lin, m);
  assert(m.neutralSamples > m.samples * 35 / 100 && m.nr > m.ng && m.nb < m.ng);
  a = b = Controls{};
  assert(whiteBalance(m, a) && whiteBalance(m, b, true) && b.redGain < kGainUnity && b.redGain > a.redGain && b.blueGain > kGainUnity);
  // Too few neutral samples (a twentieth of the frame): the whole frame again.
  fill(118, 108, 176);
  for (unsigned r = 0; r < h / 2; ++r)
    for (unsigned x = 0; x < w / 20; x += 2) {
      uv[r * w + x] = 128;
      uv[r * w + x + 1] = 128;
    }
  meter(y, uv, w, w, h, lin, m);
  a = b = Controls{};
  assert(m.neutralSamples * 8 < m.rgbSamples && whiteBalance(m, a) && whiteBalance(m, b, true) && a.redGain == b.redGain);

  // ---- portrait metering (the front camera): a dim face (Y 70) in the head-and-shoulders region in front of a blown-out
  // window (Y 252 everywhere else). The plain meter sees a bright frame with a quarter of it clipped (exposure would go down);
  // the portrait meter sees the face: a low mean, no highlight in its region (exposure goes up).
  memset(y, 252, sizeof y);
  for (unsigned r = h * 3 / 20; r < h * 3 / 4; ++r) memset(y + r * w + w / 4, 70, w / 2);
  for (unsigned i = 0; i < sizeof uv; ++i) uv[i] = 128;
  Meter plain, face;
  meter(y, uv, w, w, h, lin, plain);
  meter(y, uv, w, w, h, lin, face, true);
  assert(plain.samples == face.samples && plain.brightPermille > 600 && plain.p99 > 900);
  assert(face.brightPermille == 0 && face.p99 < lin.of[70] + 16u && face.p99 >= lin.of[70]);
  // The plain mean stays far above any exposure target (the clipped background outweighs the face); the portrait mean is the face.
  assert(plain.linearMean > 400 && face.linearMean == lin.of[70]);
  // The same face off to the left edge, a mid-grey wall in the region: the region is what is metered (the limit of a fixed region).
  memset(y, 118, sizeof y);
  for (unsigned r = 0; r < h; ++r) memset(y + r * w, 30, w / 5);
  meter(y, uv, w, w, h, lin, face, true);
  assert(face.linearMean == lin.of[118]);
  memset(y, 252, sizeof y);
  // A uniform frame meters the same either way; white balance sees the same samples in both.
  fill(118, 128, 128);
  meter(y, uv, w, w, h, lin, plain);
  meter(y, uv, w, w, h, lin, face, true);
  assert(plain.linearMean == face.linearMean && plain.p99 == face.p99 && plain.rgbSamples == face.rgbSamples && plain.g == face.g);
}

int main()
{
  Geometry rear, front, g;
  // Rear binned 4:3 -> 1080p: scale to 1920x1448 (2.125 x 2.1215: the scalers' sizes are multiples of 4), crop the middle 1080 lines.
  assert(plan(4080, 3072, 1920, 1080, rear));
  assert(rear.scaleW == 1920 && rear.scaleH == 1448 && rear.cropX == 0 && rear.cropY == 184);
  assert(rear.stride == 1920 && rear.yBytes == 2073600 && rear.cBytes == 1036800 && rear.frameBytes == 3110400);
  // Front binned 16:9 -> 1080p: exactly 1.7, no crop.
  assert(plan(3264, 1836, 1920, 1080, front));
  assert(front.scaleW == 1920 && front.scaleH == 1080 && !front.cropX && !front.cropY);
  // The sizes Ubuntu runs (4:3, 1920x1440) and 720p.
  assert(plan(4080, 3072, 1920, 1440, g) && g.scaleH == 1448 && g.cropY == 4);
  assert(plan(3264, 2448, 1920, 1440, g) && g.scaleH == 1440 && g.cropY == 0);
  assert(plan(4080, 3072, 1280, 720, g) && g.scaleW == 1280 && g.scaleH == 964 && g.cropY == 122);
  // A source wider than the output aspect: fit the height, crop the sides.
  assert(plan(3264, 1836, 640, 480, g) && g.scaleH == 480 && g.scaleW == 856 && g.cropX == 108);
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
  assert(mndsStep(3072, 1448) == (0xc0000000u | 4449206u));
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
  assert(find(w, n, kMndsC + 0x6c)->val == 0xc0880000u && find(w, n, kMndsC + 0x74)->val == mndsStep(3072, 724) && find(w, n, kMndsY + 0x74)->val == mndsStep(3072, 1448));
  assert(find(w, n, kCrcY + 0x68)->val == (184u << 16 | 1263u) && find(w, n, kCrcY + 0x6c)->val == 1919u);
  assert(find(w, n, kCrcC + 0x68)->val == (92u << 16 | 631u) && find(w, n, kCrcC + 0x6c)->val == 959u);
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
  streamParts();
  puts("camera_pix_host: OK");
  return 0;
}
