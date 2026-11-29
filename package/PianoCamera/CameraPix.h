// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoCamera: the register plan of the SM8750 Spectra pixel path (full CSID IPP -> full TFE 980 Bayer pipeline -> NV12 on the FD
// write masters 7/8), as pure data and arithmetic. Nothing here touches hardware: Stream (CameraStream.h) replays the plan through
// its allowlist behind piano-camera-pix=1, and uses the slot rotation and the output metering below.
// Facts (register offsets, field positions, fixed-point formats) from the Ubuntu piano kernel's camss-csid-980.c and
// camss-vfe-gen4.c (yzddmr6/linux-sm8750-piano 51d28211, GPL-2.0, read as a specification: no code or comment copied); the
// arithmetic and the sRGB table are written here from the formats. The routing, the camera matrices and the method of metering
// exposure and white balance on the output are the Ubuntu port's piano-camerad (MIT; package/PianoCamera/UPSTREAM).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace pianocamera {
namespace pix {

struct Write {
  uint32_t off, val;
};

// ------------------------------------------------------------------------------------------------- geometry and buffers
// The FD output path is proven on this tablet up to 1920 pixels wide (Ubuntu: 4080x3072 and 3264x2448 -> 1920x1440 at 30 fps).
constexpr uint32_t kMaxOutWidth = 1920, kMaxInWidth = 7008;   // 7008: above it the pipeline needs BDS2 (not planned here)
constexpr uint32_t kAddrAlign = 256;                           // IMAGE_ADDR and FRAME_INCR are in 256-byte units

struct Geometry {
  uint32_t inW, inH;         // the sensor mode
  uint32_t scaleW, scaleH;   // the MN downscaler's output (covers the output)
  uint32_t cropX, cropY;     // the centred crop inside the scaled frame (even)
  uint32_t outW, outH;       // the NV12 picture
  uint32_t stride;           // bytes per line of both planes
  uint32_t yBytes, cBytes;   // plane sizes; the C plane follows the Y plane
  uint32_t frameBytes;       // yBytes + cBytes
};

// The scalers' output in multiples of 4, so the chroma scaler's (half size) stays even: the sizes the reference runs are.
constexpr uint32_t up4(uint64_t v) { return uint32_t((v + 3) & ~uint64_t(3)); }

// Scale to cover the output (never up), then crop the centre. False when the request is outside what the path is known to do.
constexpr bool plan(uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH, Geometry &g)
{
  if (!inW || !inH || !outW || !outH || (inW & 1) || (inH & 1) || (outW & 3) || (outH & 3)) return false;
  if (inW > kMaxInWidth || outW > kMaxOutWidth || outW > inW || outH > inH) return false;
  uint32_t sw = outW, sh = up4((uint64_t(inH) * outW + inW / 2) / inW);
  if (sh < outH) {   // the source is wider than the output: fit the height instead
    sh = outH;
    sw = up4((uint64_t(inW) * outH + inH / 2) / inH);
  }
  if (sw < outW || sh < outH || sw > inW || sh > inH) return false;
  const uint32_t stride = outW;   // multiples of 4 only: the two planes stay 256-byte addressable for the sizes below
  if ((uint64_t(stride) * outH) % kAddrAlign || (uint64_t(stride) * (outH / 2)) % kAddrAlign) return false;
  g = Geometry{inW, inH, sw, sh, ((sw - outW) / 2) & ~1u, ((sh - outH) / 2) & ~1u, outW, outH, stride,
               stride * outH, stride * (outH / 2), stride * outH + stride * (outH / 2)};
  return true;
}

// How many whole frames (each page aligned) fit an arena after its guard: the live path rotates the write masters over them, so
// a frame being copied or read never blocks the next exposure (the RAW path re-arms its one 16 MiB target only after the copy).
constexpr uint32_t kPage = 4096;
constexpr uint32_t frameSlotBytes(const Geometry &g) { return (g.frameBytes + kPage - 1) & ~(kPage - 1); }
constexpr uint32_t frameSlots(const Geometry &g, uint64_t arenaBytes, uint64_t guardBytes)
{
  return arenaBytes > guardBytes && g.frameBytes ? uint32_t((arenaBytes - guardBytes) / frameSlotBytes(g)) : 0;
}

// ------------------------------------------------------------------------------------------------------ CSID (full) IPP
constexpr uint32_t kCsidRupCmd = 0x18, kCsidAupCmd = 0x1c, kCsidRupAupSet = 0x20, kCsidRupAupIpp = 1u << 0;
constexpr uint32_t kCsidTopStatus = 0x84, kCsidTopMask = 0x88, kCsidTopClear = 0x8c, kCsidTopIpp = 1u << 8;
constexpr uint32_t kCsidBufStatus = 0xa4, kCsidBufMask = 0xa8, kCsidBufClear = 0xac, kCsidBufIppFd = 1u << 3;
constexpr uint32_t kCsidRxStatus = 0xb4, kCsidRxMask = 0xb8, kCsidRxClear = 0xbc;
constexpr uint32_t kCsidIppStatus = 0xd4, kCsidIppMask = 0xd8, kCsidIppClear = 0xdc;
constexpr uint32_t kCsidIppCompCfg0 = 0x178, kCsidIppCtxtCfg = 0x3f0, kCsidRxCfg0 = 0x400, kCsidRxCfg1 = 0x404;
constexpr uint32_t kCsidIppCfg0 = 0x600, kCsidIppCtrl = 0x604, kCsidIppCamifFrameCfg = 0x638, kCsidIppSubPattern = 0x688,
                   kCsidIppSubPeriod = 0x68c, kCsidIppCfg1 = 0x1800, kCsidIppPixStore = 0x1804;
constexpr uint32_t kIppCfg0Retime = 1u << 5, kIppCfg0Timestamp = 1u << 6, kIppCfg0Strobe = 2u << 8, kIppCfg0Enable = 1u << 31;
constexpr uint32_t kDecodeRaw10 = 2, kDtRaw10 = 0x2b;
// CAMIF_FRAME_CFG[26:24]: the colour filter order the TFE demosaics with, indexed by PianoCameraABI's Bayer order
// (RGGB 0, GRBG 1, GBRG 2, BGGR 3).
constexpr uint32_t kIppCfa[4] = {0, 1, 3, 2};
constexpr uint32_t ippCfg0(bool enable)
{
  return kIppCfg0Timestamp | kIppCfg0Strobe | kIppCfg0Retime | kDecodeRaw10 << 12 | kDtRaw10 << 16 | (enable ? kIppCfg0Enable : 0);
}

// The IPP port's configuration before its start command (context 0, VC 0); `out` holds at least kCsidIppWrites entries.
constexpr unsigned kCsidIppWrites = 9;
constexpr unsigned csidIpp(uint32_t bayer, Write *out)
{
  unsigned n = 0;
  out[n++] = {kCsidIppCtrl, 0};
  out[n++] = {kCsidIppCfg0, ippCfg0(false)};
  out[n++] = {kCsidIppCfg1, 0};
  out[n++] = {kCsidIppPixStore, 4u << 1 | 1u};                 // pixel store on, minimum horizontal blanking 4
  out[n++] = {kCsidIppCtxtCfg, 0};
  out[n++] = {kCsidIppCamifFrameCfg, kIppCfa[bayer & 3] << 24};
  out[n++] = {kCsidIppCompCfg0, 1u << 4 | 1u};                 // source and destination context masks: context 0
  out[n++] = {kCsidIppSubPattern, 1};
  out[n++] = {kCsidIppSubPeriod, 0};
  return n;
}

// ------------------------------------------------------------------------------------------------------- TFE (full) bus
constexpr uint32_t kBus = 0x800;
constexpr uint32_t kBusCgcOverride = kBus + 0x08, kBusCtxtSel = kBus + 0x124, kBusTestBus = kBus + 0x128, kCgcAll = 0x7ffffff;
constexpr uint32_t kWmFdY = 7, kWmFdC = 8;
constexpr uint32_t wm(uint32_t n) { return kBus + 0x500 + n * 0x100; }
constexpr uint32_t kWmCfg = 0x00, kWmImageAddr = 0x04, kWmFrameIncr = 0x08, kWmImageCfg0 = 0x0c, kWmImageCfg1 = 0x10,
                   kWmImageCfg2 = 0x14, kWmPacker = 0x18, kWmSubPeriod = 0x30, kWmSubPattern = 0x34, kWmDropPeriod = 0x38,
                   kWmDropPattern = 0x3c, kWmPrefetch = 0x60, kWmPrefetchMax = 0x64, kWmCtxtCfg = 0x78;
constexpr uint32_t kWmEnable = 1u << 0, kPackerPlain8 = 3;   // line mode: bit 16 (frame mode) stays clear

// --------------------------------------------------------------------------------------------------- TFE IQ modules
constexpr uint32_t kCtxtSingle = 0x400;
constexpr uint32_t kDemuxEn = 0xd060;
constexpr uint32_t kWbEn = 0xe060, kWbGainG = 0xe068, kWbGainB = 0xe06c, kWbGainR = 0xe070, kWbOffset = 0xe074, kWbCtxtSel = 0xe1f4;
constexpr uint32_t kBlackLevel = 64u << 4;        // the sensors' 64 at 10 bits, in the 14-bit Bayer stage
constexpr uint32_t kWbUnity = 68, kWbMax = 0x7fff;   // Q10 x 1023/959/16: black-subtracted 14-bit range -> 10 bits
constexpr uint32_t kGainUnity = 1024, kSatUnity = 256;
constexpr uint32_t kCstEn = 0x6d60, kCstRow0 = 0x6d68, kCstRowStep = 0x18, kCstCtxtSel = 0x6ef4;
constexpr uint32_t kGlutDmiAddr = 0x6b08, kGlutDmiSel = 0x6b0c, kGlutDmiData = 0x6b14, kGlutBank0 = 0x6b58, kGlutBank1 = 0x6b5c,
                   kGlutEn = 0x6b60, kGlutCtxtSel = 0x6cf4;
constexpr unsigned kGlutEntries = 64;
constexpr uint32_t kMndsY = 0x6f00, kMndsC = 0x7100, kCrcY = 0x7300, kCrcC = 0x7500;

// White balance / digital gain (both Q10) -> the module's gain word.
constexpr uint32_t wbGain(uint32_t gain, uint32_t digital)
{
  const uint64_t v = (uint64_t(kWbUnity) * gain * digital + (1u << 19)) >> 20;
  return v > kWbMax ? kWbMax : uint32_t(v);
}

// MN downscaler phase step: in/out in Q21 (29 bits), the filter range in the top two bits.
constexpr uint32_t mndsStep(uint32_t in, uint32_t out)
{
  const uint64_t step = (uint64_t(in) << 21) / out;
  const uint32_t range = step <= (16ull << 21) ? 3 : step <= (32ull << 21) ? 2 : step <= (64ull << 21) ? 1 : 0;
  return range << 30 | uint32_t(step & 0x1fffffffu);
}

// sRGB encoding of i/64 at 10 bits (round(1023 x sRGB(i / 64))): the gamma module's 64 segments.
constexpr uint16_t kSrgb[kGlutEntries + 1] = {
     0,  135,  198,  245,  284,  317,  346,  373,  398,  420,  442,  462,  481,
   499,  517,  533,  549,  565,  580,  594,  608,  622,  635,  648,  661,  673,
   685,  697,  709,  720,  731,  742,  752,  763,  773,  783,  793,  803,  812,
   822,  831,  840,  849,  858,  867,  876,  884,  893,  901,  909,  918,  926,
   934,  941,  949,  957,  965,  972,  980,  987,  994, 1002, 1009, 1016, 1023,
};
// The tone curve: sRGB blended toward a smoothstep of itself by contrast/256.
constexpr uint32_t tone(unsigned i, uint32_t contrast)
{
  const int64_t x = kSrgb[i], curve = x * x * (3 * 1023 - 2 * x) / (1023 * 1023);
  return uint32_t(x + (curve - x) * int64_t(contrast) / 256);
}
constexpr uint32_t glutEntry(unsigned i, uint32_t contrast)
{
  const uint32_t a = tone(i, contrast), b = tone(i + 1, contrast);
  return a | ((b - a) & 0x3ffu) << 10;
}

// Colour transform row i (Y, Cb, Cr) of BT.601 full range x the camera matrix (Q10, row-major RGB), chroma rows scaled by the
// saturation (Q8). The module takes its inputs as (G, B, R): word 0 = G | B << 16, word 1 = R; 13-bit two's complement, Q10.
constexpr int16_t kBt601[3][3] = {{306, 601, 117}, {-173, -339, 512}, {512, -429, -83}};
constexpr int32_t kIdentityCcm[9] = {1024, 0, 0, 0, 1024, 0, 0, 0, 1024};
constexpr uint32_t cstField(int64_t c) { return uint32_t(c < -4096 ? -4096 : c > 4095 ? 4095 : c) & 0x1fffu; }
constexpr int64_t cstCoef(unsigned row, unsigned col, const int32_t *ccm, uint32_t saturation)
{
  int64_t v = 0;
  for (unsigned j = 0; j < 3; ++j) v += int64_t(kBt601[row][j]) * ccm[3 * j + col];
  v *= row ? int64_t(saturation) : 256;
  return (v + (v < 0 ? -(1 << 17) : (1 << 17))) / (1 << 18);
}

struct Controls {
  uint32_t redGain = kGainUnity, blueGain = kGainUnity, digitalGain = kGainUnity;   // Q10
  uint32_t saturation = kSatUnity, contrast = 0;                                    // Q8, 0..256
  int32_t ccm[9] = {1024, 0, 0, 0, 1024, 0, 0, 0, 1024};                            // camera RGB -> sRGB, Q10
};

// The per-frame settings (latched by the IPP register update): white balance / digital gain and the colour transform.
constexpr unsigned kUpdateWrites = 9;
constexpr unsigned update(const Controls &c, Write *out)
{
  unsigned n = 0;
  out[n++] = {kWbGainG, wbGain(kGainUnity, c.digitalGain)};
  out[n++] = {kWbGainB, wbGain(c.blueGain, c.digitalGain)};
  out[n++] = {kWbGainR, wbGain(c.redGain, c.digitalGain)};
  for (unsigned i = 0; i < 3; ++i) {
    out[n++] = {kCstRow0 + kCstRowStep * i, cstField(cstCoef(i, 2, c.ccm, c.saturation)) << 16 | cstField(cstCoef(i, 1, c.ccm, c.saturation))};
    out[n++] = {kCstRow0 + kCstRowStep * i + 4, cstField(cstCoef(i, 0, c.ccm, c.saturation))};
  }
  return n;
}

constexpr unsigned kGlutWrites = 1 + 3 * (2 + kGlutEntries) + 5;
constexpr unsigned glut(uint32_t contrast, Write *out)
{
  unsigned n = 0;
  out[n++] = {kGlutCtxtSel, kCtxtSingle};
  for (uint32_t sel = 1; sel <= 3; ++sel) {   // one table per channel: G, B, R
    out[n++] = {kGlutDmiSel, sel};
    out[n++] = {kGlutDmiAddr, 0};
    for (unsigned i = 0; i < kGlutEntries; ++i) out[n++] = {kGlutDmiData, glutEntry(i, contrast)};
  }
  out[n++] = {kGlutDmiSel, 0};
  out[n++] = {kGlutDmiAddr, 0};
  out[n++] = {kGlutBank0, 0};
  out[n++] = {kGlutBank1, 0};
  out[n++] = {kGlutEn, 1};
  return n;
}

constexpr unsigned mnds(uint32_t base, uint32_t inW, uint32_t inH, uint32_t outW, uint32_t outH, bool enable, Write *out)
{
  unsigned n = 0;
  if (!enable) {
    out[n++] = {base + 0x60, 0};
    return n;
  }
  out[n++] = {base + 0x64, 1u << 9 | 1u << 10};                // horizontal and vertical
  out[n++] = {base + 0x68, (inW - 1) << 16 | (inH - 1)};
  out[n++] = {base + 0x6c, mndsStep(inW, outW)};
  out[n++] = {base + 0x70, 0};
  out[n++] = {base + 0x74, mndsStep(inH, outH)};
  out[n++] = {base + 0x78, 0};
  out[n++] = {base + 0x7c, 0};
  out[n++] = {base + 0x80, 0};
  out[n++] = {base + 0x84, 0};
  out[n++] = {base + 0x60, 1};
  return n;
}

constexpr uint32_t range(uint32_t first, uint32_t len) { return first << 16 | (first + len - 1); }
constexpr uint32_t kShift10To8 = 2u << 3;

constexpr unsigned wmStart(uint32_t n8, uint32_t width, uint32_t height, uint32_t stride, Write *out)
{
  const uint32_t b = wm(n8);
  unsigned n = 0;
  out[n++] = {b + kWmImageCfg1, 0};
  out[n++] = {b + kWmImageCfg0, height << 16 | width};
  out[n++] = {b + kWmImageCfg2, stride};
  out[n++] = {b + kWmFrameIncr, stride * height >> 8};
  out[n++] = {b + kWmPacker, kPackerPlain8};
  out[n++] = {b + kWmDropPeriod, 0};
  out[n++] = {b + kWmDropPattern, 1};
  out[n++] = {b + kWmSubPeriod, 0};
  out[n++] = {b + kWmSubPattern, 1};
  out[n++] = {b + kWmPrefetch, 1};
  out[n++] = {b + kWmPrefetchMax, 0xffffffffu};
  out[n++] = {b + kWmCtxtCfg, 1};                              // hardware context 0
  out[n++] = {b + kWmCfg, kWmEnable};
  return n;
}

// The whole start program of the TFE for one geometry and one set of controls, in the reference's order: bus, the fixed module
// set-up, the controls, gamma, scalers, crop/round, the two write masters (their addresses and the CSID register update follow
// per frame). `out` holds at least kStartWrites entries; returns the count.
constexpr unsigned kStartWrites = 3 + 31 + kUpdateWrites + kGlutWrites + 20 + 15 + 26;
constexpr unsigned start(const Geometry &g, const Controls &c, Write *out)
{
  unsigned n = 0;
  out[n++] = {kBusCgcOverride, kCgcAll};
  out[n++] = {kBusTestBus, 0};
  out[n++] = {kBusCtxtSel, 0};
  // demux: plain Bayer
  out[n++] = {kDemuxEn, 1};
  // white balance: single context, the black level off each channel, no second offsets, on
  out[n++] = {kWbCtxtSel, kCtxtSingle};
  for (unsigned i = 0; i < 3; ++i) out[n++] = {kWbOffset + 4 * i, kBlackLevel};
  for (unsigned i = 3; i < 6; ++i) out[n++] = {kWbOffset + 4 * i, 0};
  out[n++] = {kWbEn, 1};
  // demosaic only (the BDS2 pre-scaler stays off at these widths)
  out[n++] = {0x78f4, 1};
  out[n++] = {0x7794, 0x100};
  out[n++] = {0x78a0, 0x4001};
  out[n++] = {0x78a4, 0x80};
  out[n++] = {0x78a8, 0x80};
  out[n++] = {0x78ac, 0x66};
  out[n++] = {0x78e4, 1};
  out[n++] = {0x7760, 1};
  // colour transform: single context; per row: output offset, input offset, clamp low, clamp high (Y 0, Cb/Cr 512; 0..1023)
  out[n++] = {kCstCtxtSel, kCtxtSingle};
  for (unsigned i = 0; i < 3; ++i) {
    const uint32_t row = kCstRow0 + kCstRowStep * i;
    out[n++] = {row + 0x08, i ? 0x200u : 0u};
    out[n++] = {row + 0x0c, 0};
    out[n++] = {row + 0x10, 0};
    out[n++] = {row + 0x14, 0x3ff};
  }
  out[n++] = {kCstEn, 1};
  n += update(c, out + n);
  n += glut(c.contrast, out + n);
  const bool scale = g.scaleW != g.inW || g.scaleH != g.inH;
  n += mnds(kMndsY, g.inW, g.inH, g.scaleW, g.scaleH, scale, out + n);
  n += mnds(kMndsC, g.inW, g.inH, g.scaleW / 2, g.scaleH / 2, scale, out + n);
  // crop / round / clamp: Y, then C at half size in both directions
  out[n++] = {kCrcY + 0x68, range(g.cropY, g.outH)};
  out[n++] = {kCrcY + 0x6c, range(g.cropX, g.outW)};
  out[n++] = {kCrcY + 0x70, 0};
  out[n++] = {kCrcY + 0x74, kShift10To8};
  out[n++] = {kCrcY + 0x88, 0xff};
  out[n++] = {kCrcY + 0x60, 0xe01};
  out[n++] = {kCrcC + 0x68, range(g.cropY / 2, g.outH / 2)};
  out[n++] = {kCrcC + 0x6c, range(g.cropX / 2, g.outW / 2)};
  out[n++] = {kCrcC + 0x70, 0};
  out[n++] = {kCrcC + 0x74, kShift10To8};
  out[n++] = {kCrcC + 0x78, 0};
  out[n++] = {kCrcC + 0x7c, kShift10To8};
  out[n++] = {kCrcC + 0x88, 0xff};
  out[n++] = {kCrcC + 0x8c, 0xff};
  out[n++] = {kCrcC + 0x60, 0x3e01};
  n += wmStart(kWmFdY, g.outW, g.outH, g.stride, out + n);
  n += wmStart(kWmFdC, g.outW, g.outH / 2, g.stride, out + n);
  return n;
}

// The two addresses of frame slot `slot` in an arena at bus address `bus` (IMAGE_ADDR words, >> 8).
constexpr bool frameAddr(const Geometry &g, uint64_t bus, uint32_t slot, uint32_t &y, uint32_t &c)
{
  const uint64_t base = bus + uint64_t(slot) * frameSlotBytes(g);
  if ((base & (kAddrAlign - 1)) || (base + g.frameBytes) >> 40) return false;
  y = uint32_t(base >> 8);
  c = uint32_t((base + g.yBytes) >> 8);
  return true;
}

// ------------------------------------------------------------------------------------------- clocks and power (CAMCC)
// What the pixel path needs beyond level 3's lite set (camcc-sm8750.c, camss.c vfe_res_8750). Each TFE's main and Bayer clocks
// share one source with its own PLL (TFE0 PLL3, TFE1 PLL4; Taycan ELU, L 0x25 alpha 0x8777 = 720.56 MHz, even output / 2 =
// 360.28 MHz: the rate the reference picks for both sensors' binned modes, two pixels per clock). The reference also enables the
// CAMNOC branches of all three TFEs for whichever one streams; the full CSIDs run from cam_cc_csid at 400 MHz (PLL0 main / 3).
struct TfeFacts {
  uint64_t csid, tfe;        // the full CSID and TFE this sensor uses (the reference's routing: rear csid0/tfe0, front csid1/tfe1)
  uint32_t gdsc, pll, rcg;   // CAMCC offsets
  uint32_t branch[6];        // main, bayer, main fast-AHB, bayer fast-AHB, CAMNOC RT main, CAMNOC RT bayer
};
constexpr TfeFacts kTfe[2] = {
  {0x0ad27000, 0x0ac86000, 0x11004, 0x3000, 0x11018, {0x11030, 0x11044, 0x11060, 0x11064, 0x11040, 0x11054}},
  {0x0ad2a000, 0x0ac96000, 0x11084, 0x4000, 0x11098, {0x110b0, 0x110c4, 0x110e0, 0x110e4, 0x110c0, 0x110d4}},
};
constexpr unsigned kTfeBranches = 6;
constexpr uint32_t kCamnocRtTfeMain[3] = {0x11040, 0x110c0, 0x11128};   // "cpas_vfe0/1/2": all three, as the reference
constexpr uint64_t kCsidFullBytes = 0x2b00, kTfeFullBytes = 0x10000;
constexpr uint32_t kTfePllL = 0x25u | 0x44u << 16, kTfePllAlpha = 0x8777, kTfePllUserCtl = 0x00000400, kTfePllUserCtlU = 0x00000002;
constexpr uint32_t kTfeRcgCfg = 1u | 6u << 8;                 // the PLL's even output (source 6), / 1
constexpr uint32_t kCsidBranch = 0x112d8, kCsidRxBranch = 0x10020, kCsidRcg = 0x112c0;
// The full CSID's reset and interrupt words (camss-csid-980.c; the reset registers are the lite ones').
constexpr uint32_t kCsidRstCfg = 0xc, kCsidRstCmd = 0x10, kCsidIrqCmd = 0x14;
constexpr uint32_t kCsidTopRstDone = 1u << 0, kCsidTopBufDone = 1u << 3;
constexpr uint32_t kIppSof = 1u << 4, kIppEof = 1u << 3, kIppRupDone = 1u << 23, kIppFatal = 0x241c6001u, kIppNonFatal = 0x12000000u;
constexpr uint32_t kIppMask = kIppRupDone | kIppSof | kIppEof | kIppFatal | kIppNonFatal;
// S5KJN1 orientation (0x0101: bit 0 hflip, bit 1 vflip) -> the Bayer order it then sends (the reference's list), as an ABI order.
constexpr uint32_t kRearBayerByFlip[4] = {1 /* GRBG */, 0 /* RGGB */, 3 /* BGGR */, 2 /* GBRG */};
// The camera matrices the Ubuntu port runs (piano-camerad.c, MIT: "mean of the stock tuning matrices"), camera RGB -> sRGB, Q10.
constexpr int32_t kRearCcm[9] = {1732, -667, -40, -230, 1337, -82, -93, -989, 2106};
constexpr int32_t kFrontCcm[9] = {1649, -375, -251, -245, 1525, -255, -169, -308, 1501};
constexpr uint32_t kDefaultContrast = 96;                     // the port's S-curve share of the tone curve, of 256

// ------------------------------------------------------------------------------------------------------ frame slots
// One address is armed at a time (IMAGE_ADDR of both write masters, then the IPP address/register update), exactly as the RAW
// path arms its one target: that is right whether the update is a shadow register or a queue. The difference is when: at
// BUF_DONE the next free slot is armed before the completed one is read, so the 9 ms of vertical blanking only has to cover a few
// register writes, not a copy. A slot is free, armed (the hardware's), or held (the CPU reads it).
class Slots {
 public:
  static constexpr unsigned kMax = 8, kNone = 0xff;
  void reset(unsigned count)
  {
    count_ = count > kMax ? kMax : count;
    armed_ = kNone;
    last_ = count_ ? count_ - 1 : 0;
    for (unsigned i = 0; i < kMax; ++i) held_[i] = false;
  }
  unsigned count() const { return count_; }
  unsigned armed() const { return armed_; }
  // The slot to arm next (round robin, never a held one), or kNone: nothing is free or one is still armed.
  unsigned arm()
  {
    if (armed_ != kNone) return kNone;
    for (unsigned k = 1; k <= count_; ++k) {
      const unsigned slot = (last_ + k) % count_;
      if (held_[slot]) continue;
      armed_ = last_ = slot;
      return slot;
    }
    return kNone;
  }
  // BUF_DONE: the armed slot now holds a frame and is held until release; kNone when nothing was armed (a frame not ours).
  unsigned complete()
  {
    const unsigned slot = armed_;
    if (slot == kNone) return kNone;
    armed_ = kNone;
    held_[slot] = true;
    return slot;
  }
  void release(unsigned slot)
  {
    if (slot < count_) held_[slot] = false;
  }
  bool held(unsigned slot) const { return slot < count_ && held_[slot]; }

