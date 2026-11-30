// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// PianoVideo E1 (piano-video-enc=1) and the VT encoder: the portable half of one bounded native H.264/HEVC encode session on
// Iris (VPU35, HFI gen2). Portable (host tests in tests/enc_host.cpp and tests/enc_hevc_host.cpp).
//
// The specification (GPL-2.0, read only; nothing copied): Linux Iris at b5100d5f2e0b in linux-sm8750-piano
// (iris_venc.c streamon order, iris_hfi_gen2_command.c set_codec / set_config_params / get_port_from_buf_type / set_num_comv,
// iris_hfi_gen2.c inst_fw_cap_sm8550_enc / sm8550_venc_*_config_params / sm8550_enc_*_int_buf_tbl, iris_ctrls.c setters,
// iris_buffer.c NV12/P010 and bitstream sizes, iris_vpu_buffer.c iris_vpu33_buf_size for the internal buffers). The sizing
// functions below restate those formulas as pure functions of (codec, coded w x h, RC, stage); the tests pin them against the
// numbers produced by running the originals on the host at the reference pin (docs/drivers/video-encode.md, ANALYSIS.md 3.2).
// Property and buffer ids are the gen2 interface's numbers.
#pragma once
#include <stdint.h>
#include "VideoBuffers.h"

namespace pianovideo
{
namespace enc
{
// Require one explicit enable token on the merged boot line. Bare or conflicting keys leave E1 off.
template <unsigned N> inline bool bootEnabled(const char *args, const char (&key)[N])
{
  constexpr int keyLength = N - 1;
  bool enabled = false;
  while (*args) {
    while (*args == ' ' || *args == '\t') ++args;
    const char *end = args;
    while (*end && *end != ' ' && *end != '\t') ++end;
    const auto length = end - args;
    if (length >= keyLength && __builtin_memcmp(args, key, keyLength) == 0 &&
        (length == keyLength || args[keyLength] == '=')) {
      if (enabled || length != keyLength + 2 || args[keyLength + 1] != '1') return false;
      enabled = true;
    }
    args = end;
  }
  return enabled;
}
inline bool bootEnabled(const char *args) { return bootEnabled(args, "piano-video-enc"); }
inline bool vtBootEnabled(const char *args)
{
  return bootEnabled(args) && bootEnabled(args, "piano-video-vt-enc");
}
inline bool hevcBootEnabled(const char *args)
{
  return vtBootEnabled(args) && bootEnabled(args, "piano-video-enc-hevc");
}

// ------------------------------------------------------------------------------------------------ the interface's numbers
enum : uint32_t {
  PropCodec = 0x03000100, PropColorFormat = 0x03000101, PropBitstreamResolution = 0x03000103, PropStride = 0x03000104,
  PropCrop = 0x03000105, PropProfile = 0x03000107, PropLevel = 0x03000108, PropStage = 0x0300010a, PropFrameRate = 0x0300010c,
  PropBitDepth = 0x0300010f, PropCabac = 0x03000121, PropHostMaxCount = 0x03000123, PropDeblockingMode = 0x03000129,
  PropRateControl = 0x0300012a, PropTimeDeltaBasedRateControl = 0x0300012b, PropIrRandomPeriod = 0x03000131,
  PropTotalBitrate = 0x0300013b, PropRequestSyncFrame = 0x03000145, PropMaxGopFrames = 0x03000146, PropMaxBFrames = 0x03000147,
  PropQualityMode = 0x03000148, PropSeqHeaderMode = 0x03000149, PropFlip = 0x0300014c, PropColorInfo = 0x03000155,
  PropPictureType = 0x03000162, PropPeakBitrate = 0x0300017c, PropRawResolution = 0x03000178, PropComvCount = 0x03000193,
};
enum : uint32_t { PayloadU32 = 1, PayloadStructure = 5, PayloadQ16 = 8, PayloadEnum = 9, Payload32Packed = 10, Payload64Packed = 13 };
enum : uint32_t { PortNone = 0, PortBitstream = 1, PortRaw = 2 };
enum : uint32_t { CodecEncodeAvc = 2, CodecEncodeHevc = 4, HeaderJoined = 2, SyncWithoutHeader = 1 };
// HFI_RATE_CONTROL (iris_hfi_gen2_defines.h:69-74) and the work stages (iris_ctrls.c iris_set_stage: encoder CBR -> stage 1).
enum : uint32_t { RcVbrCfr = 0, RcCbrCfr = 1, RcCq = 2, RcOff = 3, RcCbrVfr = 4, RcLossless = 5, Stage1 = 1, Stage2 = 2 };
// HFI_COLOR_FMT (iris_hfi_gen2_defines.h:192-195); BIT_DEPTH (iris_platform_common.h REGISTER_BIT_DEPTH).
enum : uint32_t { ColorNv12 = 1, ColorP010 = 3, ColorTp10Ubwc = 4, BitDepth8 = 8 << 16 | 8, BitDepth10 = 10 << 16 | 10 };
// Profiles and levels are the V4L2 menu enum values the HFI payload carries (iris_set_profile / iris_set_u32_enum;
// v4l2-controls.h + the sm8550 encoder cap table iris_hfi_gen2.c:1186-1260).
enum : uint32_t {
  AvcBaseline = 0, AvcConstrainedBaseline = 1, AvcMain = 2, AvcHigh = 4, AvcConstrainedHigh = 17,
  HevcMain = 0, HevcMainStill = 1, HevcMain10 = 2,
};
// AVC levels 1.0..6.0 (1B=1); default 5.0=14. HEVC levels 1..6.2; default 5=7.
enum : uint32_t {
  AvcLevel10 = 0, AvcLevel1B = 1, AvcLevel13 = 4, AvcLevel30 = 8, AvcLevel31 = 9, AvcLevel32 = 10, AvcLevel40 = 11,
  AvcLevel41 = 12, AvcLevel42 = 13, Level50 = 14, AvcLevel51 = 15, AvcLevel52 = 16, AvcLevel60 = 17,
  HevcLevel1 = 0, LevelHevc50 = 7, HevcLevel62 = 12,
};
// The entropy rule (iris_ctrls.c:886-908): CABAC by default, Baseline/Constrained-Baseline forced CAVLC.
constexpr bool entropyCabac(uint32_t codec, uint32_t profile)
{
  return codec != CodecEncodeAvc || (profile != AvcBaseline && profile != AvcConstrainedBaseline);
}
// HFI bitrate clamps (iris_ctrls.c iris_set_bitrate_gen2: HEVC forced CABAC 160M; AVC CABAC 160M, CAVLC 220M).
constexpr uint32_t kAvcMaxBitrateCavlc = 220000000, kAvcMaxBitrateCabac = 160000000, kHevcMaxBitrateHardware = 160000000;
constexpr uint32_t maxHfiBitrate(uint32_t codec, uint32_t profile)
{
  return codec == CodecEncodeHevc ? kHevcMaxBitrateHardware
                                  : entropyCabac(codec, profile) ? kAvcMaxBitrateCabac : kAvcMaxBitrateCavlc;
}
constexpr uint32_t stageFor(uint32_t rc) { return rc == RcCbrCfr ? Stage1 : Stage2; }
constexpr uint32_t HostMaxCount = 64, ComvCount = 4;   // BUFFER_HOST_MAX_COUNT and the COMV count the session sends
// HFI encoder buffer types (DPB is the SCRATCH_2 reconstruction allocation).
enum : uint32_t { BufBitstream = 1, BufRaw = 2, BufDpb = 6, BufBin = 7, BufLine = 8, BufArp = 9, BufComv = 10, BufNonComv = 11, BufVpss = 13 };
// Picture types of HFI_PROP_PICTURE_TYPE (gen2): IDR 1, P 2, B 4, I 8.
enum : uint32_t { PictureIdr = 1, PictureP = 2, PictureB = 4, PictureI = 8 };
constexpr uint32_t kColorInfoUnspecified = 0x14000003;   // matrix reserved (3), video format unspecified (5 << 26)
// HFI transfer/primaries/matrix values for the HDR container (iris_hfi_common.h:57,80,82,95).
constexpr uint32_t TransferPq = 16, TransferHlg = 18, PrimariesBt2020 = 9, MatrixBt2020NonConstant = 9;
// iris_hfi_gen2_get_color_info (packet.c:79-90) at the shipped shape: video format unspecified,
// limited range, video-signal-type present with full-range clear (the 420v contract). transfer 0
// keeps today's unspecified information set; a transfer implies a described BT.2020 container.
constexpr uint32_t colorInfo(uint32_t transfer, uint32_t primaries, uint32_t matrixCoeff)
{
  const uint32_t base = kColorInfoUnspecified | (1u << 29);
  return transfer ? ((base & ~0xffu) | matrixCoeff | (1u << 24) | (transfer << 8) | (primaries << 16)) : base;
}
constexpr uint32_t kFlagLast = 0x10000000, kFlagReadonly = 0x10, kFlagReleaseDone = 1, kHostNonSecure = 0x200;

// ------------------------------------------------------------------------- VPU35 internal buffer sizes (iris_vpu33_buf_size)
// Pure functions of the coded dimensions, evaluated exactly as the Linux sizing routines do (all u32, ALIGN to 256 unless
// stated). four pipes, one reference, eight-bit unless said otherwise, no scaling requested by the client.
struct Internal {
  uint32_t bin, comv, nonComv, line, dpb, vpss;
};
constexpr uint32_t align(uint32_t v, uint32_t a) { return (v + a - 1) / a * a; }
constexpr unsigned kPipes = 4, kColFrames = 6, kRefs = 1;
constexpr uint32_t kArpBytes = 204800;
constexpr uint32_t kLcu(uint32_t codec) { return codec == CodecEncodeHevc ? 32u : 16u; }

// size_bin_bitstream_enc: the internal bitstream estimate. The x1.25 is unconditional (the comment: size considering
// 10-bit by default); OFF/CQ doubles.
constexpr uint32_t binBitstreamEstimate(uint32_t w, uint32_t h, uint32_t rc)
{
  const uint32_t aw = align(w, 32), ah = align(h, 32);
  uint32_t fs = w * h * 3;
  const uint32_t mbs = (align(ah, 16) * align(aw, 16)) / 256;
  if (mbs < 3680) fs <<= 1;
  else if (mbs <= 36864) fs >>= 2;
  else fs >>= 3;
  if (rc == RcOff || rc == RcCq) fs <<= 1;
  return align(fs * 5 / 4, 4096);
}
// hfi_buffer_bin_enc. Stage 1 (CBR) has one full-width group sized aw*ah*3; stage 2 three 17/10 groups.
constexpr uint32_t binSize(uint32_t w, uint32_t h, uint32_t rc, uint32_t stage, uint32_t lcu = 16, uint32_t pipes = kPipes)
{
  const uint32_t aw = align(w, lcu), ah = align(h, lcu);
  uint32_t bitstream = align(binBitstreamEstimate(w, h, rc), 256), groups = 3;
  if (stage == Stage2) bitstream = align(bitstream * 17 / 10, 256);
  else {
    groups = 1;
    bitstream = align(aw * ah * 3, 256);
  }
  uint32_t single = pipes > 2 ? bitstream / 2 : bitstream;
  const uint32_t sao = 64 * (((w + 32) * (h + 32)) >> 10) + 384;
  single = align(sao + align(single, 256), 256);
  return align(single * pipes, 256) * groups + 512;
}
// hfi_buffer_comv_enc (num_recon = kRefs, passed as refs+1; the collocated-RC term is fixed at six frames).
constexpr uint32_t comvSize(uint32_t w, uint32_t h, uint32_t lcu = 16, uint32_t hevc = 0, uint32_t refs = kRefs)
{
  const uint32_t wl = (w + lcu - 1) / lcu, hl = (h + lcu - 1) / lcu, n = wl * hl;
  const uint32_t mv = hevc ? 16 * ((n << 2) + 32) : 3 * 16 * (n + 32);
  const uint32_t rc = (((((w + 15) >> 4) + 7) >> 3) * 16 * 2 * ((h + 15) >> 4));
  return align(mv, 256) * (refs + 1) + align(rc, 256) * kColFrames;
}
// size_frame_rc_buf_size.
constexpr uint32_t frameRcSize(uint32_t hevc, uint32_t heightCoded, uint32_t pipes = kPipes)
{
  uint32_t s = hevc ? 256 + 16 * (14 + (((heightCoded >> 5) + 7) >> 3)) : 256 + 16 * (14 + (((heightCoded >> 4) + 7) >> 3));
  s *= 11;
  if (pipes > 1) s = align(s, 256) * pipes;
  return align(s, 512) * kColFrames;
}
// hfi_buffer_non_comv_enc (+ SIZE_ONE_SLICE_BUF for HEVC).
constexpr uint32_t nonComvSize(uint32_t w, uint32_t h, uint32_t lcu = 16, uint32_t hevc = 0, uint32_t pipes = kPipes)
{
  const uint32_t wl = (w + lcu - 1) / lcu, hl = (h + lcu - 1) / lcu, n = wl * hl;
  const uint32_t hc = hl * lcu, wc = wl * lcu;
  const uint32_t lcumb = (hc / lcu) * ((wc + lcu * 8) / lcu);
  return align(256 + (n << 4), 256) + 20480 + (2048 + 4096) + frameRcSize(hevc, hc, pipes) + align(256 + 4 * n, 256) +
         align(256 + (n >> 3), 256) + 98304 + 2816 + 2 * align(16 * ((lcumb + 7) >> 3), 256) +
         align(((((n << 1) + 7) & ~7u)) * 3, 256) + (hevc ? 256u : 0u);
}
// hfi_buffer_line_enc_vpu33: the base line buffers plus the VPU33 VPSS line storage.
constexpr uint32_t lineSize(uint32_t w, uint32_t h, uint32_t lcu = 16, uint32_t hevc = 0, bool tenBit = false, uint32_t pipes = kPipes)
{
  const uint32_t wl = (w + lcu - 1) / lcu, hl = (h + lcu - 1) / lcu;
  const uint32_t wc = wl * lcu, hc = hl * lcu;
  const uint32_t bd = tenBit ? 10u : 8u;
  const uint32_t data = align(bd * wc + 1024, 256) + 2 * align((bd * wc + 1024) >> 1, 256);
  uint32_t leftCtrl = hevc ? (hc + 32) / 32 * 4 * 16 : (hc + 15) / 16 * 5 * 16;
  if (pipes > 1) leftCtrl = align(leftCtrl + 512, 512) * pipes;
  const uint32_t leftRecon = ((uint32_t(tenBit) + 1) * 2 * hc + 256 + (256 << (pipes - 1)) - 1) & ~((256 << (pipes - 1)) - 1);
  const uint32_t topFe = hevc ? align(64 * (wc >> 5), 256) : align(256 + 16 * (wc >> 4), 256);
  const uint32_t leftFe = ((256 + 64 * (hc >> 4)) + (256 << (pipes - 1)) - 1) & ~((256 << (pipes - 1)) - 1);
  const uint32_t metaY = align(256 + 64 * (hc / (8 * (tenBit ? 4u : 8u))), 256) * pipes;
  const uint32_t metaUv = align(256 + 64 * (hc / (4 * (tenBit ? 4u : 8u))), 256) * pipes;
  const uint32_t reconPix = align((tenBit ? 3u : 2u) * wc, 256);
  const uint32_t sde = align(256 + 16 * (wc >> 4), 256);
  const uint32_t saoTop = align(16 * (wc >> 5), 256);
  const uint32_t m = wc > hc ? wc : hc;
  const uint32_t t4 = (((m * 2 + 3) >> 2) << 4) + 256, l4 = (((8192 + 3) >> 2) << 5) + 64;
  const uint32_t t2 = (((m + 3) >> 2) << 4) + 256, l2 = (((m * 2 + 3) >> 2) << 5) + 64;
  const uint32_t vpss = align((l4 + l2) * 2 * pipes + (t4 + t2) * 2 + ((wc + 1) << 3) + (hc << 3) * pipes, 256);
  return 2 * align(wc, 256) + data + leftCtrl + leftRecon + topFe + leftFe * pipes + metaY + metaUv + reconPix + sde + saoTop + vpss;
}
// hfi_ubwc metadata (NV12C tiles 32x8) and one picture's reconstruction (size_enc_ref_buffer + metadata).
constexpr uint32_t reconMetadata(uint32_t w, uint32_t h)
{
  return align(align((w + 31) / 32, 64) * align((h + 7) / 8, 16), 4096);
}
constexpr uint32_t singleRefSize(uint32_t w, uint32_t h, bool tenBit = false)
{
  if (tenBit) {
    const uint32_t rawStride = ((w + 191) / 192) * 192;
    const uint32_t stride = align(4 * (rawStride / 3), 128);
    const uint32_t luma = align(align(h, 32) * stride, 4096);
    const uint32_t chroma = align(stride * align((h + 1) / 2, 32), 4096);
    const uint32_t mStride = align((w + 47) / 48, 64), mHeight = align((h + 3) / 4, 16);
    return luma + chroma + 2 * align(mStride * mHeight, 4096);
  }
  return (align(h, 32) + align(h >> 1, 32)) * align(w, 32) + 2 * reconMetadata(w, h);
}
// hfi_buffer_scratch2_enc aggregate: one picture's 128-aligned reconstruction times (refs+3), plus 4096.
constexpr uint32_t reconSize(uint32_t w, uint32_t h, bool tenBit = false, uint32_t refs = kRefs)
{
  if (tenBit) return singleRefSize(w, h, true) * (refs + 3) + 4096;
  const uint32_t body = (align(h, 32) + align(h >> 1, 32)) * align(w, 128) + 2 * reconMetadata(w, h);
  return body * (refs + 3) + 4096;
}
// hfi_buffer_vpss_enc: nonzero only when the padded raw and the coded bitstream formats differ (is_scaling_enabled).
constexpr uint32_t vpssSize(uint32_t stride, uint32_t scanlines, uint32_t codedWidth, uint32_t codedHeight, bool tenBit = false)
{
  return stride != codedWidth || scanlines != codedHeight ? singleRefSize(codedWidth, codedHeight, tenBit) : 0;
}

// ----------------------------------------------------------------------- the admitted envelope (ANALYSIS.md 4.2/4.4)
// Hardware envelope: the vendor XML's per-codec minimums, the session 139264 MBpf ceiling (8192x4352), MAX 8192. The first
// stage admits at most 4096x2160; bigger needs a hardware fact PianoVideo does not have yet.
constexpr uint32_t kMaxHardwareDimension = 8192, kSessionMaxMbpf = 139264;
constexpr uint32_t kAvcMinDimension = 128, kHevcMinDimension = 96;
constexpr uint32_t kStage1MaxWidth = 4096, kStage1MaxHeight = 2160;
constexpr uint32_t kNarrowWidth = 1920, kNarrowHeight = 1080;   // fits the 256 MiB arena backing
constexpr uint64_t kMaxPixelCount = uint64_t(kSessionMaxMbpf) * 256;
constexpr uint32_t kMinFps = 1, kMaxFps = 60, kMaxGop = 300, kMinBitrate = 100000, kMaxQuality = 100;
constexpr unsigned kMaxFrames = 120;
constexpr uint64_t kNsPerSecond = 1000000000ULL;

constexpr bool admittedDimension(uint32_t codec, uint32_t w, uint32_t h)
{
  const uint32_t minimum = codec == CodecEncodeHevc ? kHevcMinDimension : kAvcMinDimension;
  return w && h && w >= minimum && h >= minimum && w <= kMaxHardwareDimension && h <= kMaxHardwareDimension &&
         uint64_t(w) * h <= kMaxPixelCount;
}
constexpr bool admittedProfile(uint32_t codec, uint32_t profile, bool tenBit = false)
{
  return codec == CodecEncodeAvc
           ? (profile == AvcBaseline || profile == AvcConstrainedBaseline || profile == AvcMain || profile == AvcHigh ||
              profile == AvcConstrainedHigh)
           : (profile == HevcMain || profile == HevcMainStill || (profile == HevcMain10 && tenBit));
}
constexpr bool admittedLevel(uint32_t codec, uint32_t level)
{
  return codec == CodecEncodeAvc ? level <= AvcLevel60 : level <= HevcLevel62;
}
// 10-bit needs Main10 and Main10 needs 10-bit (the firmware refuses any other pairing); AVC stays 8-bit.
constexpr bool admittedDepthPair(uint32_t codec, uint32_t profile, bool tenBit)
{
  return codec == CodecEncodeHevc ? (tenBit ? profile == HevcMain10 : profile != HevcMain10) : !tenBit;
}

// ---------------------------------------------------------------------------------------------------------- the geometry
// Input NV12 (or P010) as iris_venc_s_fmt_input makes it; the coded size the bitstream port is told (codec-aligned) and the
// crop that brings it back to w x h. All internal sizes are the pure functions above at the coded dimensions.
struct Geometry {
  uint32_t width = 0, height = 0, stride = 0, scanlines = 0, uvScanlines = 0, uvOffset = 0, rawBytes = 0, bitstreamBytes = 0;
  uint32_t codedWidth = 0, codedHeight = 0;
  bool tenBit = false;
  Internal internal = {};
  constexpr bool configure(uint32_t w, uint32_t h, uint32_t codec = CodecEncodeAvc, uint32_t rc = RcVbrCfr, bool ten = false)
  {
    *this = Geometry{};
    // The hardware envelope itself (the vendor XML minimums, the per-session MBpf ceiling): outside it no
    // sizing is computed at all, so no unsigned overflow can reach the layout.
    if (!admittedDimension(codec, w, h)) return false;
    const uint32_t lcu = kLcu(codec);
    tenBit = ten;
    width = w;
    height = h;
    if (ten) {   // iris_yuv_buffer_size_p010
      stride = align(w * 2, 256);
      scanlines = align(h, 32);
      uvScanlines = align((h + 1) / 2, 16);
    } else {     // iris_yuv_buffer_size_nv12
      stride = align(w, 128);
      scanlines = align(h, 32);
      uvScanlines = align((h + 1) / 2, 16);
    }
    uvOffset = stride * scanlines;
    rawBytes = align(stride * scanlines + stride * uvScanlines, 4096);
    codedWidth = align(w, lcu);
    codedHeight = align(h, lcu);
    // iris_enc_bitstream_buffer_size at fmt_dst: CQ/OFF doubles below the uncompressed size.
    const uint32_t aw = align(codedWidth, 32), ah = align(codedHeight, 32);
    uint32_t bits = aw * ah * 3;
    const uint32_t yuv = bits >> 1;
    if (aw * ah > 4096u * 2176u) bits >>= 3;
    else if (aw * ah > 1280u * 720u) bits >>= 2;
    if ((rc == RcCq || rc == RcOff) && bits < yuv) bits <<= 1;
    bitstreamBytes = align(bits, 4096);
    const uint32_t hevc = codec == CodecEncodeHevc;
    internal.bin = binSize(codedWidth, codedHeight, rc, stageFor(rc), lcu);
    internal.comv = comvSize(codedWidth, codedHeight, lcu, hevc);
    internal.nonComv = nonComvSize(codedWidth, codedHeight, lcu, hevc);
    internal.line = lineSize(codedWidth, codedHeight, lcu, hevc, ten);
    internal.dpb = reconSize(codedWidth, codedHeight, ten);
    internal.vpss = vpssSize(stride, scanlines, codedWidth, codedHeight, ten);
    return true;
  }
  uint32_t rawResolution() const { return width << 16 | height; }
  uint32_t codedResolution() const { return codedWidth << 16 | codedHeight; }
  uint32_t codedCrop() const { return (codedWidth - width) << 16 | (codedHeight - height); }
};

// ------------------------------------------------------------------------------------------------------ the session settings
constexpr uint64_t frameNs(unsigned frame, uint32_t fps) { return uint64_t(frame) * kNsPerSecond / fps; }

inline unsigned frameIndex(uint64_t ns, uint32_t fps)
{
  // Bound the timestamp before multiplying. Invert floor(frame * 1e9 / fps)
  // with a ceiling division, then reject timestamps outside the exact schedule.
  if (!fps || fps > kMaxFps || ns > frameNs(kMaxFrames - 1, fps)) return kMaxFrames;
  const unsigned frame = unsigned((ns * fps + kNsPerSecond - 1) / kNsPerSecond);
  return frameNs(frame, fps) == ns ? frame : kMaxFrames;
}

struct Settings {
  uint32_t fps = 30, bitrate = 2000000, gop = 9, profile = AvcHigh, level = Level50;
  uint32_t rc = RcVbrCfr, peak = 0, quality = 0;
  uint32_t transfer = 0, primaries = 0, matrixCoeff = 0;   // 0 = the unspecified limited contract
  unsigned frames = 10;
  uint32_t codec = CodecEncodeAvc;
  bool tenBit = false;
};

// The native session's envelope: fps 1..60, RC VBR/CBR/CQ (OFF refused), the profile/level/entropy tables, bitrate at the
// entropy clamp, CQ quality 0..100, CBR peak >= target (the setter clamps up). B-frames stay 0 (a documented refusal).
constexpr bool admitted(const Settings &c)
{
  if (c.fps < kMinFps || c.fps > kMaxFps || c.bitrate < kMinBitrate || c.bitrate > maxHfiBitrate(c.codec, c.profile) ||
      c.gop < 1 || c.gop > kMaxGop || c.frames < 2 || c.frames > kMaxFrames)
    return false;
  if (c.rc != RcVbrCfr && c.rc != RcCbrCfr && c.rc != RcCq) return false;
  if (c.rc == RcCq && c.quality > kMaxQuality) return false;
  if (c.rc == RcCbrCfr && c.peak && c.peak < c.bitrate) return false;
  if (!admittedProfile(c.codec, c.profile, c.tenBit) || !admittedLevel(c.codec, c.level)) return false;
  // The PQ/HLG transfer rides the 10-bit HEVC lane in a described BT.2020 container.
  if (c.transfer && (c.codec != CodecEncodeHevc || !c.tenBit || (c.transfer != TransferPq && c.transfer != TransferHlg) ||
                     c.primaries != PrimariesBt2020 || c.matrixCoeff != MatrixBt2020NonConstant))
    return false;
  if (!c.transfer && (c.primaries || c.matrixCoeff)) return false;
  return admittedDepthPair(c.codec, c.profile, c.tenBit);
}

// ------------------------------------------------------------------------------------------------------- the properties
struct Prop {
  uint32_t id = 0, port = 0, payload = 0, words = 0, v[2] = {0, 0};
};
struct Script {
  Prop p[28];
  unsigned n = 0;
  void add(uint32_t id, uint32_t port, uint32_t payload, uint32_t a, uint32_t words = 1, uint32_t b = 0)
  {
    if (n < sizeof p / sizeof p[0]) p[n++] = Prop{id, port, payload, words, {a, b}};
  }
};
// sm8550_venc_input_config_params, on the raw port. The 10-bit lane (machdep.piano_video_enc_10bit) sets P010 and the
// bit-depth property; both ids are in the gen2 header (iris_hfi_gen2_defines.h:43,53).
inline Script inputConfig(const Geometry &g, uint32_t color = kColorInfoUnspecified)
{
  Script s;
  s.add(PropColorFormat, PortRaw, PayloadEnum, g.tenBit ? ColorP010 : ColorNv12);
  s.add(PropRawResolution, PortRaw, Payload32Packed, g.rawResolution());
  s.add(PropCrop, PortRaw, Payload64Packed, 0, 2, 0);
  s.add(PropStride, PortRaw, Payload64Packed, g.stride << 16 | g.scanlines, 2, g.stride << 16 | g.scanlines / 2);
  if (g.tenBit) s.add(PropBitDepth, PortRaw, PayloadU32, BitDepth10);
  s.add(PropColorInfo, PortRaw, Payload32Packed, color);
  return s;
}
// sm8550_venc_output_config_params, on the bitstream port.
inline Script outputConfig(const Geometry &g, const Settings &c)
{
  Script s;
  s.add(PropBitstreamResolution, PortBitstream, Payload32Packed, g.codedResolution());
  s.add(PropCrop, PortBitstream, Payload64Packed, 0, 2, g.codedCrop());
  s.add(PropFrameRate, PortBitstream, PayloadQ16, c.fps << 16);
  return s;
}
// iris_set_properties' encoder capability loop (cap enum order; each distinct property once, with the port its flags select:
// INPUT_PORT first, then OUTPUT_PORT, else none). Setters that send nothing with these values are left out (min/max/frame QP
// without a client value under VBR/CQ, rotation 0, LTR count 0, layers off).
inline Script capabilities(const Settings &c)
{
  Script s;
  s.add(PropProfile, PortBitstream, PayloadEnum, c.profile);
  s.add(PropLevel, PortBitstream, PayloadEnum, c.level);
  s.add(PropHostMaxCount, PortRaw, PayloadU32, HostMaxCount);
  s.add(PropHostMaxCount, PortBitstream, PayloadU32, HostMaxCount);
  s.add(PropStage, PortNone, PayloadU32, stageFor(c.rc));
  s.add(PropSeqHeaderMode, PortBitstream, PayloadEnum, HeaderJoined);
  s.add(PropTotalBitrate, PortRaw, PayloadU32, c.bitrate > maxHfiBitrate(c.codec, c.profile) ? maxHfiBitrate(c.codec, c.profile) : c.bitrate);
  s.add(PropRateControl, PortBitstream, PayloadEnum, c.rc);
  if (c.rc == RcCbrCfr) s.add(PropPeakBitrate, PortRaw, PayloadU32, c.peak > c.bitrate ? c.peak : c.bitrate);
  if (c.rc == RcCq) s.add(PropQualityMode, PortBitstream, PayloadU32, c.quality);
  s.add(PropMaxGopFrames, PortRaw, PayloadU32, c.gop);
  if (c.codec == CodecEncodeAvc) s.add(PropCabac, PortBitstream, PayloadU32, entropyCabac(c.codec, c.profile) ? 1 : 0);
  // All boundaries, alpha (AVC) or tc (HEVC) and beta zero with +6 bias.
  s.add(PropDeblockingMode, PortBitstream, Payload32Packed, 0x00060600);
  s.add(PropFlip, PortRaw, PayloadEnum, 0);
  s.add(PropIrRandomPeriod, PortBitstream, PayloadU32, 0);
  s.add(PropMaxBFrames, PortBitstream, PayloadU32, 0);
  s.add(PropRequestSyncFrame, PortRaw, PayloadEnum, SyncWithoutHeader);
  s.add(PropTimeDeltaBasedRateControl, PortBitstream, PayloadU32, 0);
  return s;
}

// ------------------------------------------------------------------------------------------------------------- the arena
// The shared V4 arena maps four buffers per external queue, session ARP, and both per-port internal tables.
constexpr unsigned kRaws = 4, kBitstreams = 4;
inline bool buildLayout(session::Layout &l, const Geometry &g)
{
  l.used = l.bytes = 0;
  l.general = l.hevc = false;
  if (!g.width) return false;
  for (unsigned i = 0; i < kRaws; ++i)
    if (!l.add(BufRaw, i, g.rawBytes, PortRaw)) return false;
  for (unsigned i = 0; i < kBitstreams; ++i)
    if (!l.add(BufBitstream, i, g.bitstreamBytes, PortBitstream)) return false;
  if (!l.add(BufArp, 0, kArpBytes, PortNone)) return false;
  if (g.internal.vpss && !l.add(BufVpss, 0, g.internal.vpss, PortRaw)) return false;
  return l.add(BufBin, 0, g.internal.bin, PortBitstream) && l.add(BufComv, 0, g.internal.comv, PortBitstream) &&
         l.add(BufNonComv, 0, g.internal.nonComv, PortBitstream) && l.add(BufLine, 0, g.internal.line, PortBitstream) &&
         l.add(BufDpb, 0, g.internal.dpb, PortBitstream);
}
// The internal buffers in the order the session queues them (input first, then output).
constexpr uint32_t kInternalOrder[] = {BufVpss, BufBin, BufComv, BufNonComv, BufLine, BufDpb};

// The worst-case sample capacities over the admitted envelope (a 4096x2160 CQ session), for fixed staging buffers.
constexpr Geometry kWorst = [] {
  Geometry g;
  g.configure(4096, 2160, CodecEncodeAvc, RcCq);
  return g;
}();
// The qualified 1080p reference geometries (the E1/E2 shapes every other size must match in kind).
constexpr Geometry kAvc1080p = [] {
  Geometry g;
  g.configure(1920, 1080);
  return g;
}();
constexpr Geometry kHevc1080p = [] {
  Geometry g;
  g.configure(1920, 1080, CodecEncodeHevc);
  return g;
}();

// ---------------------------------------------------------------------------------------------------- the test pattern
// A moving diagonal ramp in Y and slow ramps in Cb/Cr: the same integer formulas in tests/enc_stream_check.py.
inline uint8_t patternY(uint32_t x, uint32_t y, uint32_t f) { return uint8_t(16 + (x / 3 + y / 2 + 6 * f) % 220); }
inline uint8_t patternU(uint32_t, uint32_t y, uint32_t f) { return uint8_t(96 + (y / 8 + f) % 64); }
inline uint8_t patternV(uint32_t x, uint32_t, uint32_t f) { return uint8_t(96 + (x / 10 + 2 * f) % 64); }
// Writes frame f into an NV12 buffer of g's layout; padding bytes are 0.
template <class Store> void pattern(const Geometry &g, uint32_t f, Store store)
{
  for (uint32_t y = 0; y < g.scanlines; ++y)
    for (uint32_t x = 0; x < g.stride; ++x) store(y * g.stride + x, x < g.width && y < g.height ? patternY(x, y, f) : 0);
  for (uint32_t y = 0; y < g.uvScanlines; ++y)
    for (uint32_t x = 0; x < g.stride; x += 2) {
      const bool in = x < g.width && y < g.height / 2;
      store(g.uvOffset + y * g.stride + x, in ? patternU(x / 2, y, f) : 0);
      store(g.uvOffset + y * g.stride + x + 1, in ? patternV(x / 2, y, f) : 0);
    }
}

// --------------------------------------------------------------------------------------------------- the bitstream scan
// Annex B NAL units (3- or 4-byte start codes). Returns the number found (at most cap kept); *bad when the data does not start
// with a start code or a NAL is empty.
struct Nal {
  uint32_t offset = 0, size = 0;
  uint8_t type = 0;
};
inline unsigned scanAnnexB(const uint8_t *b, uint32_t n, Nal *out, unsigned cap, bool *bad)
{
  unsigned count = 0;
  *bad = false;
  auto start = [&](uint32_t i, uint32_t *len) {
    const uint32_t remaining = n - i;
    if (remaining >= 3 && !b[i] && !b[i + 1] && b[i + 2] == 1) { *len = 3; return true; }
    if (remaining >= 4 && !b[i] && !b[i + 1] && !b[i + 2] && b[i + 3] == 1) { *len = 4; return true; }
    return false;
  };
  uint32_t len = 0;
  if (!n || !start(0, &len)) { *bad = n != 0; return 0; }
  uint32_t i = len;
  while (i <= n) {
    uint32_t j = i, next = 0;
    while (j < n && !start(j, &next)) ++j;
    if (j == i) { *bad = true; break; }
    if (count < cap) out[count] = Nal{i, j - i, uint8_t(b[i] & 31)};
    ++count;
    if (j >= n) break;
    i = j + next;
  }
  return count;
}
// What a frame's NAL list says: 7 SPS, 8 PPS, 5 IDR slice, 1 non-IDR slice.
struct FrameNals {
  unsigned sps = 0, pps = 0, idr = 0, slice = 0, other = 0;
  bool bad = false;
};
inline FrameNals classify(const uint8_t *b, uint32_t n)
{
  Nal nals[32];
  FrameNals f;
  const unsigned count = scanAnnexB(b, n, nals, 32, &f.bad);
  for (unsigned i = 0; i < count && i < 32; ++i) {
    switch (nals[i].type) {
    case 7: ++f.sps; break;
    case 8: ++f.pps; break;
    case 5: ++f.idr; break;
    case 1: ++f.slice; break;
    default: ++f.other; break;
    }
  }
  if (count > 32) f.other += count - 32;
  return f;
}
} // namespace enc
} // namespace pianovideo
