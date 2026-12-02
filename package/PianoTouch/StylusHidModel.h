// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline model for docs/drivers/stylus.md, aligned to the pinned reference
// contract (20261202-stylus/STYLUS-FOCUS-PEN-REA.md): Xiaomi Focus Pen (M80p)
// over BLE HID (pressure report 5, barrel usage report 2) fused with NT36532E
// SPI type-29 raw matrices (coordinates/tilt come from the solver, stage 3).
#ifndef PIANO_TOUCH_STYLUS_HID_MODEL_H
#define PIANO_TOUCH_STYLUS_HID_MODEL_H

#include "Nt36532.h"
#include "TouchMatrix.h"
#include "../PianoAuto/TouchRotation.h"
#include <stddef.h>

namespace pianotouch::stylus {

// The kernel build has no <algorithm>: the smallest clamp, used everywhere below.
constexpr int32_t clampRange(int32_t v, int32_t lo, int32_t hi) { return v < lo ? lo : v > hi ? hi : v; }

constexpr uint8_t kTip = 1u << 0, kBarrel = 1u << 1, kEraser = 1u << 2,
                  kInvert = 1u << 3, kInRange = 1u << 4;
constexpr uint8_t kFlags = kTip | kBarrel | kEraser | kInvert | kInRange;
constexpr uint8_t kPenReportId = 1;
constexpr size_t kPenReportBytes = 11;
constexpr int32_t kXMax = kPanelW - 1, kYMax = kPanelH - 1;
constexpr int32_t kPressureMax = 8191, kTiltMax = 60;   // M80p BLE report-5 range; reference tilt limits

namespace detail {
constexpr uint8_t kDesktop = 0x01, kButtonPage = 0x09, kDigitizer = 0x0d, kPen = 0x02, kStylus = 0x20;
constexpr uint8_t kApplication = 1, kLogical = 2;
constexpr uint8_t kAbsolute = 0x02, kPadding = 0x03;
constexpr uint8_t kDegrees = 0x14;  // HID English Rotation, length exponent 1

struct Input {
  uint8_t page, usages[5], bits, count, unit;
  int32_t min, max;
};

// Input groups in wire order, starting immediately after the report ID. The
// second barrel uses the Button page (usage 2 maps to tablet buttonMask bit 2):
// SecondaryBarrelSwitch 0x5b has no macOS SDK constant (b12's mapping note), so
// a minimal descriptor avoids it.
constexpr Input kInputs[] = {
  {kDigitizer, {0x42, 0x44, 0x45, 0x3c, 0x32}, 1, 5, 0, 0, 1}, // tip, barrel, eraser, invert, range
  {kDigitizer, {}, 1, 3, 0, 0, 1},
  {kDesktop, {0x30}, 16, 1, 0, 0, kXMax},
  {kDesktop, {0x31}, 16, 1, 0, 0, kYMax},
  {kDigitizer, {0x30}, 16, 1, 0, 0, kPressureMax},
  {kDigitizer, {0x3d, 0x3e}, 8, 2, kDegrees, -kTiltMax, kTiltMax},
  {kButtonPage, {0x02}, 1, 2, 0, 0, 2},   // button usage 2 (+ the auto-incremented 3), second barrel
  {kButtonPage, {}, 1, 6, 0, 0, 1},       // pad the last byte with constant bits
};
constexpr size_t kInputCount = sizeof(kInputs) / sizeof(kInputs[0]);
constexpr size_t kMaxDescriptorBytes = 256;

constexpr size_t reportBits()
{
  size_t bits = 8;  // report ID
  for (const auto &input : kInputs) bits += input.bits * input.count;
  return bits;
}
static_assert(reportBits() == kPenReportBytes * 8);

// Interpret the sign at the encoded width before narrowing.
constexpr int64_t signedValue(uint32_t v, unsigned bytes)
{
  const int64_t modulus = int64_t{1} << (bytes * 8);
  return v >= modulus / 2 ? v - modulus : v;
}
}  // namespace detail

struct PenDescriptor {
  uint8_t bytes[detail::kMaxDescriptorBytes] = {};
  size_t length = 0;
};

constexpr PenDescriptor makePenDescriptor()
{
  using namespace detail;
  PenDescriptor d;
  auto item = [&](uint8_t tag, int32_t value, unsigned size = 1) {
    d.bytes[d.length++] = uint8_t(tag | size);
    for (unsigned i = 0; i < size; ++i) d.bytes[d.length++] = uint8_t(uint32_t(value) >> (8 * i));
  };
  item(0x04, kDigitizer);
  item(0x08, kPen);
  item(0xa0, kApplication);
  item(0x84, kPenReportId);
  item(0x08, kStylus);
  item(0xa0, kLogical);
  uint8_t page = kDigitizer;
  for (const auto &input : kInputs) {
    if (page != input.page) {
      page = input.page;
      item(0x04, page);
    }
    const bool padding = input.usages[0] == 0;
    if (!padding)
      for (unsigned i = 0; i < input.count && input.usages[i]; ++i) item(0x08, input.usages[i]);
    item(0x14, input.min);
    item(0x24, input.max, input.max > 127 ? 2 : 1);
    item(0x64, input.unit);
    item(0x74, input.bits);
    item(0x94, input.count);
    item(0x80, padding ? kPadding : kAbsolute);
  }
  item(0xc0, 0, 0);
  item(0xc0, 0, 0);
  return d;
}

// Verify the Pen/Stylus short-item schema and the layout consumed by the codec.
// Equivalent item widths are accepted. Additional reports, fields and collections
// are outside this descriptor's contract.
constexpr bool validatePenDescriptor(const uint8_t *data, size_t len)
{
  using namespace detail;
  if (!data || len > kMaxDescriptorBytes) return false;
  uint32_t page = 0, size = 0, count = 0, unit = 0, id = 0;
  struct Usage { uint32_t page, id; };
  Usage usages[5] = {};
  size_t used = 0, group = 0;
  int64_t min = 0, max = 0;
  unsigned depth = 0;
  for (size_t i = 0; i < len;) {
    const uint8_t prefix = data[i++];
    const unsigned bytes = (prefix & 3) == 3 ? 4 : prefix & 3;
    if (bytes > len - i) return false;
    const uint8_t tag = prefix & 0xfc;
    if (tag == 0xc0) {
      if (bytes || used || !depth || group != kInputCount) return false;
      if (--depth == 0) return i == len;
      continue;
    }
    if (!bytes) return false;
    uint32_t v = 0;
    for (unsigned b = 0; b < bytes; ++b) v |= uint32_t(data[i++]) << (8 * b);
    switch (tag) {
    case 0x04: page = v; break;
    case 0x14: min = signedValue(v, bytes); break;
    case 0x24: max = min < 0 ? signedValue(v, bytes) : v; break;
    case 0x64: unit = v; break;
    case 0x74: size = v; break;
    case 0x84:
      if (id || v != kPenReportId) return false;
      id = v;
      break;
    case 0x94: count = v; break;
    case 0x08:
      if (used == sizeof(usages) / sizeof(usages[0])) return false;
      // A four-byte Usage item carries its own page.
      usages[used++] = bytes == 4 ? Usage{v >> 16, v & 0xffff} : Usage{page, v};
      break;
    case 0xa0:
      if (group || depth >= 2 || used != 1 || usages[0].page != kDigitizer) return false;
      if (depth == 0 && (v != kApplication || usages[0].id != kPen)) return false;
      if (depth == 1 && (v != kLogical || usages[0].id != kStylus)) return false;
      ++depth;
      used = 0;
      break;
    case 0x80: {
      if (depth != 2 || !id || group == kInputCount) return false;
      const Input &input = kInputs[group++];
      const bool padding = input.usages[0] == 0;
      // One Usage may cover several fields (the Button row declares usage 2
      // with count 2; HID applies it to the first and increments the rest).
      if (padding ? used != 0 : !used || used > input.count) return false;
      if (size != input.bits || count != input.count || min != input.min || max != input.max ||
          unit != input.unit || v != (padding ? kPadding : kAbsolute)) return false;
      for (size_t u = 0; u < used; ++u)
        if (usages[u].page != input.page || usages[u].id != input.usages[u]) return false;
      used = 0;
      break;
    }
    default: return false;
    }
  }
  return false;
}

constexpr PenDescriptor kPenDescriptor = makePenDescriptor();
static_assert(validatePenDescriptor(kPenDescriptor.bytes, kPenDescriptor.length));

struct PenAxes {
  uint8_t flags = 0;
  uint8_t buttons = 0;   // bit 0: the second (upper) barrel — Button page usage 2
  int32_t pressure = 0, tiltX = 0, tiltY = 0;
};

struct PanelPoint { int32_t x = 0, y = 0; };

struct PenSample {
  PanelPoint point;
  PenAxes axes;
};

namespace detail {
constexpr bool validAxes(const PenAxes &a)
{
  if (a.flags & ~kFlags) return false;
  if (a.buttons > 1) return false;   // only the second barrel's Button bit exists
  if (!(a.flags & kInRange)) return !a.flags && !a.buttons && !a.pressure && !a.tiltX && !a.tiltY;
  return a.pressure >= 0 && a.pressure <= kPressureMax &&
         ((a.flags & (kTip | kEraser)) || a.pressure == 0) &&
         a.tiltX >= -kTiltMax && a.tiltX <= kTiltMax && a.tiltY >= -kTiltMax && a.tiltY <= kTiltMax;
}

inline PenAxes decodeAxes(uint8_t flags, uint8_t buttons, const uint8_t *data)
{
  return {flags, buttons, le16(data), int32_t(signedValue(data[2], 1)), int32_t(signedValue(data[3], 1))};
}

inline void put16(uint8_t *out, int32_t value)
{
  out[0] = uint8_t(value);
  out[1] = uint8_t(uint32_t(value) >> 8);
}
}  // namespace detail

// Clamp in panel space, then rotate clockwise as PianoTouch does. Scale the
// rotated desktop onto the descriptor's fixed logical bounds, rounding to the
// nearest integer. The signed tilt components follow the same clockwise transform.
inline PenSample mapPen(PenSample sample, uint32_t degrees)
{
  const PatPoint p = pat_rotate(degrees, sample.point.x, sample.point.y, kPanelW, kPanelH);
  const int32_t xmax = p.width - 1, ymax = p.height - 1;
  sample.point = {int32_t((int64_t(p.x) * kXMax + xmax / 2) / xmax),
                  int32_t((int64_t(p.y) * kYMax + ymax / 2) / ymax)};
  PenAxes &a = sample.axes;
  a.flags &= kFlags;
  a.buttons &= 1;
  if (!(a.flags & kInRange)) {
    a = {};
    return sample;  // keep the last position in a release
  }
  a.pressure = (a.flags & (kTip | kEraser)) ? clampRange(a.pressure, 0, kPressureMax) : 0;
  const int32_t tx = clampRange(a.tiltX, -kTiltMax, kTiltMax);
  const int32_t ty = clampRange(a.tiltY, -kTiltMax, kTiltMax);
  switch (degrees) {
  case 90:  a.tiltX = -ty; a.tiltY = tx; break;
  case 180: a.tiltX = -tx; a.tiltY = -ty; break;
  case 270: a.tiltX = ty; a.tiltY = -tx; break;
  default:  a.tiltX = tx; a.tiltY = ty; break;
  }
  return sample;
}

// USB report: ID, five switch bits with zero padding, X/Y/pressure LE16, signed
// 8-bit X/Y tilt, then the Button-page byte (bit 0: the second barrel, the rest
// constant zero). Capacity may include room for following reports.
inline bool packPenReport(PenSample sample, uint32_t degrees, uint8_t *out, size_t capacity)
{
  if (!out || capacity < kPenReportBytes) return false;
  sample = mapPen(sample, degrees);
  out[0] = kPenReportId;
  out[1] = sample.axes.flags;
  detail::put16(out + 2, sample.point.x);
  detail::put16(out + 4, sample.point.y);
  detail::put16(out + 6, sample.axes.pressure);
  out[8] = uint8_t(sample.axes.tiltX);
  out[9] = uint8_t(sample.axes.tiltY);
  out[10] = sample.axes.buttons;
  return true;
}

inline bool decodePenReport(const uint8_t *data, size_t len, PenSample &out)
{
  // The decoded position is in descriptor coordinates after rotation.
  if (!data || len != kPenReportBytes || data[0] != kPenReportId) return false;
  const PenSample p{{le16(data + 2), le16(data + 4)}, detail::decodeAxes(data[1], data[10] & 1, data + 6)};
  if (p.point.x > kXMax || p.point.y > kYMax || (data[10] & ~uint8_t{1}) || !detail::validAxes(p.axes)) return false;
  out = p;
  return true;
}

// HOGP 1.0 §4.8.1: the Report Reference supplies the ID and type separately
// from the ATT notification. The Focus Pen (M80p, product 0x4d80) Report Map
// (pinned reference pen.cpp): report 5 carries the tip pressure — 15 bytes
// including the ID, LE16 at +1, accepted range 0..kPressureMax; the remaining
// 12 bytes are reserved and not decoded (no invented tilt/position fields).
// Report 2 carries the barrel usage byte — 2 bytes including the ID: 0x4e is
// the first (lower) barrel, 0x4b the second (upper), 0 none. P81c's 0x6e
// squeeze belongs to another product and is rejected here.
constexpr uint8_t kInputReport = 1, kAttNotification = 0x1b;
constexpr uint8_t kPressureReportId = 5, kButtonsReportId = 2;
constexpr size_t kPressureReportBytes = 15, kButtonsReportBytes = 2;
constexpr size_t kAttHeaderBytes = 3;   // opcode, value handle LE16, report ID
constexpr uint8_t kBarrelLowerUsage = 0x4e, kBarrelUpperUsage = 0x4b;
constexpr uint8_t kBarrelLower = 1u << 0, kBarrelUpper = 1u << 1;

struct HogpReport {
  uint16_t handle = 0;  // discovered Report characteristic value handle
  uint8_t id = 0, type = 0;
};

inline bool hogpHeader(const HogpReport &report, const uint8_t *data, size_t len, size_t reportBytes)
{
  return data && len == kAttHeaderBytes + reportBytes && report.type == kInputReport && report.handle &&
         data[0] == kAttNotification && le16(data + 1) == report.handle && data[3] == report.id;
}

// BLE report 5 -> the tip pressure (0..kPressureMax; larger is rejected).
inline bool decodePressureNotification(const HogpReport &report, const uint8_t *data, size_t len, int32_t &pressure)
{
  if (!hogpHeader(report, data, len, kPressureReportBytes)) return false;
  const int32_t value = le16(data + 4);
  if (value > kPressureMax) return false;
  pressure = value;
  return true;
}

// BLE report 2 -> the raw barrel bits (kBarrelLower / kBarrelUpper).
inline bool decodeButtonsNotification(const HogpReport &report, const uint8_t *data, size_t len, uint8_t &barrels)
{
  if (!hogpHeader(report, data, len, kButtonsReportBytes)) return false;
  switch (data[4]) {
  case 0: barrels = 0; return true;
  case kBarrelLowerUsage: barrels = kBarrelLower; return true;
  case kBarrelUpperUsage: barrels = kBarrelUpper; return true;
  default: return false;
  }
}

// --- NT36532E type-29 pen frames -----------------------------------------------------------
// A type-29 packet carries raw mutual-capacitance matrices plus metadata, not
// coordinates: the solver (stage 3, private M80p calibration) turns the four
// arrays into the point and tilt. Layout and checks follow the pinned reference
// decoder (nvt_stylus_frame.cpp) for this panel's geometry: 60 x 40 main-touch
// planes, 12 x 40 and 60 x 8 pen planes, four 480-element signed LE16 arrays,
// then a 20-byte pen checksum trailer and one 600-node quarter of the
// 2400-node hand matrix. The LE16 at +68 (raw_pressure) is a diagnostic only —
// BLE report 5 carries the authoritative force.

constexpr uint8_t kStylusMarker = 0xa5;
constexpr uint8_t kStylusFrameType = 29;   // 0x1d; type 17 is not converted
constexpr size_t kStylusPacketMin = 5160;  // header + arrays + trailer + one hand quarter
constexpr size_t kStylusTrailerOffset = 3940;
constexpr size_t kStylusQuarterNodes = 600, kStylusQuarterBytes = 2 * kStylusQuarterNodes;
constexpr uint8_t kStylusRateModes = 7;   // frame-rate mode +61: 0..6
constexpr uint16_t kStylusRateHz[kStylusRateModes] = {120, 180, 240, 360, 60, 480, 144};

enum class StylusReject : uint8_t { none, length, marker, type, geometry, quarter, outerChecksum, trailerChecksum };

struct StylusFrameInfo {
  StylusReject reject = StylusReject::length;
  uint8_t scanMode = 0;          // +24: mode 4 is the special-metadata flag
  uint8_t rateMode = 0;          // +61, see kStylusRateHz
  uint8_t quarter = 0;           // +75: the hand quarter carried, 1..4
  uint8_t rawDistance = 0;       // +80: special state / hover presence
  uint16_t frameNo = 0;          // +66: the pen frame counter
  uint16_t rawPressure = 0;      // +68: diagnostic, never authoritative force
  int8_t frequencyRequest = -1;  // +81: bounded encoding, 0..63 with low nibble <= 3
  bool valid() const { return reject == StylusReject::none; }
};

// The reference's additive checksum over [20, 20 + count*4): the LE16 at
// header+4 is the additive complement, header+12 its complement and header+16
// the word-count complement; the region's end is bounded by requiredEnd..
// maximumEnd. Both the outer checksum (header 0) and the pen trailer's second
// checksum (header = kStylusTrailerOffset, whose extent must cover all four
// arrays but stop before its own checksum word) use it, always summing from
// the packet's own +20.
inline bool stylusChecksum(const uint8_t *p, size_t bytes, size_t header, size_t requiredEnd, size_t maximumEnd)
{
  if (!p || header > bytes || bytes - header < 20) return false;
  const uint32_t count = le32(p + header + 8);
  if (!count || count > 0x7fffffffu || count > (bytes - 20) / 4) return false;
  const size_t limit = 20 + size_t(count) * 4;
  if (limit < requiredEnd || limit > maximumEnd) return false;
  const uint16_t expected = le16(p + header + 4);
  if (le16(p + header + 12) != uint16_t(~expected) || le32(p + header + 16) != ~count) return false;
  uint32_t sum = 0;
  for (size_t i = 20; i < limit; i += 2) sum += le16(p + i);
  return uint16_t(0u - sum) == expected;
}

// Structural gate for one type-29 packet (the packet starts at frame +
// kTransportBytes; len is its payload size). It validates shape, geometry and
// both checksums, and never interprets the matrices.
inline bool parseStylusFrame(const uint8_t *p, size_t len, StylusFrameInfo &out)
{
  out = {};
  if (!p || len < kStylusPacketMin || len > kMaxPayload) return false;
  if (p[0] != kStylusMarker) {   // the framing byte sits outside both checksums
    out.reject = StylusReject::marker;
    return false;
  }
  if (p[56] != kStylusFrameType) {
    out.reject = StylusReject::type;
    return false;
  }
  // Metadata dims at +71..+74 (12 x 40 and 60 x 8 pen planes) and the
  // main-touch quarter geometry at +48/+49 (60 x 40).
  if (p[48] != 60 || p[49] != 40 || p[71] != 12 || p[72] != 40 || p[73] != 60 || p[74] != 8) {
    out.reject = StylusReject::geometry;
    return false;
  }
  out.quarter = p[75];
  if (out.quarter < 1 || out.quarter > 4 || le16(p + 76) != kStylusQuarterBytes) {
    out.reject = StylusReject::quarter;
    return false;
  }
  if (!stylusChecksum(p, len, 0, kStylusPacketMin, len)) {
    out.reject = StylusReject::outerChecksum;
    return false;
  }
  if (!stylusChecksum(p, len, kStylusTrailerOffset, kStylusTrailerOffset, kStylusTrailerOffset + 4)) {
    out.reject = StylusReject::trailerChecksum;
    return false;
  }
  out.scanMode = p[24];
  out.rateMode = p[61];
  out.frameNo = le16(p + 66);
  out.rawPressure = le16(p + 68);
  out.rawDistance = p[80];
  const uint8_t freq = p[81];
  out.frequencyRequest = freq <= 63 && (freq & 15) <= 3 ? int8_t(freq) : int8_t(-1);
  out.reject = StylusReject::none;
  return true;
}

struct PenUpdate {
  bool hasReport = false;
  bool cancelTouches = false;  // cancel and release forwarded contacts before the pen report
  uint8_t report[kPenReportBytes] = {};
};

// Feed host receipt timestamps from a single monotonic clock, in milliseconds.
// Fusion follows the reference policy: proximity is coordinate-valid from the
// SPI side (a valid type-29 frame with a solver point) and never waits for
// BLE; contact is proximity plus a fresh report-5 pressure > 0; report-2
// buttons publish immediately, without the next matrix frame. BLE samples
// older than the last are ignored, pressure queues are bounded, and every
// stale or disconnected path releases the tip, both barrels and the pressure.
// poll() handles silence; disconnect() releases the pen and clears all caches.
class PenFusion {
public:
  explicit PenFusion(uint64_t maxAgeMs, uint32_t rotation = 0)
    : maxAgeMs_(maxAgeMs ? maxAgeMs : 1), rotation_(rotation) {}