 private:
  unsigned count_ = 0, armed_ = kNone, last_ = 0;
  bool held_[kMax] = {};
};

// --------------------------------------------------------------------------------------------- metering on the output
// The hardware gives no statistics on this path (their modules are not documented): exposure and white balance are metered on a
// sparse sample of the NV12 frame, as the Ubuntu port's daemon does. Integer only (kernel).
struct Meter {
  uint32_t samples = 0;
  uint32_t linearMean = 0;     // mean luma, linearised to the 10-bit scale the tone curve maps from (centre weighted x2)
  uint32_t p99 = 0;            // upper edge of the 16-code bin holding the 99th percentile of the linearised luma
  uint32_t brightPermille = 0; // samples with Y >= 250
  uint64_t r = 0, g = 0, b = 0;   // linear sums over mid-tone samples
  uint32_t rgbSamples = 0;
  // The same over the mid-tone samples that are already nearly grey (|Cb| + |Cr| at most a sixth of Y): what a white or grey
  // surface looks like once the gains are close, without the scene's coloured objects.
  uint64_t nr = 0, ng = 0, nb = 0;
  uint32_t neutralSamples = 0;
};

// The inverse of the tone curve: 8-bit encoded value -> linear 10-bit (0..1023).
struct Linear {
  uint16_t of[256];
};
constexpr void linearTable(uint32_t contrast, Linear &t)
{
  unsigned seg = 0;
  for (unsigned v = 0; v < 256; ++v) {
    const uint32_t want = v * 1023u / 255u;
    while (seg + 1 < kGlutEntries && tone(seg + 1, contrast) <= want) ++seg;
    const uint32_t a = tone(seg, contrast), b = tone(seg + 1, contrast);
    const uint32_t frac = b > a && want > a ? (want - a) * 16u / (b - a) : 0;
    const uint32_t lin = seg * 16u + (frac > 16 ? 16 : frac);
    t.of[v] = uint16_t(lin > 1023 ? 1023 : lin);
  }
}

inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

// 32 rows x 64 columns of the frame (full-range BT.601, as the colour transform's defaults produce).
// `portrait` (the front camera, piano-camera-front-portrait): the subject is a face at arm's length. Exposure is metered on the
// middle half of the width from 15 % to 75 % of the height alone (a head and shoulders, slightly above the centre: partial
// metering, 30 % of the frame): its mean, its p99, its clipped share. A window or lamp behind the person then neither pulls the
// mean up nor makes the highlight rule hold the exposure down (linear luma: a clipped background outweighs a face 16:1 in any
// weighted mean). White balance still samples the whole frame. The front lens is fixed focus: exposure is what makes a close
// face usable.
inline void meter(const uint8_t *y, const uint8_t *uv, uint32_t stride, uint32_t w, uint32_t h, const Linear &lin, Meter &m,
                  bool portrait = false)
{
  m = Meter{};
  if (!y || !uv || w < 128 || h < 64) return;
  uint64_t sum = 0, weight = 0;
  uint32_t hist[64] = {}, bright = 0, counted = 0;
  for (uint32_t row = h / 32; row < h; row += h / 32)
    for (uint32_t col = w / 64; col < w; col += w / 64) {
      const uint32_t r = row & ~1u, c = col & ~1u;
      const int Y = y[size_t(r) * stride + c];
      const int U = int(uv[size_t(r / 2) * stride + c]) - 128, V = int(uv[size_t(r / 2) * stride + c + 1]) - 128;
      const bool centre = portrait ? row > h * 3 / 20 && row < 3 * h / 4 && col > w / 4 && col < 3 * w / 4
                                   : row > h / 4 && row < 3 * h / 4 && col > w / 4 && col < 3 * w / 4;
      const uint32_t l = lin.of[Y], wt = portrait ? (centre ? 1 : 0) : centre ? 2 : 1;
      sum += uint64_t(l) * wt;
      weight += wt;
      ++m.samples;
      if (!portrait || centre) {
        ++hist[l >> 4];
        ++counted;
        bright += Y >= 250;
      }
      if (Y > 24 && Y < 230) {
        const int R = Y + (1436 * V) / 1024, G = Y - (352 * U + 731 * V) / 1024, B = Y + (1815 * U) / 1024;
        if (R < 0 || R > 254 || G < 0 || G > 254 || B < 0 || B > 254) continue;
        m.r += lin.of[R];
        m.g += lin.of[G];
        m.b += lin.of[B];
        ++m.rgbSamples;
        if (((U < 0 ? -U : U) + (V < 0 ? -V : V)) * 6 <= Y) {
          m.nr += lin.of[R];
          m.ng += lin.of[G];
          m.nb += lin.of[B];
          ++m.neutralSamples;
        }
      }
    }
  if (!m.samples || !weight) return;
  m.linearMean = uint32_t(sum / weight);
  if (!counted) return;
  m.brightPermille = bright * 1000u / counted;
  const uint32_t rank = counted - counted / 100;
  uint32_t cumulative = 0;
  for (unsigned i = 0; i < 64; ++i) {
    if (cumulative < rank && cumulative + hist[i] >= rank) m.p99 = i * 16 + 15;
    cumulative += hist[i];
  }
}

// Grey-world white balance: move each gain 40 % of the way to the measured correction (the port's pow(ratio, 0.4), linearised and
// bounded to +-25 % a step), within 0.5x..4x. A 2 % dead band. True when a gain changed.
// `neutral` (piano-camera-awb-neutral): when at least an eighth of the mid-tone samples are nearly grey, only they are balanced
// (a large coloured object then no longer pulls the gains); otherwise the whole frame, as before, which brings a strong cast
// close enough for the grey samples to qualify.
inline bool whiteBalance(const Meter &m, Controls &c, bool neutral = false)
{
  if (m.rgbSamples <= 200 || !m.r || !m.b || !m.g) return false;
  const bool grey = neutral && m.neutralSamples > 100 && m.neutralSamples * 8 >= m.rgbSamples && m.nr && m.ng && m.nb;
  const uint64_t green = grey ? m.ng : m.g;
  bool changed = false;
  const auto step = [&](uint64_t channel, uint32_t &gain) {
    uint64_t ratio = green * 1024 / channel;                // Q10: what the gain should be multiplied by
    if (ratio > 1003 && ratio < 1045) return;               // within 2 %
    ratio = ratio > 1280 ? 1280 : ratio < 800 ? 800 : ratio;
    const int64_t next = int64_t(gain) + int64_t(gain) * (int64_t(ratio) - 1024) * 2 / (5 * 1024);
    const uint32_t bounded = uint32_t(next < int64_t(kGainUnity / 2) ? kGainUnity / 2 : next > int64_t(4 * kGainUnity) ? 4 * kGainUnity : next);
    changed = changed || bounded != gain;
    gain = bounded;
  };
  step(grey ? m.nr : m.r, c.redGain);
  step(grey ? m.nb : m.b, c.blueGain);
  return changed;
}

}  // namespace pix
}  // namespace pianocamera
