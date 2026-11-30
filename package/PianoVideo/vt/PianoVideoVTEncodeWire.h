// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
#pragma once
#include "../VideoEncodeHEVC.h"
#include "PianoVideoVTContract.h"

namespace pianovideo::vtencode {
using namespace vtwire;
using namespace enc;
constexpr char HostID[] = "com.unixnu.pianovideo.encoder.avc";
constexpr char HevcHostID[] = "com.unixnu.pianovideo.encoder.hevc";
constexpr int Unsupported = -12900, ReadOnly = -12901, Parameter = -12902, InvalidSession = -12903,
              Allocation = -12904, Malfunction = -12912, Busy = -12915;
constexpr uint32_t Version = 6, MessageLimit = 0x4000, Continuation = 0x10;

// The live 10-bit lane (machdep.piano_video_enc_10bit, default 0): HEVC Main10 with P010 input.
// Defined by PianoVideoVTHost.cpp (kernel) and by each host test. Until a tablet run proves the
// firmware accepts the 10-bit raw config, the gate stays closed and Main10 is refused as before.
extern "C" volatile uint32_t piano_video_enc_10bit;
inline bool tenBitLane() { return __atomic_load_n(&piano_video_enc_10bit, __ATOMIC_ACQUIRE) != 0; }

inline bool operation(uint32_t type)
{
  switch (type) {
  case cc("encs"): case cc("+enc"): case cc("-enc"): case cc("esta"): case cc("epfr"): case cc("efrm"):
  case cc("ecfr"): case cc("einv"): case cc("ecop"): case cc("eset"): case cc("emul"): case cc("esup"):
  case cc("esav"): case cc("Epba"): case cc("Efds"): case cc("Eemt"): case cc("ebps"): case cc("eeps"):
    return true;
  default:
    return false;
  }
}

inline bool zeroUuid(const uint8_t *uuid)
{
  const uint8_t zero[16] = {};
  return !memcmp(zero, uuid, sizeof zero);
}

struct Message {
  Header h;
  const uint8_t *bytes;
  uint32_t size;
  unsigned fields = 0;

