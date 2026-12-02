// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline Pen/Stylus HID, Focus Pen BLE reports 5/2, NT36532E type-29 frames,
// and touch handoff.
// Build: c++ -std=c++20 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer -I.. stylus_hid_host.cpp -o /tmp/stylus_hid_host && /tmp/stylus_hid_host
#include "StylusHidModel.h"
#include "TouchNative.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <vector>

#if defined(__APPLE__) && __has_include(<IOKit/hid/IOHIDUsageTables.h>)
#include <IOKit/hid/IOHIDUsageTables.h>
#else
enum {
  kHIDPage_Button = 0x09, kHIDPage_Digitizer = 0x0d, kHIDPage_GenericDesktop = 0x01,
  kHIDUsage_Dig_Pen = 0x02, kHIDUsage_Dig_Stylus = 0x20, kHIDUsage_Dig_TipSwitch = 0x42,
  kHIDUsage_Dig_BarrelSwitch = 0x44, kHIDUsage_Dig_Eraser = 0x45, kHIDUsage_Dig_Invert = 0x3c,
  kHIDUsage_Dig_InRange = 0x32, kHIDUsage_Dig_TipPressure = 0x30, kHIDUsage_Dig_XTilt = 0x3d,
  kHIDUsage_Dig_YTilt = 0x3e, kHIDUsage_GD_X = 0x30, kHIDUsage_GD_Y = 0x31,
};
#endif

using namespace pianotouch;
using namespace pianotouch::stylus;

static unsigned checks, failures;
#define CHECK(c) do { ++checks; if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

static bool sameAxes(const PenAxes &a, const PenAxes &b)
{
  return a.flags == b.flags && a.buttons == b.buttons && a.pressure == b.pressure && a.tiltX == b.tiltX &&
         a.tiltY == b.tiltY;
}

static bool samePoint(PanelPoint a, PanelPoint b)
{
  return a.x == b.x && a.y == b.y;
}

