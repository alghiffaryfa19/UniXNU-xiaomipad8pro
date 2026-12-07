// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// Bounded AVC/NV12 and HEVC/NV12-or-P010 geometry. Arithmetic is independently expressed from the
// VPU 3.5 size and alignment facts documented at the pin in UPSTREAM.
#pragma once
#include <stdint.h>

namespace pianovideo { namespace session {
constexpr uint32_t kWideHevcWidth = 3840, kWideHevcHeight = 2160, kWideHevcCodedHeight = 2176, kWideHevcLevel = 153;
constexpr uint32_t kWideHevcLevelMax = 183;
// AVC above the 1920x1088 layout (AVC-4K.md): only with the wide boot reservation. Coded up to 4096x2176, active 4096x2160,
// levels 5.0-5.2, at most kWideAvcMaxN DPB/RAW pairs (a conforming 4K stream needs MaxDpbFrames 5, the firmware asks 5 + 2).
constexpr uint32_t kAvcWidth = 1920, kAvcHeight = 1080, kAvcCodedHeight = 1088, kAvcLevel = 42;
constexpr uint32_t kWideAvcWidth = 4096, kWideAvcHeight = 2160, kWideAvcCodedHeight = 2176, kWideAvcLevel = 52;
constexpr unsigned kWideAvcMaxN = 10;
struct AvcGeometry {
  static constexpr unsigned MaxN = 16, ScratchCount = 4;
  uint32_t width = 0, height = 0, stride = 0, scanlines = 0;
  uint32_t uvOffset = 0, raw = 0, dpb = 0;
  uint32_t bin = 0, comvPerPicture = 0, nonComv = 0, line = 0;
  static constexpr uint64_t align(uint64_t x, uint64_t n) { return (x + n - 1) / n * n; }
  static constexpr uint64_t ceil(uint64_t x, uint64_t n) { return (x + n - 1) / n; }
  // Above 1920x1088 the layout needs the wide reservation and holds kWideAvcMaxN pictures instead of 16.
  static constexpr bool wide(uint32_t w, uint32_t h) { return w > 1920 || h > kAvcCodedHeight; }
  bool configure(uint32_t w, uint32_t h) {
    *this = AvcGeometry{};
    if (!w || !h || (w & 1) || (h & 1) || w > kWideAvcWidth || h > kWideAvcCodedHeight) return false;
    const uint64_t sw = align(w, 128), sh = align(h, 32), mbw = ceil(w, 16), mbh = ceil(h, 16);
    const uint64_t y = sw * sh, uv = sw * align(ceil(sh, 2), 16);
    // UBWC reference pictures have separate 4 KiB-aligned metadata and planes.
    const uint64_t reference = align(align(ceil(sw, 32), 64) * align(ceil(sh, 8), 16), 4096) +
      align(y, 4096) + align(align(ceil(sw / 2, 16), 64) * align(ceil(sh / 2, 8), 16), 4096) +
      align(sw * align(sh / 2, 32), 4096);
    const uint64_t pixels = align(w, 16) * align(h, 16);
    const uint64_t binPixels = pixels < 1280 * 736 ? 1280 * 736 : pixels;
    const uint64_t yuv = binPixels * 3 / 2;
    const uint64_t bins = 4 * (align(yuv / 4, 256) + align(yuv * 3 / 4, 256));
    const uint64_t halfRows = ceil(mbh, 2);
    const uint64_t motion = align(align(align(mbw * 128, 16) * halfRows, 64) * 2, 512) +
      align(align(align(mbw * 4, 16) * halfRows, 64) * 2, 512) + 512;
    const uint64_t slices = ceil(align(h, 32), 16) * 48;
    const uint64_t commands = slices < 1800 ? slices : 1800;
    const uint64_t vpp = commands * 512;
    const uint64_t non = align(commands * 128, 256) + align(vpp < 1048576 ? vpp : 1048576, 256) + 65536;
    uint64_t top = align(align(w, 32) / 32 * 256, 256) + 31 * 256;
    if (top < 32 * align(h, 8)) top = 32 * align(h, 8);
    const uint64_t opb = 2 * top + 2 * align(align(h, 8) / 2 * 64, 32);
    const uint64_t lines = align(640 * align(w, 16) * 3, 256) + align(64 * mbw, 256) +
      4 * align(64 * mbh, 256) + align(16 * mbw, 256) + 4 * align(16 * mbh, 256) +
      align(384 * mbw, 256) + align(128 * mbw, 256) + 2 * align(align(h, 16) * 32, 256) +
      align(ceil(w, 64) * ceil(h, 64) * 128, 256) + opb;
    const uint64_t rawSize = align(y + uv, 4096);
    if (rawSize > UINT32_MAX || reference > UINT32_MAX || bins > UINT32_MAX ||
        motion * MaxN + 512 > UINT32_MAX || non > UINT32_MAX || lines > UINT32_MAX) return false;
    width = w; height = h; stride = uint32_t(sw); scanlines = uint32_t(sh);
    uvOffset = uint32_t(y); raw = uint32_t(rawSize); dpb = uint32_t(reference);
    bin = uint32_t(bins); comvPerPicture = uint32_t(motion); nonComv = uint32_t(non); line = uint32_t(lines);
    return true;
  }
  uint32_t scratchBytes(unsigned i, unsigned n) const {
    if (!width || !n || n > MaxN) return 0;
    return i == 0 ? bin : i == 1 ? comvPerPicture * n + 512 : i == 2 ? nonComv : i == 3 ? line : 0;
  }
};
// Four-pipe VPU35 HEVC. References use QC08C/QC10C, while the CPU-visible
// output is linear NV12/P010. Stride is always bytes, including P010's two
// bytes per sample; the HFI pixel-stride property must convert it separately.
struct HevcGeometry {
  static constexpr unsigned MaxN = 10, ScratchCount = 4;
  // Includes the reference port's bounded three-dimensional SEI userdata.
  static constexpr uint32_t PersistBytes = 422144;
  uint32_t width = 0, height = 0, bitDepth = 0, stride = 0, scanlines = 0;
  uint32_t uvOffset = 0, raw = 0, dpb = 0;
  uint32_t bin = 0, comvPerPicture = 0, nonComv = 0, line = 0;
  static constexpr uint64_t align(uint64_t x, uint64_t n) { return (x + n - 1) / n * n; }
  static constexpr uint64_t ceil(uint64_t x, uint64_t n) { return (x + n - 1) / n; }
  // NV12/P010 linear output and UBWC reference planes shared with Iris VP9.
  bool pictureLayout(uint32_t w, uint32_t h, uint32_t depth) {
    const uint64_t sw = align(uint64_t(w) * (depth == 10 ? 2 : 1), depth == 10 ? 256 : 128);
    const uint64_t sh = align(h, 32), halfHeight = ceil(h, 2), y = sw * sh;
    const uint64_t rawSize = align(y + sw * align(halfHeight, 16), 4096);
    uint64_t reference = 0;
    if (depth == 8) {
      reference = align(align(ceil(w, 32), 64) * align(ceil(h, 8), 16), 4096) +
        align(align(w, 128) * align(h, 32), 4096) +
        align(align(ceil(w / 2, 16), 64) * align(ceil(h / 2, 8), 16), 4096) +
        align(align(w, 128) * align(h / 2, 32), 4096);
    } else {
      const uint64_t packedStride = align(uint64_t(w) * 4 / 3, 256);
      reference = align(align(ceil(w, 48), 64) * align(ceil(h, 4), 16), 4096) +
        align(packedStride * align(h, 16), 4096) +
        align(align(ceil(ceil(w, 2), 24), 64) * align(ceil(halfHeight, 4), 16), 4096) +
        align(packedStride * align(halfHeight, 16), 4096);
    }
    if (rawSize > UINT32_MAX || reference > UINT32_MAX) return false;
    width = w; height = h; bitDepth = depth; stride = uint32_t(sw); scanlines = uint32_t(sh);
    uvOffset = uint32_t(y); raw = uint32_t(rawSize); dpb = uint32_t(reference);
    return true;
  }
  bool configure(uint32_t w, uint32_t h, uint32_t depth) {
    *this = HevcGeometry{};
    if (!w || !h || (w & 1) || (h & 1) || w > 3840 || h > 2176 || (depth != 8 && depth != 10)) return false;
    if (!pictureLayout(w, h, depth)) return false;
    const uint64_t pixels = align(w, 16) * align(h, 16);
    const uint64_t binPixels = pixels < 1280 * 736 ? 1280 * 736 : pixels;
    const uint64_t bins = 8 * align(binPixels * 3 / 4, 256);
    const uint64_t motion = align(ceil(w, 16) * ceil(h, 16) * 256, 512);
    const uint64_t cells = (align(w, 64) / 16) * (align(h, 64) / 16);
    const uint64_t commandCells = align(cells * 32, 256);
    const uint64_t commands = commandCells < 3601 ? commandCells : 3601;
    const uint64_t vpp = align(commands, 4) * 512;
    const uint64_t non = align(commands * 128, 256) + align(vpp < 1048576 ? vpp : 1048576, 256) +
      align(32 * 20 * 22 * 4, 256) + align(4 * cells, 256) + align(32 * 2048, 256) + 4096;
    // The left edge accounts for the largest of the 16/32/64-pixel CTU cases.
    const uint64_t left = (uint64_t(h) + 63) / 8 * 16;
    uint64_t top = align(align(w, 32) / 32 * 256, 256) + 31 * 256;
    if (top < 32 * align(h, 8)) top = 32 * align(h, 8);
    const uint64_t opb = 2 * top + 2 * align(align(h, 8) / 2 * 64, 32);
    const uint64_t lines = align(640 * (align(w, 64) + 8) * 2, 256) +
      align(64 * align(w, 64) / 16, 256) + 4 * align(64 * align(h, 64) / 16, 256) +
      4 * align(left, 256) + align(128 * ceil(w, 16), 256) + align(384 * align(w, 16) / 16, 256) +
      align(ceil(w, 64) * 128, 256) + 4 * align(ceil(h, 64) * 128, 256) +
      4 * align(align(h, 16) * 32, 256) + align(ceil(w, 64) * ceil(h, 64) * 128, 256) + opb;
    if (bins > UINT32_MAX ||
        motion * MaxN + 512 > UINT32_MAX || non > UINT32_MAX || lines > UINT32_MAX) return false;
    bin = uint32_t(bins); comvPerPicture = uint32_t(motion); nonComv = uint32_t(non); line = uint32_t(lines);
    return true;
  }
  uint32_t scratchBytes(unsigned i, unsigned n) const {
    if (!width || !n || n > MaxN) return 0;
    return i == 0 ? bin : i == 1 ? comvPerPicture * n + 512 : i == 2 ? nonComv : i == 3 ? line : 0;
  }
};
// Linux iris_vpu_buffer.c:113-124 (BIN), 285-294 (PERSIST), 676-715 (LINE)
// and 2373-2393 (output count). Input slots follow iris_buffer.c:393-416.
// Four-pipe VPU35 VP9. References use QC08C/QC10C and the CPU-visible output is
// linear NV12/P010 exactly as HEVC's (the HevcGeometry formulas, reused
// verbatim); the VP9-specific sizes are the bitstream inputs (doubled), the
// fixed resolution-independent PERSIST and the BIN/LINE scratch. COMV and
// NON_COMV are not provisioned (iris_vpu_dec_comv_size/non_comv_size return 0).
struct Vp9Geometry {
  static constexpr unsigned MaxN = 9, ScratchCount = 2;   // PSC's firmware minimum is 9 (iris_buffer.c output_min_count)
  // iris_vpu_buffer.c hfi_buffer_persist_vp9d: 36x3840 probability + COMV-in-PERSIST 128x68x1024 + superframe 256 +
  // UDC 512 + 32x512 tile offsets + 32x6144 frame info + 4096 HDR10. Fixed, resolution-independent.
  static constexpr uint32_t PersistBytes = 9268992;
  // VP9 div_factor 1: 36864 MBs x 256 x 3/2 per input slot (double AVC/HEVC's 7077888).
  static constexpr uint32_t InputBytes = 14155776;
  uint32_t width = 0, height = 0, bitDepth = 0, stride = 0, scanlines = 0;
  uint32_t uvOffset = 0, raw = 0, dpb = 0;
  uint32_t bin = 0, line = 0;
  static constexpr uint64_t align(uint64_t x, uint64_t n) { return (x + n - 1) / n * n; }
  static constexpr uint32_t ceilDiv(uint32_t x, uint32_t n) { return (x + n - 1) / n; }
  bool configure(uint32_t w, uint32_t h, uint32_t depth) {
    *this = Vp9Geometry{};
    if (!w || !h || (w & 1) || (h & 1) || w > 4096 || h > 2176 || (depth != 8 && depth != 10)) return false;
    HevcGeometry base;
    if (!base.pictureLayout(w, h, depth)) return false;
    stride = base.stride; scanlines = base.scanlines; uvOffset = base.uvOffset;
    raw = base.raw; dpb = base.dpb;
    // hfi_buffer_bin_vp9d: hdr 1/2 + res 3/2 x concurrency 2 over
    // max(ALIGN16(w)xALIGN16(h)x3/2, 1280x736x3/2), per-pipe ALIGN, four pipes.
    const uint32_t yuv = align(w, 16) * align(h, 16) * 3 / 2;
    const uint32_t m = yuv < (1280 * 736 * 3) / 2 ? (1280 * 736 * 3) / 2 : yuv;
    const uint64_t hdr = align(uint64_t(m) / 4, 256), res = align(uint64_t(m) * 3 / 4, 256);
    const uint64_t bins = (hdr + res) * 4;
    // hfi_iris3_vp9d_lb_size + size_vpss_lb (split mode: the OPB writes the
    // linear output) + 4096, four pipes.
    const uint32_t feLeft = max3(ceilDiv(h, 16) * 64, ceilDiv(h, 32) * 64, ceilDiv(h, 64) * 64);
    const uint32_t seLeft = max3(ceilDiv(h, 16) * 16, ceilDiv(h, 32) * 16, ceilDiv(h, 64) * 16);
    const uint32_t aw = align(align(w, 8), 64);
    const uint32_t vspTop = (aw >> 6) * 64 * 8 + 256;
    const uint32_t feTopCtrl = (align(w, 64) + 8) * 10 * 2;
    const uint32_t recon = align(align(h, 8) / 2 * 64, 32);
    const uint32_t seTop = ceilDiv(w, 16) * 64;
    const uint32_t peTop = (aw >> 6) * 176;
    const uint32_t feTopData = (aw + 8) * 10 * 2;
    const uint32_t qp = ceilDiv(w, 64) * ceilDiv(h, 64) * 128;
    const uint32_t top = max3(align(align(w, 32) / 32 * 256, 256) + 31 * 256, 32 * align(h, 8), 0);
    const uint32_t llb = align(align(h, 8) / 2 * 64, 32);
    const uint64_t lines = align(feLeft, 256) * 4 + align(seLeft, 256) * 4 + align(vspTop, 256) +
      align(feTopCtrl, 256) + 2 * align(recon, 256) + align(seTop, 256) + align(peTop, 256) +
      align(feTopData, 256) + align(qp, 256) + top + top + llb + llb + 4096;
    if (bins > UINT32_MAX || lines > UINT32_MAX) return false;
    width = w; height = h; bitDepth = depth; bin = uint32_t(bins); line = uint32_t(lines);
    return true;
  }
  uint32_t scratchBytes(unsigned i, unsigned) const {
    return width && i == 0 ? bin : width && i == 1 ? line : 0;
  }
  // Layout::populate: eight-bit wide VP9 uses two input slots, two scratch
  // generations and n DPB/RAW pairs. Each slot ends on a 16 KiB invalid guard.
  static uint64_t arenaBytes(uint32_t w, uint32_t h, unsigned n) {
    Vp9Geometry g;
    if (!n || n > MaxN || !g.configure(w,h,8)) return 0;
    const auto slot = [](uint32_t bytes) { return align(bytes,16384) + 16384; };
    return align(2 * slot(InputBytes) + slot(PersistBytes) + 2 * (slot(g.bin) + slot(g.line)) +
                 n * (slot(g.dpb) + slot(g.raw)), 2u << 20);
  }
private:
  static uint32_t max3(uint32_t a, uint32_t b, uint32_t c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }
};
// Four-pipe VPU35 AV1 (Main, 8-bit NV12 only). References use QC08C and the
// CPU-visible output is linear NV12 exactly as HEVC's/VP9's (the HevcGeometry
// formulas, reused verbatim). The AV1-specific sizes, from the pinned
// iris_vpu_buffer.c: hfi_buffer_bin_av1d (the hw bin buffer, hdr/res 2/2),
// hfi_buffer_comv_av1d (2*ALIGN(max(lcu64*512, lcu128*2816),256) per unit),
// hfi_buffer_line_av1d (the lb terms + the OPB row + VPSS, doubled for is_opb),
// the fixed PERSIST (headers/prob-tables/tile-offsets live here, unlike VP9's
// separate frame-info buffers) and the AV1-only PARTIAL/IBC scratch
// (max of the NV12-UBWC and TP10-UBWC ibc forms). No NON_COMV.
struct Av1Geometry {
  static constexpr unsigned MaxN = 11, ScratchCount = 4;   // the firmware's output minimum is 11 (iris_buffer.c output_min_count), DPB 11 always
  // hfi_buffer_persist_av1d(0,0,0): 2x768 sequence + 512 metadata + 16x(65536+3328) tile-offset/QM +
  // 16x(1280+2x22784) frame headers/prob tables + 4096 HDR10 + 16x512, 256-aligned. Fixed, resolution-independent.
  static constexpr uint32_t PersistBytes = 1865728;
  // AV1 keeps the AVC/HEVC div_factor 2 at <= 4K (iris_buffer.c): VP9's doubling does NOT apply.
  static constexpr uint32_t InputBytes = 7077888;
  uint32_t width = 0, height = 0, bitDepth = 0, stride = 0, scanlines = 0;
  uint32_t uvOffset = 0, raw = 0, dpb = 0;
  uint32_t bin = 0, comvPerUnit = 0, line = 0, partial = 0, partialCapacity = 0;
  static constexpr uint64_t align(uint64_t x, uint64_t n) { return (x + n - 1) / n * n; }
  static constexpr uint32_t ceilDiv(uint32_t x, uint32_t n) { return (x + n - 1) / n; }
  bool configure(uint32_t w, uint32_t h, uint32_t depth) {
    *this = Av1Geometry{};
    if (!w || !h || (w & 1) || (h & 1) || w > 4096 || h > 2176 || depth != 8) return false;
    HevcGeometry base;
    if (!base.configure(w, h, depth)) return false;
    stride = base.stride; scanlines = base.scanlines; uvOffset = base.uvOffset;
    raw = base.raw; dpb = base.dpb;
    // hfi_buffer_bin_av1d: ALIGN16(w)xALIGN16(h), yuv floored at the 1280x736 threshold,
    // hdr = res = 2x yuv, each split over four pipes and 256-aligned per pipe.
    const uint32_t w16 = align(w, 16), h16 = align(h, 16);
    const uint64_t yuv = uint64_t(w16) * h16 <= uint64_t(1280) * 736 ? uint64_t(1280 * 736) * 3 / 2 : uint64_t(w16) * h16 * 3 / 2;
    const uint64_t bin = align(yuv * 2 / 4, 256) * 4 + align(yuv * 2 / 4, 256) * 4;
    // hfi_buffer_comv_av1d per queue: 2*ALIGN(max(lcu64*512, lcu128*2816),256); the unit count multiplies at scratchBytes.
    const uint64_t lcu64 = uint64_t(ceilDiv(w, 64)) * ceilDiv(h, 64), lcu128 = uint64_t(ceilDiv(w, 128)) * ceilDiv(h, 128);
    const uint64_t comvUnit = 2 * align(lcu64 * 512 > lcu128 * 2816 ? lcu64 * 512 : lcu128 * 2816, 256);
    // hfi_buffer_line_av1d(is_opb=true, 4 pipes): the lb terms, the larger OPB row, then the VPSS
    // lb, the whole doubled and 256-aligned (split mode: the OPB writes the linear output).
    const uint32_t aw = align(w, 128), ah = align(h, 128);
    const uint32_t feTopData = aw * ((16u * 10u) >> 3) + (aw / 2) * (((16u * 6u) >> 3)) * 2;
    const uint32_t feLeftData = 32 * (ah + ah / 64 * 16) + 16 * (ah / 2 + ah / 64 * 8) * 2 +
      24 * (ah + ah / 64 * 16) + 24 * (ah / 2 + ah / 64 * 12) * 2 +
      24 * (ah + ah / 64 * 16) + 16 * (ah + ah / 64 * 16) + 16 * (ah / 2 + ah / 64 * 12) * 2;
    const uint32_t feTopCtrl = 10 * ceilDiv(w, 64) * (128u / 8u);
    const uint32_t feLeftCtrl = 16 * (ah / 16 + ah / 64) + 3 * 16 * (ah / 64);
    const uint32_t seTopCtrl = ceilDiv(w, 8) * (128u / 8u);
    const uint32_t seLeftCtrl = max3(ceilDiv(h, 16) * 16, ceilDiv(h, 32) * 16, ceilDiv(h, 64) * 16);
    const uint32_t peTopData = max3(ceilDiv(w, 16) * 96, ceilDiv(w, 32) * 192, ceilDiv(w, 64) * 384);
    const uint32_t vspTop = max2(ceilDiv(w, 64) * 1280, ceilDiv(w, 128) * 2304);
    const uint32_t recon = align(h, 8) / 2 * 64;
    const uint32_t qp = ceilDiv(w, 64) * ceilDiv(h, 64) * 128;
    const uint32_t opb8 = (ceilDiv(align(w, 128), 32) + (64 - 1)) * 256;    // NV12-UBWC Y tile 32
    const uint32_t opb10 = (ceilDiv(align(w, 256), 48) + (64 - 1)) * 256;   // TP10-UBWC Y tile 48, 64 tile columns max
    const uint32_t opb = opb8 > opb10 ? opb8 : opb10;
    const uint32_t lb = align(feTopData, 256) + align(feTopCtrl, 256) + align(feLeftData, 256) * 4 +
      align(feLeftCtrl, 256) * 4 + align(seLeftCtrl, 256) * 4 + align(seTopCtrl, 256) +
      align(peTopData, 256) + align(vspTop, 256) + align(recon, 256) * 2 + align(qp, 256);
    uint32_t top = align(align(w, 32) / 32 * 256, 256) + 31 * 256;          // size_vpss_lb: (MAX_TILE_COLUMNS-1)*256
    if (top < 32 * align(h, 8)) top = 32 * align(h, 8);
    const uint32_t llb = align(align(h, 8) / 2 * 64, 32);
    const uint64_t lines = align(align(lb + opb, 256) + top * 2 + llb * 2, 256) * 2;
    // hfi_buffer_ibc_av1d: the IBC scratch is the larger of its NV12-UBWC and TP10-UBWC forms.
    const uint32_t yW = align(w, 128), yH = align(h, 32), uvH = align(ceilDiv(h, 2), 32);
    const uint64_t nv12 = align(uint64_t(yW) * yH, 4096) + align(uint64_t(yW) * uvH, 4096) +
      align(uint64_t(align(ceilDiv(w, 32), 64)) * align(ceilDiv(h, 8), 16), 4096) +
      align(uint64_t(align(ceilDiv(w / 2, 16), 64)) * align(ceilDiv(h / 2, 8), 16), 4096);
    const uint32_t th = align(h, 16), tuvH = align(ceilDiv(h, 2), 16);
    const uint64_t tp10Meta = align(uint64_t(align(ceilDiv(w, 48), 64)) * align(ceilDiv(h, 4), 16), 4096) +
      align(uint64_t(align(ceilDiv(w / 2, 24), 64)) * align(ceilDiv(h / 2, 4), 16), 4096);
    const auto ibcBytes = [&](uint32_t tp10Width) {
      const uint64_t stride = align(uint64_t(tp10Width) * 4 / 3, 256);
      const uint64_t tp10 = align(stride * th, 4096) + align(stride * tuvH, 4096) + tp10Meta;
      return align(nv12 > tp10 ? nv12 : tp10, 256);
    };
    // Iris applies Linux's bitwise ALIGN to 192. After adding 191, its mask
    // retains bit 6 and bits 8 and above. Within each 256-pixel block bit 6
    // can drop again, so reserve for the largest masked width seen so far.
    const uint32_t biased = w + 191;
    const uint32_t widest = (biased & ~255u) + ((biased & 255u) >= 64 ? 64 : 0);
    const uint64_t ibc = ibcBytes(biased & ~191u), ibcCapacity = ibcBytes(widest);
    if (bin > UINT32_MAX || lines > UINT32_MAX || ibcCapacity > UINT32_MAX || comvUnit > UINT32_MAX) return false;
    width = w; height = h; bitDepth = depth;
    this->bin = uint32_t(bin); comvPerUnit = uint32_t(comvUnit); line = uint32_t(lines);
    partial = uint32_t(ibc); partialCapacity = uint32_t(ibcCapacity);
    return true;
  }
  uint32_t scratchBytes(unsigned i, unsigned n) const {
    if (!width || !n || n > MaxN) return 0;
    return i == 0 ? bin : i == 1 ? comvPerUnit * n : i == 2 ? line : i == 3 ? partial : 0;
  }
  // The span Layout::populate would reserve for a session at these reserved coded dims: two input
  // slots, PERSIST, two scratch generations of MaxN and MaxN DPB/RAW pairs, each buffer 16 KiB
  // aligned with its 16 KiB invalid guard, the whole 2 MiB aligned (Layout::arenaBytes). The wide
  // AV1 admission refuses before any allocation when this does not fit kArenaBytes.
  static uint64_t arenaBytes(uint32_t w, uint32_t h, unsigned n) {
    Av1Geometry g;
    if (!g.configure(w, h, 8) || !n || n > MaxN) return 0;
    uint64_t total = 0;
    const auto add = [&](uint64_t capacity) {
      total = ((total + 16383) & ~16383ull) + ((capacity + 16383) & ~16383ull) + 16384;
    };
    add(InputBytes); add(InputBytes); add(PersistBytes);
    for (unsigned set = 0; set < 2; ++set) {
      add(g.bin); add(g.comvPerUnit * n); add(g.line); add(g.partialCapacity);
    }
    for (unsigned i = 0; i < n; ++i) { add(g.dpb); add(g.raw); }
    return (total + 0x1fffff) & ~0x1fffffull;
  }
private:
  static uint32_t max2(uint32_t a, uint32_t b) { return a > b ? a : b; }
  static uint32_t max3(uint32_t a, uint32_t b, uint32_t c) { return a > b ? (a > c ? a : c) : (b > c ? b : c); }
};
} }