  // The point is the type-29 solver's output for this frame (stage 3 owns the
  // solver; stage 1 feeds the validated raw frame and its point here).
  PenUpdate panelFrame(uint64_t now, const uint8_t *frame, size_t len, uint32_t payloadBytes, PanelPoint point)
  {
    PenUpdate out;
    if (!advance(now, out) || len != kTransportBytes + payloadBytes || !parseStylusFrame(frame + kTransportBytes, payloadBytes, scratch_))
      return out;
    point_ = point;
    havePoint_ = true;
    pointTime_ = now;
    emitFrame(out);
    return out;
  }

  // BLE report 5: the pressure joins the bounded timestamped queue (one report
  // consumed per matrix frame; monotonic ordering).
  PenUpdate pressure(uint64_t now, const HogpReport &report, const uint8_t *data, size_t len)
  {
    PenUpdate out;
    int32_t value = 0;
    if (!advance(now, out) || !decodePressureNotification(report, data, len, value)) return out;
    if (haveLastPressure_ && now < lastPressureMs_) return out;
    haveLastPressure_ = true;
    lastPressureMs_ = now;
    if (pressureCount_ == kPressureQueue) {   // full: drop the oldest
      pressureHead_ = (pressureHead_ + 1) % kPressureQueue;
      --pressureCount_;
    }
    const size_t at = (pressureHead_ + pressureCount_) % kPressureQueue;
    pressureQueue_[at] = value;
    pressureTimes_[at] = now;
    ++pressureCount_;
    return out;
  }