static void testDescriptor()
{
  // Independent HID 1.11 fixture for the input layout: the reference contract's
  // field set (pressure 8191, tilt +-60, Button-page second barrel). Check
  // usage IDs against Apple's SDK on macOS and fixed HID Usage Tables values
  // elsewhere.
  constexpr uint8_t expected[] = {
    0x05, kHIDPage_Digitizer, 0x09, kHIDUsage_Dig_Pen, 0xa1, 1, 0x85, 1,
    0x09, kHIDUsage_Dig_Stylus, 0xa1, 2,
    0x09, kHIDUsage_Dig_TipSwitch, 0x09, kHIDUsage_Dig_BarrelSwitch,
    0x09, kHIDUsage_Dig_Eraser, 0x09, kHIDUsage_Dig_Invert, 0x09, kHIDUsage_Dig_InRange,
    0x15, 0, 0x25, 1, 0x65, 0, 0x75, 1, 0x95, 5, 0x81, 2,
    0x15, 0, 0x25, 1, 0x65, 0, 0x75, 1, 0x95, 3, 0x81, 3,
    0x05, kHIDPage_GenericDesktop, 0x09, kHIDUsage_GD_X,
    0x15, 0, 0x26, 0x7f, 0x0c, 0x65, 0, 0x75, 16, 0x95, 1, 0x81, 2,
    0x09, kHIDUsage_GD_Y,
    0x15, 0, 0x26, 0x57, 0x08, 0x65, 0, 0x75, 16, 0x95, 1, 0x81, 2,
    0x05, kHIDPage_Digitizer, 0x09, kHIDUsage_Dig_TipPressure,
    0x15, 0, 0x26, 0xff, 0x1f, 0x65, 0, 0x75, 16, 0x95, 1, 0x81, 2,
    0x09, kHIDUsage_Dig_XTilt, 0x09, kHIDUsage_Dig_YTilt,
    0x15, 0xc4, 0x25, 60, 0x65, 0x14, 0x75, 8, 0x95, 2, 0x81, 2,
    0x05, kHIDPage_Button, 0x09, 2,
    0x15, 0, 0x25, 2, 0x65, 0, 0x75, 1, 0x95, 2, 0x81, 2,
    0x15, 0, 0x25, 1, 0x65, 0, 0x75, 1, 0x95, 6, 0x81, 3,
    0xc0, 0xc0,
  };
  const auto d = makePenDescriptor();
  CHECK(d.length == sizeof expected);
  CHECK(std::equal(std::begin(expected), std::end(expected), d.bytes));
  CHECK(validatePenDescriptor(expected, sizeof expected));
  CHECK(!validatePenDescriptor(nullptr, sizeof expected));
  CHECK(!validatePenDescriptor(expected, std::numeric_limits<size_t>::max()));
  for (size_t len = 0; len < sizeof expected; ++len) {
    const std::vector<uint8_t> truncated(expected, expected + len);
    CHECK(!validatePenDescriptor(truncated.data(), truncated.size()));
  }
  std::vector<uint8_t> bytes(expected, std::end(expected));
  bytes.push_back(0xc0);
  CHECK(!validatePenDescriptor(bytes.data(), bytes.size()));
  bytes.pop_back();
  // Same schema with an extended Usage item and a two-byte Report Size.
  bytes.erase(bytes.begin() + 2, bytes.begin() + 4);
  bytes.insert(bytes.begin() + 2, {0x0b, 2, 0, 0x0d, 0});
  const auto size = std::find(bytes.begin(), bytes.end(), 0x75);
  *size = 0x76;
  bytes.insert(size + 2, 0);
  CHECK(validatePenDescriptor(bytes.data(), bytes.size()));
  // Corrupt page, collection types, ID, usage, count, flags, logical bounds or unit.
  constexpr size_t offsets[] = {1, 5, 7, 9, 11, 13, 31, 33, 54, 85, 100, 102, 114, 136, 140};
  static_assert(sizeof expected == 141);
  for (size_t i : offsets) {
    auto malformed = d;
    malformed.bytes[i] ^= 0x04;
    CHECK(!validatePenDescriptor(malformed.bytes, malformed.length));
  }
  // Large count/size values reach Input validation without driving its loop.
  for (const uint8_t item : {0x75, 0x95}) {
    bytes.assign(expected, std::end(expected));
    const auto first = std::find(bytes.begin(), bytes.end(), item);
    const auto insertAt = bytes.erase(first, first + 2);
    bytes.insert(insertAt, {uint8_t(item | 2), 0xff, 0xff, 0xff, 0xff});
    CHECK(!validatePenDescriptor(bytes.data(), bytes.size()));
  }
  for (const uint8_t item : {0xa1, 0xfe}) {
    bytes.assign(expected, std::end(expected));
    bytes.insert(bytes.begin() + 12, {item, 0xff, 0xff, 0xff, 0xff});
    CHECK(!validatePenDescriptor(bytes.data(), bytes.size()));
  }
}

using HidBytes = std::array<uint8_t, kPenReportBytes>;