  bool valid() {
    if (!vtcontract::message(bytes, size) || be64(bytes + 40) || zeroUuid(h.uuid)) return false;
    if (h.type == cc("-enc")) {
      if (h.flags) return false;
    } else if (!h.request || h.flags != (h.type == cc("Eemt") ? FlagGuestReply : FlagRequest)) return false;
    const uint8_t *at = bytes + HeaderBytes;
    Atom field;
    while (next(at, bytes + size, field)) ++fields;
    return true;
  }
  bool has(uint32_t key) const {
    Param p;
    return param(bytes, size, key, p);
  }
  Param get(uint32_t key, uint32_t type) const {
    Param p;
    if (!param(bytes, size, key, p) || p.type != type) return {};
    return p;
  }
  const uint8_t *fixed(uint32_t key, uint32_t type, uint32_t length) const {
    const auto p = get(key, type);
    return p.size == length ? p.value : nullptr;
  }
};

struct Time {
  int64_t value = 0;
  int32_t scale = 0;
  uint32_t flags = 0;
  int64_t epoch = 0;
  bool numeric() const { return (flags & ~2u) == 1 && scale > 0; }
  bool nonnumeric() const {
    const auto kind = flags & ~2u;
    return kind == 0 || kind == 5 || kind == 9 || kind == 17;
  }
  bool validDuration() const {
    const auto kind = flags & ~2u;
    return numeric() ? value >= 0 && epoch == 0 : kind == 0 || kind == 17;
  }
  bool atOrBefore(Time t) const {
    return epoch == t.epoch ? __int128(value) * t.scale <= __int128(t.value) * scale : epoch < t.epoch;
  }
  bool read(const Message &m, uint32_t key) {
    const auto *p = m.fixed(key, cc("=tim"), 24);
    if (!p) return false;
    *this = {int64_t(be64(p)), int32_t(be32(p + 8)), be32(p + 12), int64_t(be64(p + 16))};
    return numeric() || nonnumeric();
  }
};

// Flat property lists only. Bound object and reference counts and constrain
// every read to its own object, including lists with unordered offsets.
class PropertyList {
  const uint8_t *bytes = nullptr;
  uint32_t table = 0, count = 0, offsetWidth = 0, refWidth = 0;
  static uint64_t read(const uint8_t *p, unsigned n) {
    uint64_t v = 0;
    for (unsigned i = 0; i < n; ++i) v = v << 8 | p[i];
    return v;
  }
  uint64_t offset(unsigned i) const { return read(bytes + table + i * offsetWidth, offsetWidth); }
  Param object(unsigned id) const {
    if (id >= count) return {};
    const auto begin = offset(id);
    if (begin < 8 || begin >= table) return {};
    uint64_t end = table;
    for (unsigned i = 0; i < count; ++i) {
      const auto other = offset(i);
      if (other == begin && i != id) return {};
      if (other > begin && other < end) end = other;
    }
    return {bytes[begin], bytes + begin + 1, uint32_t(end - begin - 1)};
  }
  Param body(unsigned id, unsigned kind, unsigned unit) const {
    auto p = object(id);
    if (!p.value || p.type >> 4 != kind) return {};
    uint64_t len = p.type & 15;
    if (len == 15) {
      if (!p.size || p.value[0] < 0x10 || p.value[0] > 0x13) return {};
      const unsigned width = 1u << (p.value[0] & 15);
      if (p.size < 1 + width) return {};
      len = read(p.value + 1, width);
      p.value += 1 + width;
      p.size -= 1 + width;
    }
    return unit && len <= p.size / unit && len * unit == p.size ? p : Param{};
  }
public:
  unsigned top = 0;
  explicit PropertyList(Param p) {
    if (p.size < 42 || p.size > 8192 || memcmp(p.value, "bplist00", 8)) return;
    const auto *trailer = p.value + p.size - 32;
    offsetWidth = trailer[6];
    refWidth = trailer[7];
    const uint64_t objects = be64(trailer + 8), root = be64(trailer + 16), offsets = be64(trailer + 24);
    if (!offsetWidth || offsetWidth > 8 || !refWidth || refWidth > 8 || root >= objects ||
        objects > Plist::MaxNodes || offsets < 9 || offsets > p.size - 32 ||
        objects * offsetWidth != p.size - 32 - offsets) return;
    bytes = p.value;
    table = uint32_t(offsets);
    count = unsigned(objects);
    top = unsigned(root);
  }
  bool string(unsigned id, char *out, uint32_t cap) const {
    const auto p = body(id, 5, 1);
    if (!p.value || p.size >= cap) return false;
    for (unsigned i = 0; i < p.size; ++i)
      if (!p.value[i] || p.value[i] >= 128) return false;
    memcpy(out, p.value, p.size);
    out[p.size] = 0;
    return true;
  }
  bool integer(unsigned id, int64_t &out) const {
    const auto p = object(id);
    if (p.type < 0x10 || p.type > 0x13 || p.size != (1u << (p.type & 15))) return false;
    out = int64_t(read(p.value, p.size));
    return true;
  }
  // A non-negative integer or real scaled by `scale` and rounded, decoded
  // without floating point. Reals also return their IEEE-754 double bits.
  bool number(unsigned id, uint64_t scale, uint64_t &out, uint64_t *bits = nullptr, bool *real = nullptr) const {
    const auto p = object(id);
    if (real) *real = false;
    if (!p.value || !scale || scale > 1000000) return false;
    if (p.type >= 0x10 && p.type <= 0x13) {
      if (p.size != (1u << (p.type & 15))) return false;
      const auto v = int64_t(read(p.value, p.size));
      if (v < 0 || uint64_t(v) > uint64_t(INT64_MAX) / scale) return false;
      out = uint64_t(v) * scale;
      return true;
    }
    if ((p.type != 0x22 || p.size != 4) && (p.type != 0x23 || p.size != 8)) return false;
    const bool wide = p.size == 8;
    const uint64_t b = read(p.value, p.size);
    const unsigned mantissaBits = wide ? 52 : 23, exponentMask = wide ? 0x7ff : 0xff;
    const int bias = wide ? 1023 : 127;
    const unsigned exponent = unsigned(b >> mantissaBits) & exponentMask;
    const uint64_t mantissa = b & ((uint64_t(1) << mantissaBits) - 1);
    if (exponent == exponentMask || ((b >> (wide ? 63 : 31)) & 1)) return false; // NaN, infinity, negative
    uint64_t doubleBits = 0;
    if (!exponent) {
      if (mantissa) return false; // subnormal: no meaningful property value
      out = 0;
    } else {
      const int shift = int(exponent) - bias - int(mantissaBits);
      unsigned __int128 v = (unsigned __int128)(mantissa | (uint64_t(1) << mantissaBits)) * scale;
      if (shift >= 0) {
        if (shift > 62 || v > ((unsigned __int128)INT64_MAX >> shift)) return false;
        v <<= shift;
      } else {
        v = -shift >= 120 ? 0 : (v + ((unsigned __int128)1 << (-shift - 1))) >> -shift;
      }
      if (v > (unsigned __int128)INT64_MAX) return false;
      out = uint64_t(v);
      doubleBits = wide ? b : (uint64_t(exponent - 127 + 1023) << 52) | (mantissa << 29);
    }
    if (bits) *bits = doubleBits;
    if (real) *real = true;
    return true;
  }
  bool boolean(unsigned id, bool &out) const {
    const auto p = object(id);
    if (p.size || (p.type != 0x08 && p.type != 0x09)) return false;
    out = p.type == 0x09;
    return true;
  }
  int dictionary(unsigned id) const {
    const auto p = body(id, 13, 2 * refWidth);
    if (!p.value) return -1;
    for (unsigned at = 0; at < p.size; at += refWidth) {
      const auto ref = read(p.value + at, refWidth);
      if (ref >= count || !object(unsigned(ref)).value) return -1;
    }
    return int(p.size / (2 * refWidth));
  }
  unsigned reference(unsigned id, unsigned index) const {
    const auto p = body(id, 13, 2 * refWidth);
    if (!p.value || index >= p.size / refWidth) return Plist::MaxNodes;
    return unsigned(read(p.value + index * refWidth, refWidth));
  }
};

inline int frameOptions(Param param, bool &forceKeyFrame)
{
  const PropertyList options(param);
  const int count = options.dictionary(options.top);
  if (count < 0) return Parameter;
  if (!count) return 0;
  char key[80];
  if (!options.string(options.reference(options.top, 0), key, sizeof key)) return Parameter;
  if (count != 1 || strcmp(key, "ForceKeyFrame")) return Unsupported;
  return options.boolean(options.reference(options.top, 1), forceKeyFrame) ? 0 : Parameter;
}

// ------------------------------------------------------------------ the per-format surface (ANALYSIS.md 4.2)
// A VT profile-level name with the HFI payload it selects. The AVC names are
// 27.3's own H264_* vocabulary (profile AutoLevel strings plus the level-specific
// strings its encoders carry); the HFI side is the V4L2 menu enum.
struct ProfileLevel {
  const char *name;
  uint32_t profile, level;
};
constexpr ProfileLevel AvcProfileLevels[] = {
  {"H264_Baseline_AutoLevel", AvcBaseline, Level50},
  {"H264_Baseline_1_3", AvcBaseline, AvcLevel13},
  {"H264_Baseline_3_0", AvcBaseline, AvcLevel30},
  {"H264_Baseline_3_1", AvcBaseline, AvcLevel31},
  {"H264_Baseline_3_2", AvcBaseline, AvcLevel32},
  {"H264_Baseline_4_0", AvcBaseline, AvcLevel40},
  {"H264_Baseline_4_1", AvcBaseline, AvcLevel41},
  {"H264_Baseline_4_2", AvcBaseline, AvcLevel42},
  {"H264_Baseline_5_0", AvcBaseline, Level50},
  {"H264_Baseline_5_1", AvcBaseline, AvcLevel51},
  {"H264_Baseline_5_2", AvcBaseline, AvcLevel52},
  {"H264_ConstrainedBaseline_AutoLevel", AvcConstrainedBaseline, Level50},
  {"H264_Main_AutoLevel", AvcMain, Level50},
  {"H264_Main_3_0", AvcMain, AvcLevel30},
  {"H264_Main_3_1", AvcMain, AvcLevel31},
  {"H264_Main_3_2", AvcMain, AvcLevel32},
  {"H264_Main_4_0", AvcMain, AvcLevel40},
  {"H264_Main_4_1", AvcMain, AvcLevel41},
  {"H264_Main_4_2", AvcMain, AvcLevel42},
  {"H264_Main_5_0", AvcMain, Level50},
  {"H264_Main_5_1", AvcMain, AvcLevel51},
  {"H264_Main_5_2", AvcMain, AvcLevel52},
  {"H264_High_AutoLevel", AvcHigh, Level50},
  {"H264_High_3_0", AvcHigh, AvcLevel30},
  {"H264_High_3_1", AvcHigh, AvcLevel31},
  {"H264_High_3_2", AvcHigh, AvcLevel32},
  {"H264_High_4_0", AvcHigh, AvcLevel40},
  {"H264_High_4_1", AvcHigh, AvcLevel41},
  {"H264_High_4_2", AvcHigh, AvcLevel42},
  {"H264_High_5_0", AvcHigh, Level50},
  {"H264_High_5_1", AvcHigh, AvcLevel51},
  {"H264_High_5_2", AvcHigh, AvcLevel52},
  {"H264_ConstrainedHigh_AutoLevel", AvcConstrainedHigh, Level50},
};
constexpr unsigned AvcProfileLevelCount = sizeof AvcProfileLevels / sizeof AvcProfileLevels[0];
constexpr ProfileLevel HevcProfileLevels[] = {
  {"HEVC_Main_AutoLevel", HevcMain, LevelHevc50},
  {"HEVC_MainStill_AutoLevel", HevcMainStill, LevelHevc50},
  // Main10 joins only behind the live 10-bit gate (piano_video_enc_10bit).
  {"HEVC_Main10_AutoLevel", HevcMain10, LevelHevc50},
};
constexpr unsigned HevcProfileLevelCount = 2;   // without Main10

// With no client ProfileLevel the session runs the firmware default: AVC High 5.0, HEVC Main 5.0
// (Main10 once the 10-bit lane is live, since that lane negotiates P010 only).
constexpr unsigned AvcDefaultProfileLevel = [] {
  for (unsigned i = 0; i < AvcProfileLevelCount; ++i)
    if (!__builtin_strcmp(AvcProfileLevels[i].name, "H264_High_AutoLevel")) return i;
  return 0u;
}();

inline unsigned defaultProfileLevel(uint32_t codec)
{
  return codec == enc::CodecEncodeAvc ? AvcDefaultProfileLevel : tenBitLane() ? 2u : 0u;
}

inline unsigned profileLevelCount(const enc::Settings &s)
{
  return s.codec == enc::CodecEncodeAvc
           ? AvcProfileLevelCount
           : HevcProfileLevelCount + unsigned(tenBitLane());
}
inline const ProfileLevel &profileLevel(const enc::Settings &s, unsigned i)
{
  return s.codec == enc::CodecEncodeAvc ? AvcProfileLevels[i]
         : tenBitLane() || i < HevcProfileLevelCount ? HevcProfileLevels[i] : HevcProfileLevels[HevcProfileLevelCount];
}

inline int inventoryEntry(Plist &p, bool hevc = false)
{
  const enc::Settings codecSetting{.codec = hevc ? enc::CodecEncodeHevc : enc::CodecEncodeAvc};
  int profiles[40];
  unsigned count = 0;
  for (; count < profileLevelCount(codecSetting) && count < 40; ++count)
    profiles[count] = p.string(profileLevel(codecSetting, count).name);
  const int keys[] = {p.string("VTCodecType"), p.string("VTRating"), p.string("VTSupportedProfileArray"),
                      p.string("VTCodecName"), p.string("CMClassImplementationName"), p.string("CMClassImplementationID")};
  const int values[] = {p.integer(hevc ? cc("hvc1") : cc("avc1")), p.integer(400), p.array(profiles, count),
                        p.string(hevc ? (tenBitLane() ? "HEVC Main (8/10-bit)" : "HEVC Main (8-bit)") : "H.264"),
                        p.string(hevc ? "PianoVideo native HEVC encoder" : "PianoVideo native AVC encoder"),
                        p.string(hevc ? HevcHostID : HostID)};
  return p.dict(keys, values, 6);
}

// Application property contract. VideoToolbox sets these after StartSession,
// so a refusal here cannot fall back to the software encoder: accept every
// value the native session honours (hints included) and refuse the rest.
// Values are kept as the client sent them; the native settings are derived.
struct Hints {
  uint32_t bitrate = 2000000;        // AverageBitRate target, bit/s
  uint32_t fpsMilli = 30000;         // ExpectedFrameRate x 1000
  uint32_t interval = 9;             // MaxKeyFrameInterval, 0 = no limit
  uint32_t intervalMs = 0;           // MaxKeyFrameIntervalDuration, 0 = no limit
  uint32_t cbrRate = 0;              // ConstantBitRate target, bit/s (CBR when set)
  uint32_t qualityPct = 0;           // Quality x 100, 0..100 (CQ when set)
  uint64_t fpsBits = 0, durationBits = 0, cbrBits = 0, qualityBits = 0; // client reals, echoed exactly
  bool fpsReal = false, durationReal = false, cbrReal = false, qualityReal = false, qualitySet = false;
  bool realTime = false, reorder = false, temporal = true;
  uint32_t hdrTransfer = 0;          // SMPTE_ST_2084 (PQ 16) / ARIB_STD_B67 (HLG 18), 10-bit lane only
  uint8_t profile = 0;               // index into the codec's profile list (0 until the client stages one)
  bool profileSet = false;
  uint8_t tagged = 0;                // colour keys set, bit per key
};

enum class Kind : uint8_t { BitRate, FrameRate, Interval, IntervalDuration, Profile, Reorder, Temporal, RealTime,
                            Entropy, Primaries, Transfer, Matrix, FieldCount, Hardware, ConstantBitRate, Quality };
struct Property {
  const char *name;
  Kind kind;
};
inline constexpr Property Properties[] = {
  {"AverageBitRate", Kind::BitRate}, {"ExpectedFrameRate", Kind::FrameRate},
  {"MaxKeyFrameInterval", Kind::Interval}, {"MaxKeyFrameIntervalDuration", Kind::IntervalDuration},
  {"ProfileLevel", Kind::Profile}, {"AllowFrameReordering", Kind::Reorder},
  {"AllowTemporalCompression", Kind::Temporal}, {"RealTime", Kind::RealTime},
  {"H264EntropyMode", Kind::Entropy}, {"ColorPrimaries", Kind::Primaries},
  {"TransferFunction", Kind::Transfer}, {"YCbCrMatrix", Kind::Matrix},
  {"FieldCount", Kind::FieldCount}, {"UsingHardwareAcceleratedVideoEncoder", Kind::Hardware},
  {"ConstantBitRate", Kind::ConstantBitRate}, {"Quality", Kind::Quality}
};
constexpr unsigned PropertyCount = sizeof Properties / sizeof *Properties;
constexpr uint32_t MaxFpsMilli = enc::kMaxFps * 1000, MaxIntervalSeconds = 3600;
// The VT-side bitrate envelope: the hardware clamps higher (220/160 Mbit), but the qualified
// envelope stays until sustained tablet runs widen it with evidence.
constexpr uint32_t kVtMaxBitrateAvc = 40000000, kVtMaxBitrateHevc = 25000000;
constexpr const char *Bt709 = "ITU_R_709_2";
// The HDR transfer strings (CoreVideo's kCVImageBufferTransferFunction_* names) and the HFI
// payload each selects; admitted only on the 10-bit HEVC lane.
struct TransferName { const char *name; uint32_t hfi; };
constexpr TransferName HdrTransfers[] = {{"SMPTE_ST_2084", TransferPq}, {"ARIB_STD_B67", TransferHlg}};

inline bool hevcSettings(const enc::Settings &s) { return s.codec == enc::CodecEncodeHevc; }
inline uint32_t maxBitrate(const enc::Settings &s)
{
  return hevcSettings(s) ? kVtMaxBitrateHevc : kVtMaxBitrateAvc;
}
inline bool available(const Property &p, const enc::Settings &s)
{
  if (p.kind == Kind::Entropy) return !hevcSettings(s);
  if (p.kind == Kind::Transfer) return true;   // the HDR names are validated in setProperty
  return true;
}

inline unsigned property(const char *name)
{
  for (unsigned i = 0; i < PropertyCount; ++i)
    if (!strcmp(name, Properties[i].name)) return i;
  return PropertyCount;
}

// The session runs at the client's frame rate. Non-integral hints (29.97)
// run at the nearest integral rate, exactly as the fixed 30 fps sessions did;
// the FRAME_RATE property and the per-frame RC budget follow that rate.
inline uint32_t derivedFps(const Hints &h) { return (h.fpsMilli + 500) / 1000; }
// The RC table over the wire (VTCompressionProperties.h): ConstantBitRate and
// AverageBitRate are incompatible (VT refuses the combination); a staged
// ConstantBitRate wins the lane, then Quality (CQ), then plain VBR.
inline uint32_t stagedRc(const Hints &h) { return h.cbrRate ? enc::RcCbrCfr : h.qualitySet ? enc::RcCq : enc::RcVbrCfr; }
inline uint64_t effectiveGop(const Hints &h)
{
  if (!h.temporal) return 1;
  uint64_t gop = h.interval ? h.interval : 300;
  if (h.intervalMs) {
    const uint64_t frames = uint64_t(h.intervalMs) * h.fpsMilli / 1000000;
    if (frames < gop) gop = frames ? frames : 1;
  }
  return gop > enc::kMaxGop ? enc::kMaxGop : gop;
}
inline bool derive(const Hints &h, enc::Settings &s)
{
  s.fps = derivedFps(h);
  if (s.fps < enc::kMinFps || s.fps > enc::kMaxFps) return false;
  const uint32_t target = h.cbrRate ? h.cbrRate : h.bitrate;
  s.rc = stagedRc(h);
  s.bitrate = target;
  s.peak = h.cbrRate ? target : 0;
  s.quality = h.qualitySet ? h.qualityPct : 0;
  const unsigned index = h.profileSet && h.profile < profileLevelCount(s)
                           ? h.profile : defaultProfileLevel(s.codec);
  const auto &pl = profileLevel(s, index);
  s.profile = pl.profile;
  s.level = pl.level;
  s.tenBit = s.profile == enc::HevcMain10 && tenBitLane();
  // A staged PQ/HLG transfer implies the described BT.2020 container.
  s.transfer = h.hdrTransfer;
  s.primaries = h.hdrTransfer ? enc::PrimariesBt2020 : 0;
  s.matrixCoeff = h.hdrTransfer ? enc::MatrixBt2020NonConstant : 0;
  s.gop = uint32_t(effectiveGop(h));
  return target >= enc::kMinBitrate && target <= maxBitrate(s);
}

inline int propertyValue(Plist &p, const Property &item, const enc::Settings &s, const Hints &h, int &error)
{
  error = 0;
  switch (item.kind) {
  case Kind::BitRate: return p.integer(h.bitrate);
  case Kind::FrameRate: return h.fpsReal ? p.real(h.fpsBits) : p.integer(h.fpsMilli / 1000);
  case Kind::Interval: return p.integer(h.interval);
  case Kind::IntervalDuration: return h.durationReal ? p.real(h.durationBits) : p.integer(h.intervalMs / 1000);
  case Kind::Profile: {
    const unsigned index = h.profileSet && h.profile < profileLevelCount(s)
                             ? h.profile : defaultProfileLevel(s.codec);
    return p.string(profileLevel(s, index).name);
  }
  case Kind::Reorder: return p.boolean(h.reorder);
  case Kind::Temporal: return p.boolean(h.temporal);
  case Kind::RealTime: return p.boolean(h.realTime);
  case Kind::Entropy: return p.string(entropyCabac(s.codec, s.profile) ? "CABAC" : "CAVLC");
  case Kind::Primaries: case Kind::Transfer: case Kind::Matrix: {
    const unsigned bit = 1u << (unsigned(item.kind) - unsigned(Kind::Primaries));
    if (!(h.tagged & bit)) { error = Unsupported; return -1; }
    if (item.kind == Kind::Transfer && h.hdrTransfer)
      for (const auto &t : HdrTransfers)
        if (t.hfi == h.hdrTransfer) return p.string(t.name);
    return p.string(Bt709);
  }
  case Kind::FieldCount: return p.integer(1);
  case Kind::Hardware: return p.boolean(true);
  case Kind::ConstantBitRate: return h.cbrReal ? p.real(h.cbrBits) : p.integer(h.cbrRate);
  case Kind::Quality: return h.qualityReal ? p.real(h.qualityBits) : p.integer(h.qualityPct);
  }
  return -1;
}

inline int propertyDictionary(Plist &p, const enc::Settings &s, const Hints &h, bool supported)
{
  int keys[PropertyCount], values[PropertyCount];
  unsigned count = 0;
  const int typeKey = supported ? p.string("PropertyType") : -1, accessKey = supported ? p.string("ReadWriteStatus") : -1;
  const int minKey = supported ? p.string("SupportedValueMinimum") : -1, maxKey = supported ? p.string("SupportedValueMaximum") : -1;
  const int listKey = supported ? p.string("SupportedValueList") : -1;
  const int number = supported ? p.string("Number") : -1, boolean = supported ? p.string("Boolean") : -1;
  const int enumeration = supported ? p.string("Enumeration") : -1;
  const int readWrite = supported ? p.string("ReadWrite") : -1, readOnly = supported ? p.string("ReadOnly") : -1;
  for (unsigned i = 0; i < PropertyCount; ++i) {
    const auto &item = Properties[i];
    if (!available(item, s)) continue;
    const bool numeric = item.kind <= Kind::IntervalDuration || item.kind == Kind::ConstantBitRate || item.kind == Kind::Quality;
    if (!supported) {
      // esav: the numeric settings a multi-pass or resumed session restores.
      if (!numeric) continue;
      int error = 0;
      keys[count] = p.string(item.name);
      values[count++] = propertyValue(p, item, s, h, error);
      continue;
    }
    keys[count] = p.string(item.name);
    const int access = item.kind == Kind::Hardware ? readOnly : readWrite;
    if (numeric || item.kind == Kind::FieldCount) {
      int64_t lo = 1, hi = 1;
      switch (item.kind) {
      case Kind::BitRate: case Kind::ConstantBitRate: lo = enc::kMinBitrate; hi = maxBitrate(s); break;
      case Kind::FrameRate: lo = enc::kMinFps; hi = enc::kMaxFps; break;
      case Kind::Interval: lo = 0; hi = INT32_MAX; break;
      case Kind::IntervalDuration: lo = 0; hi = MaxIntervalSeconds; break;
      case Kind::Quality: lo = 0; hi = enc::kMaxQuality; break;
      default: break;
      }
      const int names[] = {typeKey, accessKey, minKey, maxKey};
      const int fields[] = {number, access, p.integer(lo), p.integer(hi)};
      values[count++] = p.dict(names, fields, 4);
    } else if (item.kind == Kind::Reorder || item.kind == Kind::Temporal || item.kind == Kind::RealTime ||
               item.kind == Kind::Hardware) {
      const int names[] = {typeKey, accessKey};
      const int fields[] = {boolean, access};
      values[count++] = p.dict(names, fields, 2);
    } else {
      int allowed[64];
      unsigned n = 0;
      if (item.kind == Kind::Profile)
        for (; n < profileLevelCount(s) && n < 64; ++n) allowed[n] = p.string(profileLevel(s, n).name);
      else if (item.kind == Kind::Entropy) {
        allowed[n++] = p.string("CABAC");
        if (!entropyCabac(s.codec, s.profile)) allowed[n++] = p.string("CAVLC");
      } else allowed[n++] = p.string(Bt709);
      const int names[] = {typeKey, accessKey, listKey};
      const int fields[] = {enumeration, access, p.array(allowed, n)};
      values[count++] = p.dict(names, fields, 3);
    }
  }
  return p.dict(keys, values, count);
}

// Stage one value. The caller commits staged settings only after the reply.
inline int setProperty(unsigned index, const PropertyList &value, unsigned id, enc::Settings &s, Hints &h, bool started)
{
  if (index >= PropertyCount || !available(Properties[index], s)) return Unsupported;
  const auto kind = Properties[index].kind;
  if (kind == Kind::Hardware) return ReadOnly;
  if (started) return ReadOnly;
  auto staged = h;
  char text[48];
  bool flag = false;
  uint64_t scaled = 0, bits = 0;
  bool real = false;
  switch (kind) {
  case Kind::BitRate:
    if (!value.number(id, 1, scaled) || scaled < enc::kMinBitrate || scaled > maxBitrate(s)) return Parameter;
    if (staged.cbrRate) return Unsupported;   // incompatible with ConstantBitRate (VTCompressionProperties.h)
    staged.bitrate = uint32_t(scaled);
    break;
  case Kind::FrameRate:
    if (!value.number(id, 1000, scaled, &bits, &real) || scaled < 1000 || scaled > MaxFpsMilli) return Parameter;
    staged.fpsMilli = uint32_t(scaled);
    staged.fpsBits = bits;
    staged.fpsReal = real;
    break;
  case Kind::Interval:
    if (!value.number(id, 1, scaled) || scaled > INT32_MAX) return Parameter;
    staged.interval = uint32_t(scaled);
    break;
  case Kind::IntervalDuration:
    if (!value.number(id, 1000, scaled, &bits, &real) || scaled > uint64_t(MaxIntervalSeconds) * 1000) return Parameter;
    staged.intervalMs = uint32_t(scaled);
    staged.durationBits = bits;
    staged.durationReal = real;
    break;
  case Kind::Profile: {
    if (!value.string(id, text, sizeof text)) return Parameter;
    unsigned i = 0;
    while (i < profileLevelCount(s) && strcmp(text, profileLevel(s, i).name)) ++i;
    if (i == profileLevelCount(s)) return Parameter;
    staged.profile = uint8_t(i);
    staged.profileSet = true;
    break;
  }
  case Kind::ConstantBitRate:
    if (!value.number(id, 1, scaled, &bits, &real) || scaled < enc::kMinBitrate || scaled > maxBitrate(s)) return Parameter;
    staged.cbrRate = uint32_t(scaled);
    staged.cbrBits = bits;
    staged.cbrReal = real;
    break;
  case Kind::Quality:
    if (!value.number(id, 100, scaled, &bits, &real) || scaled > enc::kMaxQuality) return Parameter;
    staged.qualityPct = uint32_t(scaled);
    staged.qualityBits = bits;
    staged.qualityReal = real;
    staged.qualitySet = true;
    break;
  case Kind::Reorder: case Kind::Temporal: case Kind::RealTime:
    if (!value.boolean(id, flag)) return Parameter;
    // Reordering is a permission: the native stream never reorders (B0), which
    // satisfies both values. Temporal compression off means all-IDR.
    (kind == Kind::Reorder ? staged.reorder : kind == Kind::Temporal ? staged.temporal : staged.realTime) = flag;
    break;
  case Kind::Entropy: {
    if (!value.string(id, text, sizeof text)) return Parameter;
    // The entropy rule: CABAC by default; a Baseline profile may also pick CAVLC
    // (checked against the profile staged in this batch).
    const bool cavlc = !strcmp(text, "CAVLC");
    if (!cavlc && strcmp(text, "CABAC")) return Parameter;
    const auto &pl = profileLevel(s, staged.profile < profileLevelCount(s) ? staged.profile : 0);
    if (cavlc && entropyCabac(s.codec, pl.profile)) return Parameter;
    break;
  }
  case Kind::Primaries: case Kind::Transfer: case Kind::Matrix:
    if (!value.string(id, text, sizeof text)) return Parameter;
    if (kind == Kind::Transfer && strcmp(text, Bt709)) {
      // PQ/HLG ride the 10-bit HEVC lane (the gate must be open and the session HEVC).
      unsigned t = 0;
      while (t < sizeof HdrTransfers / sizeof *HdrTransfers && strcmp(text, HdrTransfers[t].name)) ++t;
      if (t == sizeof HdrTransfers / sizeof *HdrTransfers) return Parameter;
      if (!tenBitLane() || !hevcSettings(s)) return Unsupported;
      staged.hdrTransfer = HdrTransfers[t].hfi;
    } else {
      if (kind == Kind::Transfer) staged.hdrTransfer = 0;
      else if (strcmp(text, Bt709)) return Parameter;
    }
    staged.tagged |= uint8_t(1u << (unsigned(kind) - unsigned(Kind::Primaries)));
    break;
  case Kind::FieldCount:
    if (!value.number(id, 1, scaled) || scaled != 1) return Parameter;
    break;
  case Kind::Hardware:
    return ReadOnly;
  }
  auto native = s;
  if (!derive(staged, native)) return Parameter;
  if (!enc::admitted(native)) return Parameter;
  h = staged;
  s = native;
  return 0;
}

// esta: the requested dimensions against the session envelope and the arena in force.
// Narrow (the 256 MiB backing): active at most 1920x1080. Anything wider needs the
// RAM16G wide reservation, and the codecs stop at their framer's syntax bound
// (AVC 4096x2160, HEVC 3840x2160 - the hevc::sps parser's own coded bound).
inline int admitDimensions(uint32_t codec, uint32_t w, uint32_t h, bool wide, enc::Geometry &out)
{
  if (!enc::admittedDimension(codec, w, h)) return Parameter;
  if (w > enc::kStage1MaxWidth || h > enc::kStage1MaxHeight) return Parameter;   // stage 1's arena policy
  const uint32_t maxW = codec == enc::CodecEncodeHevc ? 3840u : enc::kStage1MaxWidth;
  if (w > maxW || h > enc::kStage1MaxHeight) return Parameter;
  enc::Geometry g;
  if (!g.configure(w, h, codec)) return Parameter;
  const bool narrow = w <= enc::kNarrowWidth && h <= enc::kNarrowHeight;
  if (!narrow && !wide) return Busy;   // -12915: VideoToolbox falls back to software for this size
  out = g;
  return 0;
}

inline int attributes(Plist &p, uint32_t width, uint32_t height, bool tenBit = false)
{
  const int keys[] = {p.string("PixelFormatType"), p.string("Width"), p.string("Height"), p.string("IOSurfaceProperties")};
  const int values[] = {p.integer(tenBit ? kX420 : k420v), p.integer(width), p.integer(height), p.dict(nullptr, nullptr, 0)};
  return p.dict(keys, values, 4);
}

class Atoms {
  uint8_t *out;
  uint32_t cap, len = 0;
  bool good = true;
public:
  Atoms(uint8_t *p, uint32_t n) : out(p), cap(n) {}
  uint32_t size() const { return good ? len : 0; }
  uint32_t begin(uint32_t type) {
    uint32_t at = len;
    if (skip(8)) put32(out + at + 4, type);
    return at;
  }
  bool skip(uint32_t n) {
    if (!good || n > cap - len) return good = false;
    len += n;
    return true;
  }
  void end(uint32_t at) {
    if (good) put32(out + at, len - at);
  }
  void atom(uint32_t type, const void *p, uint32_t n) {
    const auto at = begin(type);
    if (skip(n)) memcpy(out + len - n, p, n);
    end(at);
  }
  void plist(uint32_t type, const Plist &p, int top) {
    const auto at = begin(type);
    if (good) {
      const auto n = p.write(top, out + len, cap - len);
      if (!n) good = false;
      else len += n;
    }
    end(at);
  }
};
inline void little(uint8_t *p, uint64_t value, unsigned bytes)
{
  for (unsigned i = 0; i < bytes; ++i) p[i] = uint8_t(value >> (8 * i));
}

constexpr uint32_t SamplePrefix = 120; // sbuf + stia, nsmp, ssiz and sdat headers
constexpr uint32_t SampleCapacity = enc::AvcFraming::MaxAvcc + 8192;
constexpr uint32_t HevcSampleCapacity = enc::HevcFraming::MaxHvcc + 8192;

inline uint32_t writeSample(uint8_t *out, uint32_t cap, enc::FramedSample payload, uint32_t codec,
                            const uint8_t *config, uint32_t configBytes, Time pts, Time dur, Plist &p,
                            uint32_t width, uint32_t height)
{
  if (!payload.bytes || !configBytes) return 0;
  Atoms a(out, cap);
  const auto sbuf = a.begin(cc("sbuf"));
  uint8_t timing[72];
  const Time times[] = {dur, pts, pts}; // B0
  for (unsigned i = 0; i < 3; ++i) {
    auto *t = timing + i * 24;
    little(t, uint64_t(times[i].value), 8);
    little(t + 8, uint32_t(times[i].scale), 4);
    little(t + 12, times[i].flags, 4);
    little(t + 16, uint64_t(times[i].epoch), 8);
  }
  a.atom(cc("stia"), timing, sizeof timing);
  const uint8_t one[] = {1, 0, 0, 0};
  uint8_t length[4];
  little(length, payload.bytes, 4);
  a.atom(cc("nsmp"), one, 4);
  a.atom(cc("ssiz"), length, 4);
  const auto data = a.begin(cc("sdat"));
  a.skip(payload.bytes); // The framer already wrote the payload.
  a.end(data);

  // Include the format in every sample so no unacknowledged format cache is needed.
  const auto format = a.begin(cc("fdsc"));
  uint8_t scalar[8];
  little(scalar, cc("vide"), 4);
  a.atom(cc("mdia"), scalar, 4);
  little(scalar, width, 4);
  little(scalar + 4, height, 4);
  a.atom(cc("vdim"), scalar, 8);
  little(scalar, codec, 4);
  a.atom(cc("codc"), scalar, 4);
  const auto extensions = a.begin(cc("extn"));
  const auto dictionary = a.begin(cc("dict"));
  const auto extensionPair = a.begin(cc("keyv"));
  const uint8_t sampleDescriptionKey[] = {49, 0};
  a.atom(cc("idxk"), sampleDescriptionKey, 2);
  const auto description = a.begin(cc("dict"));
  const auto configPair = a.begin(cc("keyv"));
  const uint8_t configKey[] = {uint8_t(codec == cc("hvc1") ? 112 : 105), 0};
  a.atom(cc("idxk"), configKey, 2);
  a.plist(cc("datv"), p, p.data(config, configBytes));
  a.end(configPair);
  a.end(description);
  a.end(extensionPair);
  a.end(dictionary);
  a.end(extensions);
  a.end(format);

  const auto attachments = a.begin(cc("sary"));
  const auto array = a.begin(cc("aray"));
  const auto dependency = a.begin(cc("dict"));
  // Reinitialize the plist after the config data leaf to keep each encoded
  // object independent and avoid writing unreferenced data into attachments.
  p.reset();
  const char *keys[] = {"DependsOnOthers", "NotSync"};
  for (unsigned i = 0; i < (payload.sync ? 1u : 2u); ++i) {
    const auto pair = a.begin(cc("keyv"));
    a.plist(cc("strk"), p, p.string(keys[i]));
    p.reset();
    a.plist(cc("bulv"), p, p.boolean(!payload.sync));
    p.reset();
    a.end(pair);
  }
  a.end(dependency);
  a.end(array);
  a.end(attachments);
  a.end(sbuf);
  return a.size();
}

inline uint32_t sample(uint8_t *out, uint32_t cap, enc::AvcFraming &avc,
                       const uint8_t *input, uint32_t bytes, Time pts, Time dur, Plist &p,
                       uint32_t width, uint32_t height, bool requireSync = false)
{
  if (cap < SamplePrefix) return 0;
  const auto payload = avc.convert(input, bytes, out + SamplePrefix, cap - SamplePrefix);
  if (!payload.bytes || (requireSync && !payload.sync)) return 0;
  uint8_t config[enc::AvcFraming::MaxAvcC];
  const auto n = avc.writeAvcC(config, sizeof config);
  return writeSample(out, cap, payload, cc("avc1"), config, n, pts, dur, p, width, height);
}

inline uint32_t sample(uint8_t *out, uint32_t cap, enc::HevcFraming &hevc,
                       const uint8_t *input, uint32_t bytes, Time pts, Time dur, Plist &p,
                       uint32_t width, uint32_t height, bool requireSync = false)
{
  if (cap < SamplePrefix) return 0;
  const auto payload = hevc.convert(input, bytes, out + SamplePrefix, cap - SamplePrefix);
  if (!payload.bytes || (requireSync && !payload.sync)) return 0;
  uint8_t config[enc::HevcFraming::MaxHvcC];
  const auto n = hevc.writeHvcC(config, sizeof config);
  return writeSample(out, cap, payload, cc("hvc1"), config, n, pts, dur, p, width, height);
}

inline uint32_t fragment(uint8_t *out, const uint8_t *uuid, uint64_t request, int64_t token, const uint8_t *pixel,
                         int error, const uint8_t *sampleData, uint32_t size, uint32_t offset, uint32_t &used)
{
  if (offset > size || (size && !sampleData)) return 0;
  Writer w(out, MessageLimit);
  w.header(cc("Eemt"), FlagHostRequest, uuid, request);
  if (!offset) {
    w.s64(cc(",frm"), token);
    w.s32(cc(",err"), error);
    w.u32(cc(",efl"), error ? 3 : 1);
    w.uuid(cc(",uui"), pixel);
  }
  used = size - offset;
  if (used) {
    const uint32_t maximum = MessageLimit - w.size() - 16;
    if (used > maximum) {
      used = maximum;
      put32(out + 12, Continuation);
    }
    w.sample(cc(",sbf"), sampleData + offset, used);
  }
  return w.ok() ? w.size() : 0;
}
} // namespace pianovideo::vtencode