  // BLE report 2: barrels publish immediately (while the pen is in range).
  PenUpdate buttons(uint64_t now, const HogpReport &report, const uint8_t *data, size_t len)
  {
    PenUpdate out;
    uint8_t barrels = 0;
    if (!advance(now, out) || !decodeButtonsNotification(report, data, len, barrels)) return out;
    barrels_ = barrels;
    haveButtons_ = true;
    buttonsTime_ = now;
    if (inRange_) emit({point_, current()}, out);
    return out;
  }

  PenUpdate poll(uint64_t now)
  {
    PenUpdate out;
    advance(now, out);
    return out;
  }

  PenUpdate disconnect(uint64_t now)
  {
    PenUpdate out;
    if (!advance(now, out)) return out;
    pressureHead_ = pressureCount_ = 0;
    haveLastPressure_ = false;
    barrels_ = 0;
    haveButtons_ = false;
    endRange(out);
    return out;
  }

  // Call for each validated touch snapshot, including palms and the empty
  // snapshot. After range exit, require a fresh all-up frame before forwarding
  // further contacts so a resting finger or palm cannot become a new touch.
  bool forwardTouches(unsigned contacts)
  {
    if (!touchBlocked_) return true;
    if (!inRange_ && contacts == 0) touchBlocked_ = false;
    return false;
  }

private:
  static constexpr size_t kPressureQueue = 10;   // the reference's bounded queue