static void testPenReports()
{
  const PenSample sample{{3199, 2135}, {0x1f, 1, 8191, -60, 60}};
  constexpr HidBytes expected{1, 0x1f, 0x7f, 0x0c, 0x57, 0x08, 0xff, 0x1f, 0xc4, 0x3c, 1};
  HidBytes packed{};
  CHECK(packPenReport(sample, 0, packed.data(), packed.size()));
  CHECK(packed == expected);
  PenSample decoded;
  CHECK(decodePenReport(expected.data(), expected.size(), decoded));
  CHECK(samePoint(decoded.point, sample.point) && sameAxes(decoded.axes, sample.axes));
  CHECK(!packPenReport(sample, 0, nullptr, sizeof packed));
  CHECK(!decodePenReport(nullptr, sizeof packed, decoded));
  constexpr uint8_t guard = 0xee;
  std::array<uint8_t, 13> buffer;
  buffer.fill(guard);
  for (size_t len = 0; len < expected.size(); ++len) {
    CHECK(!packPenReport(sample, 0, buffer.data() + 1, len));
    const std::vector<uint8_t> truncated(expected.data(), expected.data() + len);
    CHECK(!decodePenReport(truncated.data(), truncated.size(), decoded));
  }
  CHECK(std::all_of(buffer.begin(), buffer.end(), [](uint8_t b) { return b == guard; }));
  CHECK(packPenReport(sample, 0, buffer.data() + 1, buffer.size() - 1));
  CHECK(buffer.front() == guard && buffer.back() == guard);
  CHECK(!decodePenReport(buffer.data() + 1, buffer.size() - 1, decoded));
  // Reject bad ID, nonzero padding, out-of-range bounds and inconsistent switches.
  const HidBytes invalid[] = {
    {0, 0x1f, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x30, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x10, 0x80, 0x0c, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x10, 0, 0, 0x58, 0x08, 0, 0, 0, 0, 0},
    {1, 0x11, 0, 0, 0, 0, 0, 0x20, 0, 0, 0},
    {1, 0x10, 0, 0, 0, 0, 1, 0, 0, 0, 0},
    {1, 0x10, 0, 0, 0, 0, 0, 0, 0x3d, 0, 0},
    {1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0xc3, 0},
    {1, 0x10, 0, 0, 0, 0, 0, 0, 0, 0, 2},
    {1, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, 0x00, 0, 0, 0, 0, 0, 0, 1, 0, 0},
  };
  for (const auto &bad : invalid) {
    CHECK(!decodePenReport(bad.data(), bad.size(), decoded));
    CHECK(samePoint(decoded.point, sample.point) && sameAxes(decoded.axes, sample.axes));
  }
  for (unsigned flags = 0; flags <= 255; ++flags) {
    const PenSample raw{{0, 0}, {uint8_t(flags), 0, 123, -1, 45}};
    CHECK(packPenReport(raw, 0, packed.data(), packed.size()));
    CHECK(decodePenReport(packed.data(), packed.size(), decoded));
    const unsigned activeFlags = flags & 16 ? flags & 31 : 0;
    CHECK(decoded.axes.flags == activeFlags);
    CHECK(decoded.axes.buttons == 0);
    CHECK(decoded.axes.pressure == (activeFlags & 5 ? 123 : 0));
    CHECK(decoded.axes.tiltX == (activeFlags ? -1 : 0) && decoded.axes.tiltY == (activeFlags ? 45 : 0));
  }
}

static void testRotation()
{
  constexpr int32_t low = std::numeric_limits<int32_t>::min(), high = std::numeric_limits<int32_t>::max();
  constexpr PanelPoint inputs[]{{low, low}, {high, low}, {high, high}, {low, high}, {800, 500}};
  constexpr PanelPoint expected[][5] = {
    {{0, 0}, {3199, 0}, {3199, 2135}, {0, 2135}, {800, 500}},
    {{3199, 0}, {3199, 2135}, {0, 2135}, {0, 0}, {2450, 534}},
    {{3199, 2135}, {0, 2135}, {0, 0}, {3199, 0}, {2399, 1635}},
    {{0, 2135}, {0, 0}, {3199, 0}, {3199, 2135}, {749, 1601}},
  };
  constexpr int32_t tilt[][2]{{-33, 60}, {-60, -33}, {33, -60}, {60, 33}};
  for (unsigned r = 0; r < 4; ++r) {
    for (unsigned i = 0; i < 5; ++i) {
      HidBytes packet{};
      CHECK(packPenReport({inputs[i], {0x11, 0, high, -33, high}}, r * 90, packet.data(), packet.size()));
      PenSample out;
      CHECK(decodePenReport(packet.data(), packet.size(), out));
      CHECK(samePoint(out.point, expected[r][i]));
      CHECK(sameAxes(out.axes, {0x11, 0, 8191, tilt[r][0], tilt[r][1]}));
    }
  }
  const auto fallback = mapPen({inputs[4], {0x11, 0, low, low, high}}, 45);
  CHECK(samePoint(fallback.point, inputs[4]));
  CHECK(sameAxes(fallback.axes, {0x11, 0, 0, -60, 60}));
}

constexpr uint16_t kHandle = 0x3412;
constexpr HogpReport pressureReport{kHandle, kPressureReportId, kInputReport},
    buttonsReport{kHandle, kButtonsReportId, kInputReport};
constexpr size_t kPressureBytes = kAttHeaderBytes + kPressureReportBytes;
constexpr size_t kButtonsBytes = kAttHeaderBytes + kButtonsReportBytes;

static void writeLe(uint8_t *bytes, uint32_t value, unsigned count)
{
  for (unsigned i = 0; i < count; ++i) bytes[i] = uint8_t(value >> (8 * i));
}

static std::vector<uint8_t> pressurePacket(int32_t force, uint8_t fill = 0)
{
  std::vector<uint8_t> bytes(kPressureBytes, fill);
  bytes[0] = kAttNotification;
  writeLe(bytes.data() + 1, kHandle, 2);
  bytes[3] = kPressureReportId;
  writeLe(bytes.data() + 4, uint32_t(force), 2);
  return bytes;
}

static std::vector<uint8_t> buttonsPacket(uint8_t usage)
{
  return {kAttNotification, uint8_t(kHandle), uint8_t(kHandle >> 8), kButtonsReportId, usage};
}

static void testBle()
{
  // The Focus Pen Report Map: report 5 is the pressure (LE16, 0..8191; the
  // other 12 bytes are reserved), report 2 the barrel usage byte.
  int32_t pressure = -1;
  uint8_t barrels = 0xff;
  const auto down = pressurePacket(564, 0xa5);
  CHECK(decodePressureNotification(pressureReport, down.data(), down.size(), pressure));
  CHECK(pressure == 564);
  CHECK(decodePressureNotification(pressureReport, pressurePacket(0).data(), kPressureBytes, pressure) && pressure == 0);
  CHECK(decodePressureNotification(pressureReport, pressurePacket(kPressureMax).data(), kPressureBytes, pressure) &&
        pressure == kPressureMax);
  CHECK(!decodePressureNotification(pressureReport, pressurePacket(kPressureMax + 1).data(), kPressureBytes, pressure));
  CHECK(decodePressureNotification(pressureReport, pressurePacket(10, 0xee).data(), kPressureBytes, pressure) &&
        pressure == 10);   // the reserved bytes carry anything
  CHECK(!decodePressureNotification(pressureReport, nullptr, kPressureBytes, pressure));
  for (size_t len = 0; len < down.size(); ++len) {
    const std::vector<uint8_t> truncated(down.data(), down.data() + len);
    CHECK(!decodePressureNotification(pressureReport, truncated.data(), truncated.size(), pressure));
  }
  std::vector<uint8_t> extra(down);
  extra.push_back(0);
  CHECK(!decodePressureNotification(pressureReport, extra.data(), extra.size(), pressure));
  CHECK(pressure == 10);
  const HogpReport wrongReports[] = {{0x1234, kPressureReportId, kInputReport}, {0, kPressureReportId, kInputReport},
                                     {kHandle, kInputReport, kInputReport}, {kHandle, kPressureReportId, 2}};
  for (const HogpReport &wrong : wrongReports)
    CHECK(!decodePressureNotification(wrong, down.data(), down.size(), pressure));
  const auto lower = buttonsPacket(kBarrelLowerUsage), upper = buttonsPacket(kBarrelUpperUsage),
             none = buttonsPacket(0);
  CHECK(decodeButtonsNotification(buttonsReport, lower.data(), kButtonsBytes, barrels) && barrels == kBarrelLower);
  CHECK(decodeButtonsNotification(buttonsReport, upper.data(), kButtonsBytes, barrels) && barrels == kBarrelUpper);
  CHECK(decodeButtonsNotification(buttonsReport, none.data(), kButtonsBytes, barrels) && barrels == 0);
  CHECK(!decodeButtonsNotification(buttonsReport, buttonsPacket(0x6e).data(), kButtonsBytes, barrels));   // P81c squeeze
  for (unsigned usage = 1; usage <= 255; ++usage) {
    if (usage == kBarrelLowerUsage || usage == kBarrelUpperUsage) continue;
    const auto packet = buttonsPacket(uint8_t(usage));
    CHECK(!decodeButtonsNotification(buttonsReport, packet.data(), packet.size(), barrels));
  }
  CHECK(barrels == 0);
  for (size_t len = 0; len < kButtonsBytes; ++len) {
    CHECK(!decodeButtonsNotification(buttonsReport, lower.data(), len, barrels));
    CHECK(!decodePressureNotification(pressureReport, lower.data(), len, pressure));
  }
  for (const HogpReport &wrong : wrongReports)
    CHECK(!decodeButtonsNotification(wrong, lower.data(), lower.size(), barrels));
  CHECK(!decodeButtonsNotification(buttonsReport, nullptr, kButtonsBytes, barrels));
  CHECK(!decodeButtonsNotification(buttonsReport, down.data(), down.size(), barrels));   // report 5 is not report 2
}