  bool advance(uint64_t now, PenUpdate &out)
  {
    if (now < now_) return false;
    now_ = now;
    if (havePoint_ && now - pointTime_ >= maxAgeMs_) havePoint_ = false;
    if (haveButtons_ && now - buttonsTime_ >= maxAgeMs_) haveButtons_ = false;
    // The tip releases as soon as its force goes stale; the coordinates'
    // staleness ends the whole range.
    if (inRange_ && pressure_ && now - pressureTime_ >= maxAgeMs_) {
      pressure_ = 0;
      emit({point_, current()}, out);
    }
    if (inRange_ && !havePoint_) endRange(out);
    return true;
  }

  // One queued report consumed per matrix frame; stale entries are dropped.
  int32_t consumePressure()
  {
    while (pressureCount_) {
      const size_t at = pressureHead_;
      pressureHead_ = (pressureHead_ + 1) % kPressureQueue;
      --pressureCount_;
      if (now_ - pressureTimes_[at] < maxAgeMs_) {
        pressure_ = pressureQueue_[at];
        pressureTime_ = pressureTimes_[at];
        break;
      }
    }
    return pressure_;
  }

  PenAxes current()
  {
    PenAxes a;
    a.flags = kInRange;
    if (!haveButtons_) barrels_ = 0;
    if (barrels_ & kBarrelLower) a.flags |= kBarrel;      // first (lower) barrel
    a.buttons = (barrels_ & kBarrelUpper) ? 1 : 0;        // second (upper): Button usage 2
    if (pressure_ && now_ - pressureTime_ >= maxAgeMs_) pressure_ = 0;   // the freshness cap
    a.pressure = pressure_;
    if (a.pressure > 0) a.flags |= kTip;
    return a;
  }