// --- NT36532E type-29 packets --------------------------------------------------------------

constexpr size_t payloadBytes = kStylusPacketMin;
using PacketBytes = std::array<uint8_t, payloadBytes>;
using FrameBytes = std::array<uint8_t, kTransportBytes + payloadBytes>;

// The additive checksum's fields for a covered region ending at limit.
static void putChecksum(uint8_t *p, size_t header, size_t limit)
{
  uint32_t sum = 0;
  for (size_t i = 20; i < limit; i += 2) sum += le16(p + i);
  const uint16_t expected = uint16_t(0u - sum);
  const uint32_t words = uint32_t((limit - 20) / 4);
  writeLe(p + header + 4, expected, 2);
  writeLe(p + header + 8, words, 4);
  writeLe(p + header + 12, uint16_t(~expected), 2);
  writeLe(p + header + 16, ~words, 4);
}

static PacketBytes stylusPacket(uint8_t quarter = 1, uint16_t frameNo = 7, uint16_t rawPressure = 1234,
                                uint8_t distance = 0, uint8_t rate = 2, uint8_t scan = 4, uint8_t freq = 0)
{
  PacketBytes p{};
  p[0] = 0xa5;
  p[24] = scan;
  p[48] = 60;
  p[49] = 40;
  p[56] = kStylusFrameType;
  p[61] = rate;
  writeLe(p.data() + 66, frameNo, 2);
  writeLe(p.data() + 68, rawPressure, 2);
  p[71] = 12;
  p[72] = 40;
  p[73] = 60;
  p[74] = 8;
  p[75] = quarter;
  writeLe(p.data() + 76, kStylusQuarterBytes, 2);
  p[80] = distance;
  p[81] = freq;
  for (size_t i = 100; i < kStylusTrailerOffset; ++i) p[i] = uint8_t(i ^ 0x35);   // the four arrays
  putChecksum(p.data(), kStylusTrailerOffset, kStylusTrailerOffset);   // the pen trailer covers the arrays
  for (size_t i = kStylusTrailerOffset + 20; i < payloadBytes; ++i) p[i] = uint8_t(i);   // the hand quarter
  putChecksum(p.data(), 0, payloadBytes);   // the outer checksum covers everything
  return p;
}

static FrameBytes stylusFrame()
{
  FrameBytes f{};
  const PacketBytes packet = stylusPacket();
  std::copy(packet.begin(), packet.end(), f.begin() + ptrdiff_t(kTransportBytes));
  return f;
}

static void expectPen(const PenUpdate &update, PanelPoint point, const PenAxes &axes, bool cancel = false)
{
  PenSample out;
  CHECK(update.hasReport && update.cancelTouches == cancel);
  CHECK(decodePenReport(update.report, sizeof update.report, out));
  CHECK(samePoint(out.point, point) && sameAxes(out.axes, axes));
}

static void expectQuiet(const PenUpdate &update) { CHECK(!update.hasReport && !update.cancelTouches); }

static void testHandoff()
{
  const auto frame = stylusFrame();
  const NativeContact fingers[]{{9, false, 20, 30, 20, 30}, {43, false, 35, 60, 35, 60}};
  PenFusion model(40);
  NativeRouter touch;
  auto touchFrame = [&](unsigned n) {
    NativeOut out{};
    if (model.forwardTouches(n))
      nativeUpdate(touch, fingers, n, 3200, 2136, 3200, 2136, out);
    return out;
  };
  CHECK(touchFrame(2).count == 1 && touch.downs == 2);
  // Proximity is the SPI half of the contract: the first valid type-29 frame
  // starts the range (hover: tip up, pressure 0) and cancels the touches.
  const auto entry = model.panelFrame(10, frame.data(), frame.size(), payloadBytes, {14, 95});
  expectPen(entry, {14, 95}, {kInRange, 0, 0, 0, 0}, true);
  NativeOut cancelled{};
  if (entry.cancelTouches) nativeCancel(touch, cancelled);
  CHECK(touch.cancels == 1 && nativeIdle(touch) && cancelled.count == 2);
  for (const unsigned offset : {1, 7}) {
    CHECK(cancelled.report[0][offset] == (kSlotValid | kSlotTip | kSlotInRange | kSlotUntouch));
    CHECK(cancelled.report[1][offset] == kSlotValid);
  }
  CHECK(touchFrame(2).count == 0);
  // Report 5 joins the queue; the next matrix frame consumes it (tip down).
  const auto force = pressurePacket(564);
  expectQuiet(model.pressure(11, pressureReport, force.data(), force.size()));
  expectPen(model.panelFrame(12, frame.data(), frame.size(), payloadBytes, {15, 96}), {15, 96},
            {kTip | kInRange, 0, 564, 0, 0});
  // Report 2 publishes immediately with the still-fresh pressure. The lower
  // usage is the first barrel (the digitizer BarrelSwitch), the upper one rides
  // the Button-page bit.
  const auto barrelDown = buttonsPacket(kBarrelLowerUsage), barrelUp = buttonsPacket(kBarrelUpperUsage);
  expectPen(model.buttons(13, buttonsReport, barrelDown.data(), barrelDown.size()), {15, 96},
            {kTip | kBarrel | kInRange, 0, 564, 0, 0});
  expectPen(model.buttons(14, buttonsReport, barrelUp.data(), barrelUp.size()), {15, 96},
            {kTip | kInRange, 1, 564, 0, 0});
  // Touches stay blocked while the pen is in range; the range ends when the
  // coordinates go stale, and the release zeroes tip, barrels and pressure.
  CHECK(touchFrame(2).count == 0 && touchFrame(0).count == 0 && touchFrame(2).count == 0);
  expectPen(model.poll(55), {15, 96}, {});
  CHECK(touchFrame(2).count == 0 && touchFrame(1).count == 0);
  CHECK(touchFrame(0).count == 0 && touchFrame(1).count == 1 && touch.downs == 3);
  CHECK(touchFrame(0).count == 1 && touch.ups == 1 && nativeIdle(touch));
  // A second session re-cancels whatever touched in between.
  expectPen(model.panelFrame(56, frame.data(), frame.size(), payloadBytes, {16, 97}), {16, 97},
            {kInRange, 0, 0, 0, 0}, true);
  // Barrels arriving out of range ride the next matrix frame instead.
  PenFusion other(40);
  const auto held = buttonsPacket(kBarrelLowerUsage);
  expectQuiet(other.buttons(1, buttonsReport, held.data(), held.size()));
  expectPen(other.panelFrame(2, frame.data(), frame.size(), payloadBytes, {5, 5}), {5, 5},
            {kBarrel | kInRange, 0, 0, 0, 0}, true);
  // The pressure queue is bounded: the oldest report is dropped, one consumed per frame.
  PenFusion queue(100);
  for (int32_t v = 1; v <= 11; ++v) {
    const auto packet = pressurePacket(v);
    expectQuiet(queue.pressure(uint64_t(v), pressureReport, packet.data(), packet.size()));
  }
  expectPen(queue.panelFrame(12, frame.data(), frame.size(), payloadBytes, {1, 1}), {1, 1},
            {kTip | kInRange, 0, 2, 0, 0}, true);
  expectPen(queue.panelFrame(13, frame.data(), frame.size(), payloadBytes, {1, 1}), {1, 1},
            {kTip | kInRange, 0, 3, 0, 0});
  const auto tooBig = pressurePacket(kPressureMax + 1);
  expectQuiet(queue.pressure(14, pressureReport, tooBig.data(), tooBig.size()));
  expectPen(queue.panelFrame(15, frame.data(), frame.size(), payloadBytes, {1, 1}), {1, 1},
            {kTip | kInRange, 0, 4, 0, 0});
}