  void emit(PenSample sample, PenUpdate &out) const
  {
    out.hasReport = packPenReport(sample, rotation_, out.report, sizeof out.report);
  }

  void emitFrame(PenUpdate &out)
  {
    if (!inRange_) {
      inRange_ = true;
      touchBlocked_ = true;
      out.cancelTouches = true;
    }
    consumePressure();
    emit({point_, current()}, out);
  }

  void endRange(PenUpdate &out)
  {
    if (inRange_) emit({point_, {}}, out);
    inRange_ = havePoint_ = false;
    pressure_ = 0;
  }

  const uint64_t maxAgeMs_;
  const uint32_t rotation_;
  uint64_t now_ = 0, pointTime_ = 0, buttonsTime_ = 0, lastPressureMs_ = 0;
  int32_t pressureQueue_[kPressureQueue] = {};
  uint64_t pressureTimes_[kPressureQueue] = {};
  size_t pressureHead_ = 0, pressureCount_ = 0;
  PanelPoint point_;
  StylusFrameInfo scratch_;
  int32_t pressure_ = 0;
  uint64_t pressureTime_ = 0;
  uint8_t barrels_ = 0;
  bool havePoint_ = false, haveButtons_ = false, haveLastPressure_ = false, inRange_ = false, touchBlocked_ = false;
};

}  // namespace pianotouch::stylus
#endif