static void testExpiry()
{
  const auto frame = stylusFrame();
  const auto panel = [&](PenFusion &m, uint64_t now) {
    return m.panelFrame(now, frame.data(), frame.size(), payloadBytes, {0, 0});
  };
  const auto force = [&](PenFusion &m, uint64_t now, int32_t v) {
    const auto packet = pressurePacket(v);
    return m.pressure(now, pressureReport, packet.data(), packet.size());
  };
  constexpr PanelPoint rotated{3199, 0};
  constexpr PenAxes tipDown{kTip | kInRange, 0, 564, 0, 0};
  constexpr PenAxes hover{kInRange, 0, 0, 0, 0};
  // The BLE sample arrives first and starts nothing until a matrix frame consumes it.
  PenFusion model(20, 90);
  expectQuiet(force(model, 7, 564));
  expectPen(panel(model, 8), rotated, tipDown, true);
  expectPen(panel(model, 26), rotated, tipDown);   // the pressure's own receipt time keeps it fresh
  expectQuiet(force(model, 25, 564));   // older than the last call: ignored
  {
    const auto malformed = pressurePacket(564);
    expectQuiet(model.pressure(26, pressureReport, malformed.data(), malformed.size() - 1));
  }
  expectPen(model.poll(27), rotated, hover);   // the force's freshness cap releases the tip
  expectPen(panel(model, 28), rotated, hover);
  // Still in range: every touch snapshot stays blocked.
  CHECK(!model.forwardTouches(1) && !model.forwardTouches(0) && !model.forwardTouches(1));
  // Point staleness ends the range even while BLE keeps arriving.
  expectQuiet(force(model, 29, 564));
  expectPen(panel(model, 30), rotated, tipDown);
  expectPen(model.poll(50), rotated, {});   // 30 + 20: the coordinates expire
  CHECK(!model.forwardTouches(1) && !model.forwardTouches(0) && model.forwardTouches(1));
  expectPen(panel(model, 51), rotated, hover, true);   // re-entry on the next valid frame
  // A late packet pairs with the next frame only, and a truncated frame is skipped.
  {
    const auto late = pressurePacket(564);
    expectQuiet(model.pressure(52, pressureReport, late.data(), late.size()));
  }
  {
    const std::vector<uint8_t> truncated(frame.data(), frame.data() + ptrdiff_t(frame.size() - 1));
    expectQuiet(model.panelFrame(53, truncated.data(), truncated.size(), payloadBytes - 1, {9, 9}));
  }
  expectPen(panel(model, 54), rotated, tipDown);
  // Disconnect releases and clears everything; a later valid frame re-enters.
  expectPen(model.disconnect(60), rotated, {});
  expectQuiet(model.disconnect(61));
  expectQuiet(model.poll(70));
  expectPen(panel(model, 90), rotated, hover, true);
  {
    const auto stale = pressurePacket(564);
    expectQuiet(model.pressure(91, pressureReport, stale.data(), stale.size()));
  }
  expectPen(panel(model, 92), rotated, tipDown);

  // Elapsed arithmetic must work through the largest monotonic timestamp.
  PenFusion edge(1);
  constexpr uint64_t last = std::numeric_limits<uint64_t>::max();
  expectPen(panel(edge, last - 1), {}, hover, true);
  {
    const auto packet = pressurePacket(564);
    expectQuiet(edge.pressure(last - 1, pressureReport, packet.data(), packet.size()));
  }
  expectPen(edge.poll(last), {}, {});
  expectQuiet(edge.poll(0));
}

static void testStylusFrame()
{
  StylusFrameInfo info;
  const PacketBytes good = stylusPacket(2, 770, 1234, 1, 4, 4, 0x21);
  CHECK(parseStylusFrame(good.data(), good.size(), info));
  CHECK(info.valid());
  CHECK(info.quarter == 2 && info.frameNo == 770 && info.rawPressure == 1234);
  CHECK(info.scanMode == 4 && info.rateMode == 4 && kStylusRateHz[4] == 60 && info.rawDistance == 1);
  CHECK(info.frequencyRequest == 0x21);   // bounded: <= 63 with low nibble <= 3
  CHECK(!parseStylusFrame(good.data(), good.size() - 1, info) && info.reject == StylusReject::length);
  std::vector<uint8_t> shortPacket(good.begin(), good.end() - 1);
  CHECK(!parseStylusFrame(shortPacket.data(), shortPacket.size(), info) && info.reject == StylusReject::length);
  CHECK(!parseStylusFrame(nullptr, payloadBytes, info) && info.reject == StylusReject::length);
  {
    auto bad = good;
    bad[56] = 17;   // type 17 is explicitly not converted
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::type);
    bad[56] = 28;
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::type);
  }
  for (const unsigned offset : {48u, 49u, 71u, 72u, 73u, 74u}) {
    auto bad = good;
    bad[offset] = uint8_t(bad[offset] ^ 4);
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::geometry);
  }
  for (const uint8_t quarter : {0u, 5u, 200u}) {
    auto bad = stylusPacket(quarter);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::quarter);
  }
  {
    auto bad = stylusPacket();
    writeLe(bad.data() + 76, kStylusQuarterBytes - 1, 2);   // a short quarter cannot fill the hand matrix
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::quarter);
  }
  for (const size_t offset : {4u, 12u, 16u, 200u, 3000u, 4500u}) {   // corrupt inside the outer region
    auto bad = good;
    bad[offset] ^= 0x80;
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::outerChecksum);
  }
  {
    auto bad = good;
    bad[0] ^= 0x80;   // the framing byte sits outside both checksums
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::marker);
  }
  {
    auto bad = good;
    bad[3000] ^= 0x40;   // the outer accepts the new sum, the stale trailer does not
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::trailerChecksum);
    bad = good;
    writeLe(bad.data() + kStylusTrailerOffset + 8, (kStylusTrailerOffset - 20) / 4 + 1, 4);   // one word over
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::trailerChecksum);
    bad = good;
    writeLe(bad.data() + kStylusTrailerOffset + 8, (kStylusTrailerOffset - 20) / 4 - 1, 4);   // one word short
    putChecksum(bad.data(), 0, payloadBytes);
    CHECK(!parseStylusFrame(bad.data(), bad.size(), info) && info.reject == StylusReject::trailerChecksum);
  }
}

int main()
{
  testDescriptor();
  testPenReports();
  testRotation();
  testBle();
  testStylusFrame();
  testHandoff();
  testExpiry();
  std::printf("stylus_hid_host: %u passed, %u failed\n", checks - failures, failures);
  return failures ? 1 : 0;
}
