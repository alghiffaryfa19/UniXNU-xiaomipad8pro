// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopModes.h"
#include "../GopDpHead.h"
#include "../GopFrameInfo.h"
#include "../GopCompose.h"
#include "../GopLayerRoles.h"
#include "../GopSwapInfo.h"
#include "../../PianoDpu/DpuModes.h"
#include "../../PianoDp/DpFake.h"
#include "../../PianoDp/DpStream.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

// Fixed-capacity fake objects for one synchronous IOMFB start. The recorded properties are the
// ones the family needs to register the internal display. No macOS frameworks run in this test.
using IOReturn = int;
enum {
  kIOReturnSuccess,
  kIOReturnUnsupported,
  kIOReturnNotReady,
  kIOReturnAborted,
  kIOReturnOffline,
  kIOReturnNoResources,
  kIOReturnBadArgument
};
constexpr unsigned kColorID = gopmodes::kColorID, kTimingID = gopmodes::kTimingID;
enum {
  kElementID, kElementScore, kHardwareStarted, kDisplayWidth, kDisplayHeight, kIOServiceAsynchronous,
  kCurrentSwap, kSwapID, kSwapDropReasons, kSwapInfoTime, kSwapInfoA, kSwapInfoB, kNotifyMask, kNotifyLastTime,
  kNotifyAsyncReference, kTestOffsets
};
void logMessage(const char *, ...) {}
#define GOPLOG(...) logMessage(__VA_ARGS__)
#define IOLog(...) logMessage(__VA_ARGS__)
#define OSSafeReleaseNULL(p) ((p) = nullptr)
constexpr bool kOSBooleanTrue = true, kOSBooleanFalse = false;
unsigned slept, delayCalls;
void IOSleep(unsigned ms)
{
  slept += ms;
  ++delayCalls;
}
unsigned frameInfoArg, relbufInfoArg;
void PE_parse_boot_argn(const char *key, void *result, size_t size)
{
  const unsigned *value = nullptr;
  if (!strcmp(key, "native-gop-display-frame-info"))
    value = &frameInfoArg;
  if (!strcmp(key, "gop-relbufinfo"))
    value = &relbufInfoArg;
  if (value) {
    assert(size == sizeof(*value));
    std::memcpy(result, value, size);
  }
}
#define NATIVE_GOP_IOMFB_ABI 2
bool cursorPlaneAvailable = true;
bool cursorPlaneEnabled() { return cursorPlaneAvailable; }
struct {
  unsigned verified, fallback, firmware, retries, failed;
} gInitialMode;
uint64_t gRetriedPanel;
void registerInitialModeSysctl() {}
void countInitial(unsigned &count) { ++count; }
template <class T> T &at(void *, unsigned offset)
{
  static T values[kTestOffsets];
  return values[offset];
}
struct IOService {
  unsigned rematches = 0;
  uint64_t getRegistryEntryID() const { return reinterpret_cast<uintptr_t>(this); }
  void registerService(unsigned) { ++rematches; }
};
struct OSObject {};
struct OSDictionary : OSObject {
  uint64_t maxLayers = 0;
  unsigned maxLayersBits = 0;
  static OSDictionary *withCapacity(unsigned)
  {
    static OSDictionary object;
    object = {};
    return &object;
  }
  template <class T> bool setObject(const char *, T) { return true; }
};
struct OSArray : OSObject {
  unsigned count = 0;
  static OSArray *withCapacity(unsigned)
  {
    static OSArray arrays[3];
    static unsigned next;
    auto &array = arrays[next++ % 3];
    array.count = 0;
    return &array;
  }
  bool setObject(OSObject *)
  {
    ++count;
    return true;
  }
  unsigned getCount() const { return count; }
};
OSDictionary *point(unsigned, unsigned) { return OSDictionary::withCapacity(2); }
bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32)
{
  if (!strcmp(key, "MaxNumLayers")) {
    dictionary->maxLayers = value;
    dictionary->maxLayersBits = bits;
  }
  return true;
}
template <class... Args> bool appendString(Args...) { return true; }
template <class... Args> bool appendDictionary(Args...) { return true; }
template <class... Args> OSObject *ioavColorWithCapabilities(Args...)
{
  static OSObject color;
  return &color;
}
struct Element {
  unsigned width, height, hz;
};
std::vector<Element> elements;
bool appendTiming(OSArray *array, OSArray *, unsigned, unsigned width, unsigned height, unsigned hz,
                  const pianodpu::Mode *, const pianodp::DpExternalTiming *)
{
  elements.push_back({width, height, hz});
  return array->setObject(nullptr);
}
enum { vblFired, vblankIrqFired, jobDoneAction, plugFired, gPowerStates };
bool rejectJobDone;
struct Event {
  static Event *source()
  {
    static Event ev;
    return &ev;
  }
  static Event *timerEventSource(void *, int) { return source(); }
  static Event *interruptEventSource(void *, int action)
  {
    return action == jobDoneAction && rejectJobDone ? nullptr : source();
  }
  static Event *commandGate(void *) { return source(); }
  void enable() {}
  void retain() {}
  int addEventSource(Event *) { return kIOReturnSuccess; }
  bool inGate = false;
  template <class Action> IOReturn runAction(Action action, OSObject *owner)
  {
    assert(!inGate);
    inGate = true;
    const auto result = action(owner, nullptr, nullptr, nullptr, nullptr);
    inGate = false;
    return result;
  }
  void setTimeoutMS(unsigned) {}
  void PMRegisterDevice(void *, void *) {}
};
using IOTimerEventSource = Event;
using IOInterruptEventSource = Event;
using IOCommandGate = Event;
namespace IOMFB
{
struct RefreshTimingAttributes;
}
bool iomfbSetDisplayRefreshProperties(void *) { return true; }
struct IOMFBSwapIORequest {};
struct IOMFBNotifyRequest {};
struct SwapInfoBlob {};
using IOMFB_NotificationType = unsigned;
using io_user_reference_t = uint64_t;
constexpr unsigned kIOUserNotifyOptionCanDrop = 1;
constexpr uint64_t kReleaseTime = 1000;
uint64_t mach_absolute_time() { return kReleaseTime; }
struct IOMobileFramebufferLegacy : OSObject {
  alignas(8) uint8_t familyState[9120] = {};
  bool finfo_support_io_shared_queue() { return true; }
  unsigned clientCloses = 0;
  IOReturn last_client_close() { ++clientCloses; return kIOReturnAborted; }
};
struct NativeGopDisplay : IOMobileFramebufferLegacy {
  bool fExternal = false, fPhysical = false, fPairRequested = false, fBuiltin = true, fDynamicRefresh = false,
       fHardwareAttached = false;
  bool fRefreshContract = true, fFlipMode = true, fDirectEnabled = false, fScalerEnabled = true, fFirmwareMode = false;
  bool fModeGateAttached = false, fDpuPanel = false, fPlugged = false, fDpuNightShift = false;
  bool fRelbufInfo = false;
  bool hardwarePair() const { return fDynamicRefresh && !fBuiltin; }
  unsigned fWidthMM = 239, fHeightMM = 163, fRefreshHz = 120, fDpuModeHz = 120, fFrameInfoMode = 0, fVblankArg = 1,
           fDefer = gopcompose::kDeferAlways, fFrameInfoSend = 1, fCursorMode = 1;
  int fFrameInfoPhaseUs = gopframeinfo::kPhaseDefaultUs;
  struct {
    unsigned long v_width = 3200, v_height = 2136;
  } fVideo;
  pianodpd::Head fDpMode{};
  pianodp::FakeConfig fFake{};
  const char *fModeIDKey = "DPTimingModeId";
  unsigned fModeIDs[1] = {kTimingID};
  Event *fVBL = nullptr, *fVblankIrq = nullptr, *fModeGate = nullptr, *fModeWorkLoop = nullptr, *fJobDone = nullptr,
        *fPlugTimer = nullptr;
  Event *getWorkLoop() { return Event::source(); }
  Event *getPlatform() { return Event::source(); }
  IOService *getProvider() { return nullptr; }
  void PMinit() {}
  void registerPowerDriver(void *, int, int) {}
  void hotPlug_notify(unsigned plugged) { connected = plugged; }
  void stop_hardware_gated() {}
  IOReturn last_client_close();
  gopcompose::Pipeline fPipe;
  uint64_t fDirectClosedThrough = 0;
  unsigned pauses = 0, resumes = 0;
  bool canRetire = true;
  bool pausePresentation()
  {
    assert(getWorkLoop()->inGate && fDirectClosedThrough == fPipe.serial && !clientCloses);
    ++pauses;
    return canRetire;
  }
  void resumePresentation() { assert(getWorkLoop()->inGate && pauses); ++resumes; }
  void releaseStartupOwners() { ++cleanups; }
  void releaseDisplayResources() { ++cleanups; }
  bool prepareRefreshPair() { return true; }
  void get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *, bool) {}
  void nightShiftCall(const char *) {}
  bool setProperty(const char *key, OSArray *array)
  {
    if (!strcmp(key, "TimingElements"))
      timingCount = array->getCount();
    return true;
  }
  bool setProperty(const char *key, OSDictionary *dictionary)
  {
    if (!strcmp(key, "IOMFBNumLayers")) {
      assert(!connected && !registered);
      if (!acceptLayerProperty) return false;
      maxLayers = dictionary->maxLayers;
      maxLayersBits = dictionary->maxLayersBits;
      ++layerPublications;
    }
    return true;
  }
  bool setProperty(const char *key, bool value)
  {
    if (!strcmp(key, "IOMFBRGBSupportsCursorOnSCLregionKey")) {
      assert(!connected && !registered && fMaxLayers == 2 && maxLayers == 2 && value);
      if (!acceptCursorProperty) return false;
      sclCursor = value;
    } else if (!strcmp(key, "IOMFBYUVSupportKey")) {
      assert(!connected && !registered);
      yuvSupport = value;
      ++yuvSupportPublications;
    } else if (!strcmp(key, "IOMFBYUV420UnSupported")) {
      assert(!connected && !registered);
      yuv420Unsupported = value;
      ++yuv420Publications;
    } else if (!strcmp(key, "IOMFBYUVPackedUnSupported")) {
      assert(!connected && !registered);
      yuvPackedUnsupported = value;
      ++yuvPackedPublications;
    }
    return true;
  }
  template <class T> bool setProperty(const char *, T) { return true; }
  bool setProperty(const char *key, uint64_t value, unsigned)
  {
    if (!strcmp(key, "DisplayWidth"))
      width = value;
    if (!strcmp(key, "DisplayHeight"))
      height = value;
    if (!strcmp(key, "DPTimingModeId"))
      timing = value;
    if (!strcmp(key, "SupportRelbufInfoCb")) {
      assert(!connected && !registered && value == 1);
      if (!acceptRelbufProperty)
        return false;
      relbufProperty = true;
    }
    return true;
  }
  int setPianoDpuMode(unsigned, unsigned &verified, pianodpu::modes::ModeCall *call)
  {
    ++calls;
    if (call) ++hardwarePreflights;
    if (notReady) {
      --notReady;
      return kIOReturnNotReady;
    }
    verified = reportedHz;
    return status;
  }
  bool startOnce(IOService *)
  {
    if (!start_hardware()) return false;
    registeredFrameInfoMode = fFrameInfoMode;
    return registered = true;
  }
  bool start(IOService *);
  bool start_hardware();
  bool createDisplayAttributes();
  bool publishLayerLimit(unsigned);
  IOReturn publishInitialMode();
  IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned);
  IOReturn supported_frame_info(unsigned, unsigned *, char (*)[64], unsigned *);
  bool finfo_support_io_shared_queue();
  IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool);
  IOReturn notify_swap_done_gated(unsigned, SwapInfoBlob *, unsigned *, unsigned);
  IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *);
  void completeDisplaySwap_gated(IOMFBSwapIORequest *);
  void flushSwapInfo_gated();
  void swap_complete_gated()
  {
    auto *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    completed = notify_swap_done_gated(at<uint32_t>(swap, kSwapID), nullptr, nullptr, 0);
  }
  bool presentationOnline() const { return online; }
  struct SwapInfo {
    uint32_t swapID;
    uint64_t words[5];
  };
  gopswapinfo::Ring<SwapInfo, 6> fSwapInfo;
  gopframeinfo::Pending fFrameInfoPending;
  gopframeinfo::Stats fFrameInfoStats;
  IOMFBSwapIORequest *fRelbufInfoSwap = nullptr;
  IOReturn completed = kIOReturnNotReady;
  bool online = true;
  int status = kIOReturnUnsupported;
  unsigned reportedHz = 0, notReady = 0, calls = 0, cleanups = 0, width = 0, height = 0, timing = 0, timingCount = 0;
  unsigned hardwarePreflights = 0;
  unsigned registeredFrameInfoMode = 0;
  bool registered = false, connected = false;
  bool relbufProperty = false, acceptRelbufProperty = true;
  bool acceptLayerProperty = true, acceptCursorProperty = true, sclCursor = false;
  bool yuvSupport = true, yuv420Unsupported = false, yuvPackedUnsupported = false;
  unsigned yuvSupportPublications = 0, yuv420Publications = 0, yuvPackedPublications = 0;
  uint64_t maxLayers = 0;
  unsigned maxLayersBits = 0, layerPublications = 0, fMaxLayers = 1;
};

struct {
  uint64_t held, flushed, dropped, dispatched;
} gSwapInfoStats;
std::vector<uint64_t> relbufPacket, frameInfoPacket;
unsigned relbufCalls;
IOMFBNotifyRequest subscriber;
IOReturn iomfbRelbufInfoDispatch(NativeGopDisplay *, unsigned id, uint64_t first, uint64_t second)
{
  ++relbufCalls;
  relbufPacket = {id, first, second};
  return kIOReturnNoResources;  // the family can drop this async message
}
IOReturn userClientSendAsyncResult(io_user_reference_t *, IOReturn result, io_user_reference_t *args, unsigned count, unsigned options)
{
  assert(result == kIOReturnSuccess && options == kIOUserNotifyOptionCanDrop);
  frameInfoPacket.assign(args, args + count);
  return kIOReturnSuccess;
}
void iomfbSwapInfoDispatch(NativeGopDisplay *display, void *blob)
{
  assert(display->do_swap_info_notify_gated(&subscriber, static_cast<SwapInfoBlob *>(blob)) == kIOReturnSuccess);
}

void testFrameInfoNotifications()
{
  NativeGopDisplay d;
  d.fFrameInfoMode = gopframeinfo::kContinuous;
  IOMFBSwapIORequest request;
  at<IOMFBSwapIORequest *>(&d, kCurrentSwap) = &request;
  at<uint32_t>(&request, kSwapID) = 7;
  at<uint64_t>(&request, kSwapInfoA) = 0x123456789ull;
  unsigned count, flags;
  char key[64];
  assert(d.finfo_support_io_shared_queue());
  assert(d.supported_frame_info(2, &count, &key, &flags) == kIOReturnBadArgument && count == 2);
  assert(d.set_notify_tag_mask_gated(3, &subscriber, 7) == kIOReturnBadArgument);
  assert(d.set_notify_tag_mask_gated(3, &subscriber, 3) == kIOReturnSuccess);
  assert(d.set_frame_info_notification_state_gated(&subscriber, false) == kIOReturnSuccess);
  assert(at<uint32_t>(&subscriber, kNotifyMask) == 3);
  d.fFrameInfoPending = {7, 100, 120};
  d.completeDisplaySwap_gated(&request);
  assert(d.completed == kIOReturnSuccess && relbufCalls == 0);
  assert((relbufPacket.empty() && frameInfoPacket == std::vector<uint64_t>{0x80000003, 7, 100, 0, 0, 0}));

  d.fRelbufInfo = true;
  assert(!d.finfo_support_io_shared_queue());
  assert(d.supported_frame_info(2, &count, &key, &flags) == kIOReturnSuccess && count == 3 && !flags);
  assert(!std::strcmp(key, "Requested_presentation"));
  assert(d.set_notify_tag_mask_gated(3, &subscriber, 7) == kIOReturnSuccess);
  assert(d.set_frame_info_notification_state_gated(&subscriber, true) == kIOReturnSuccess);
  assert(at<uint32_t>(&subscriber, kNotifyMask) == 7 && at<uint64_t>(&subscriber, kNotifyLastTime) == 0);
  d.fFrameInfoPending = {7, 200, 220};
  d.completeDisplaySwap_gated(&request);
  assert((d.completed == kIOReturnSuccess && relbufCalls == 1 && relbufPacket == std::vector<uint64_t>{7, 220, 220}));
  assert((frameInfoPacket == std::vector<uint64_t>{0x80000007, 7, 200, 0, 0, 0, 0x23456789, 1}));
  assert(d.notify_swap_done_gated(7, nullptr, nullptr, 0) == kIOReturnNotReady);
  assert(relbufCalls == 1);
  at<uint32_t>(&request, kSwapID) = 8;
  frameInfoPacket.clear();
  d.completeDisplaySwap_gated(&request);  // an immediate retirement with no matching hardware latch
  assert((d.completed == kIOReturnNotReady && relbufCalls == 2 && relbufPacket == std::vector<uint64_t>{8, kReleaseTime, kReleaseTime}));
  assert(frameInfoPacket.empty());
  at<uint32_t>(&request, kSwapID) = 9;
  d.fFrameInfoPending = {9, 0, 320};  // type-3 send switch off
  d.completeDisplaySwap_gated(&request);
  assert((d.completed == kIOReturnNotReady && relbufCalls == 3 && relbufPacket == std::vector<uint64_t>{9, 320, 320}));
  assert(frameInfoPacket.empty());
  at<uint32_t>(&request, kSwapID) = 10;
  d.fFrameInfoPending = {10, 300, 320};
  at<uint32_t>(&request, kSwapDropReasons) = 1;
  d.completeDisplaySwap_gated(&request);
  assert(d.completed == kIOReturnUnsupported && relbufCalls == 3);
  at<uint32_t>(&request, kSwapDropReasons) = 0;
  d.fFrameInfoPending = {0, 300, 320};
  at<uint32_t>(&request, kSwapID) = 0;
  d.completeDisplaySwap_gated(&request);
  assert(d.completed == kIOReturnSuccess && relbufCalls == 3);
  assert(d.set_frame_info_notification_state_gated(&subscriber, false) == kIOReturnSuccess);
  assert(at<uint32_t>(&subscriber, kNotifyMask) == 0 && at<uint64_t>(&subscriber, kNotifyLastTime) == 0);
}

void testCursorLayerPolicy()
{
  using namespace gopcompose;
  rejectJobDone = false;
  IOService nub;
  NativeGopDisplay panel;
  panel.status = kIOReturnSuccess;
  panel.reportedHz = 120;
  assert(panel.start(&nub) && panel.registered);
  // The built-in flip path with the DMA4 cursor publishes two layers (QuartzCore 27.3 reads MaxNumLayers only as > 1: the
  // supports-detaching bit the cursor swap layer needs), a 32-bit number, once, before registration, then the SCL boolean.
  assert(panel.maxLayers == 2 && panel.maxLayersBits == 32 && panel.fMaxLayers == 2 && panel.layerPublications == 1);
  assert(panel.sclCursor && "the built-in flip path advertises the SCL cursor before registration");
  // Detaching is limited to the formats the role compositor can present. QuartzCore 27.3 reads these booleans in
  // update_display_limits: YUV support off and both unsupported flags on keep 420v/packed video in CA's composed base.
  assert(!panel.yuvSupport && panel.yuv420Unsupported && panel.yuvPackedUnsupported);
  assert(panel.yuvSupportPublications == 1 && panel.yuv420Publications == 1 && panel.yuvPackedPublications == 1);

  // Swap 1952 of 20261117-flash2242 under the two-layer contract: slot 0 cleared, the fullscreen '&BGA' desktop on slot 1,
  // '420v' video on slot 2. Without role mapping (the old fixed slots) layer 0 is off and the panel black; with it the
  // desktop stays layer 0 and the cursor slot stays empty.
  uint32_t desktop = 0xff224466, newDesktop = 0xff336699;
  int video = 0, glyph = 0, newGlyph = 0;
  const SwapLayers blackout{.mask = 0x7, .surface = {nullptr, &desktop, &video}, .dirty = {}};
  const SwapLayers composedVideo{.mask = 0x1, .surface = {&newDesktop}, .dirty = {}};
  const SlotKind blackoutKinds[kLayers] = {SlotKind::none,
                                           slotKind(1, kFormatBGRALossless, 3200, 2136, 3200, 2136),
                                           slotKind(2, '420v', 3200, 2136, 3200, 2136), SlotKind::none};
  assert(blackoutKinds[1] == SlotKind::base && blackoutKinds[2] == SlotKind::other);
  LayerChange change;
  for (bool mapped : {false, true}) {
    uint32_t previous = 0xff010203;
    Pipeline pipe;
    pipe.layers.surface[0] = &previous;
    LayerRoles roles;
    roles.kind[0] = SlotKind::base;
    const SwapLayers in = mapped ? roles.resolve(blackout, blackoutKinds) : blackout;
    const auto job = pipe.swapJob(in, true, 1, true, &change);
    assert(job.kind == Job::kFull);
    if (mapped)
      assert(change.base && !change.baseOff && job.base == &desktop && !job.overlay && pipe.layers.surface[2] == &video &&
             roles.baseSlot == 1 && !in.dirty.known);
    else
      assert(change.baseOff && !job.base && job.overlay == &desktop);
    const RowSource base{static_cast<const uint8_t *>(job.base), 4, 1, 1, kFormatBGRA};
    const RowSource overlay{static_cast<const uint8_t *>(job.overlay), 4, 1, 1, kFormatBGRALossless};
    const Overlay rectangle{.visible = job.overlay != nullptr, .glyph = {0, 0, 1, 1}};
    uint32_t pixel = 0, scratch[2] = {};
    composeRow(&pixel, scratch, 0, 0, 1, &base, &overlay, rectangle, overlayOnPanel(rectangle, 1, 1), {});
    assert(pixel == (mapped ? desktop : kBlack));
    if (!mapped) continue;
    // The desktop's next frame on slot 1, then the cursor back once slot 0 holds the desktop again.
    const SlotKind deskKinds[kLayers] = {SlotKind::none, SlotKind::base};
    auto next = pipe.swapJob(roles.resolve({.mask = 0x2, .surface = {nullptr, &newDesktop}, .dirty = {}}, deskKinds), true, 1, true, &change);
    assert(change.base && next.base == &newDesktop && !next.overlay && roles.baseSlot == 1);
    // A swap touching only the video slot changes nothing of layers 0 and 1.
    const SlotKind none[kLayers] = {};
    next = pipe.swapJob(roles.resolve({.mask = 0x4, .surface = {}, .dirty = {}}, none), true, 1, true, &change);
    assert(!change.base && !change.baseOff && !change.overlay && pipe.layers.surface[0] == &newDesktop);
    const SlotKind back[kLayers] = {SlotKind::base, SlotKind::cursor};
    next = pipe.swapJob(roles.resolve({.mask = 0x3, .surface = {&desktop, &glyph}, .x1 = 5, .y1 = 6, .dirty = {}}, back), true, 1,
                        true, &change);
    assert(change.base && change.overlay && next.base == &desktop && next.overlay == &glyph && next.x1 == 5 && roles.baseSlot == 0);
    // Slot 1 drops the stale desktop identity: the cursor role follows the new glyph, the desktop stays.
    assert(roles.kind[1] == SlotKind::cursor);
    // Clearing slot 0 while the only other surface is the cursor: layer 0 off, as with one layer.
    next = pipe.swapJob(roles.resolve({.mask = 0x1, .surface = {}, .dirty = {}}, none), true, 1, true, &change);
    assert(change.baseOff && !next.base && next.overlay == &glyph);
  }
  // The one-layer contract's own composed frame still replaces the desktop in place.
  {
    Pipeline pipe;
    pipe.layers.surface[0] = &desktop;
    const auto job = pipe.swapJob(composedVideo, true, 1, true, &change);
    assert(change.base && !change.baseOff && job.base == &newDesktop && !job.overlay && !change.other);
  }
  // Ordinary traffic is unchanged by the mapping: frames on slot 0, the cursor on slot 1, dirty regions kept.
  {
    LayerRoles roles;
    const SlotKind k[kLayers] = {SlotKind::base, SlotKind::cursor};
    SwapLayers frame{.mask = 0x3, .surface = {&desktop, &glyph}, .x1 = -3, .y1 = 4, .dirty = {}};
    frame.dirty.known = true;
    frame.dirty.rect = {1, 2, 3, 4};
    const auto out = roles.resolve(frame, k);
    assert((out.mask & 3) == 0x3 && out.surface[0] == &desktop && out.surface[1] == &glyph && out.x1 == -3 && out.y1 == 4 &&
           out.dirty.known && out.dirty.rect.x == 1 && out.dirty.rect.h == 4 && roles.baseSlot == 0);
    const SlotKind cursorOnly[kLayers] = {SlotKind::none, SlotKind::cursor};
    for (int i = 0; i < 100; ++i) {
      const auto move = roles.resolve({.mask = 0x2, .surface = {nullptr, &glyph}, .x1 = i, .y1 = -i, .dirty = {}}, cursorOnly);
      assert((move.mask & 3) == 0x2 && move.surface[1] == &glyph && move.x1 == i && move.y1 == -i);
    }
    const auto hide = roles.resolve({.mask = 0x2, .surface = {}, .dirty = {}}, cursorOnly);
    assert((hide.mask & 3) == 0x2 && !hide.surface[1]);
    // A small BGRA surface is the cursor in any slot; a panel-sized RGB one is a desktop; other formats are neither.
    assert(slotKind(1, kFormatBGRA, 128, 128, 3200, 2136) == SlotKind::cursor);
    assert(slotKind(1, kFormatBGRA, 3200, 2136, 3200, 2136) == SlotKind::base);
    assert(slotKind(3, kFormatBGRA, 64, 64, 3200, 2136) == SlotKind::cursor);
    assert(slotKind(0, '420v', 64, 64, 3200, 2136) == SlotKind::other);
  }

  Pipeline pipe;
  pipe.layers.surface[0] = &desktop;
  PanelState flipped{.flipped = true, .cursor = {}, .sinceFull = {}};
  for (auto swap : {SwapLayers{.mask = 0x2, .surface = {nullptr, &glyph}, .dirty = {}},
                    SwapLayers{.mask = 0x2, .surface = {nullptr, &glyph}, .x1 = -3, .y1 = 4, .dirty = {}},
                    SwapLayers{.mask = 0x2, .dirty = {}}}) {
    const auto job = pipe.swapJob(swap, true, 1, true, &change);
    assert(job.kind == Job::kCursor && !change.base && !change.baseOff && !change.released[0]);
    assert(job.base == &desktop && job.overlay == swap.surface[1]);
    if (job.overlay) assert(job.x1 == swap.x1 && job.y1 == swap.y1);
    assert(cursorWork(panel.sclCursor, flipped, job, change.overlay) == CursorWork::update);
  }
  const SwapLayers combined{.mask = 0x3, .surface = {&newDesktop, &newGlyph}, .dirty = {}};
  const auto job = pipe.swapJob(combined, true, 1, true, &change);
  assert(change.base && change.overlay && job.base == &newDesktop && job.overlay == &newGlyph);
  assert(cursorWork(panel.sclCursor, flipped, job, change.overlay) == CursorWork::frame);
  const auto next = pipe.swapJob(composedVideo, true, 1, true, &change);
  assert(change.base && !change.overlay && next.base == &newDesktop && next.overlay == &newGlyph);

  for (unsigned i = 0; i < 6; ++i) {
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    d.fExternal = i == 0 || i == 1;
    d.fPhysical = i == 1;
    d.fCursorMode = i == 2 ? 0 : 1;
    cursorPlaneAvailable = i != 3;
    rejectJobDone = i == 4;
    d.acceptCursorProperty = i != 5;
    assert(d.start(&nub) && d.registered);
    // Off the built-in DMA4 flip path one composed layer, a 32-bit 1 (republished when flip mode is lost in start_hardware).
    // A refused SCL boolean keeps the two-layer contract: cursor swaps came without it on 2026-11-14.
    if (i == 5) {
      assert(!d.sclCursor && d.maxLayers == 2 && d.fMaxLayers == 2 && d.layerPublications == 1);
    } else {
      assert(!d.sclCursor && d.maxLayers == 1 && d.fMaxLayers == 1 && d.maxLayersBits == 32);
      assert(d.layerPublications == (i == 4 ? 2u : 1u));
    }
  }
  rejectJobDone = false;
  cursorPlaneAvailable = true;
  NativeGopDisplay refusedCount;
  refusedCount.acceptLayerProperty = false;
  assert(!refusedCount.start(&nub) && !refusedCount.registered && !refusedCount.sclCursor);
}

int main()
{
  for (unsigned i = 0; i < 6; ++i) {
    IOService nub;
    NativeGopDisplay d;
    elements.clear();
    slept = 0;
    if (i == 1) {
      d.status = kIOReturnSuccess;
      d.reportedHz = 60;
    }
    if (i == 2) {
      d.status = kIOReturnSuccess;
      d.reportedHz = 120;
      d.notReady = 2;
    }
    if (i == 3)
      d.notReady = 80;
    if (i == 4) {
      d.status = kIOReturnAborted;
      d.reportedHz = 120;
    }
    if (i == 5)
      d.status = kIOReturnSuccess; // malformed DPU reply with no rate
    assert(d.start(&nub));
    const unsigned hz = i == 2 || i == 4 ? 120 : 60;
    assert(d.registered && d.connected && d.width == 3200 && d.height == 2136);
    assert(d.timing == kTimingID && d.timingCount == 1 && elements.size() == 1);
    assert(elements.front().width == 3200 && elements.front().height == 2136 && elements.front().hz == hz);
    assert(d.fRefreshHz == hz && d.fFirmwareMode == (i == 0 || i == 3 || i == 5));
    if (d.fFirmwareMode)
      assert(!d.fFlipMode && !d.fVblankArg && !d.fRefreshContract);
    assert(d.calls == (i == 2 ? 3u : i == 3 ? 80u : 1u) && !nub.rematches);
  }
  for (bool recover : {false, true}) {
    IOService nub;
    NativeGopDisplay first, second;
    gRetriedPanel = 0;
    first.status = kIOReturnOffline;
    slept = 0;
    assert(!first.start(&nub) && !first.connected && first.cleanups == 2);
    assert(nub.rematches == 1 && gRetriedPanel == nub.getRegistryEntryID() && slept == 250);
    second.status = recover ? kIOReturnUnsupported : kIOReturnOffline;
    assert(second.start(&nub) == recover && second.connected == recover && second.registered == recover);
    assert(nub.rematches == 1 && (gRetriedPanel == 0) == recover && slept == 250);
  }
  assert(gInitialMode.firmware == 4 && gInitialMode.fallback == 2 && gInitialMode.verified == 1);
  assert(gInitialMode.retries == 2 && gInitialMode.failed == 1);
  for (bool earlyContract : {false, true}) {
    for (unsigned verifiedHz : {60u, 120u}) {
      IOService nub;
      NativeGopDisplay d;
      d.fRefreshContract = earlyContract;
      d.fRefreshHz = earlyContract ? 120 : 60;
      d.status = kIOReturnSuccess;
      d.reportedHz = verifiedHz;
      frameInfoArg = gopframeinfo::kContinuous;
      assert(d.start(&nub) && d.registered);
      assert(d.registeredFrameInfoMode == (verifiedHz == 120 ? frameInfoArg : gopframeinfo::kOff));
    }
  }
  for (unsigned i = 0; i < 9; ++i) {
    IOService nub;
    NativeGopDisplay d;
    d.status = kIOReturnSuccess;
    d.reportedHz = i == 3 ? 60 : 120;
    relbufInfoArg = i == 0 ? 0 : i == 2 ? 2 : 1;
    frameInfoArg = i == 4 ? gopframeinfo::kOff : gopframeinfo::kContinuous;
    d.fDirectEnabled = i == 5;
    d.acceptRelbufProperty = i != 6;
    d.fExternal = i == 7;
    rejectJobDone = i == 8;
    assert(d.start(&nub) && d.registered);
    assert(d.relbufProperty == (i == 1) && d.fRelbufInfo == d.relbufProperty);
  }
  for (bool builtin : {false, true}) {
    IOService nub;
    NativeGopDisplay d;
    elements.clear();
    d.fBuiltin = builtin;
    d.fPairRequested = true;
    d.fDirectEnabled = builtin;
    d.status = kIOReturnSuccess;
    d.reportedHz = 120;
    frameInfoArg = gopframeinfo::kContinuous;
    assert(d.start(&nub) && d.registered && d.connected);
    assert(d.hardwarePreflights == unsigned(!builtin));
    assert(d.fDynamicRefresh == builtin && d.timingCount == (builtin ? 2 : 1));
    assert(d.fRefreshHz == 120);
    assert(d.registeredFrameInfoMode == (builtin ? gopframeinfo::kContinuous : gopframeinfo::kOff));
    if (builtin) assert(elements.size() == 2 && elements.back().hz == 60);
  }
  testFrameInfoNotifications();
  for (bool enabled : {false, true}) {
    for (bool settled : {false, true}) {
      NativeGopDisplay d;
      d.fDirectEnabled = enabled;
      d.fHardwareAttached = true;
      d.fPipe.serial = 7;
      d.canRetire = settled;
      assert(d.last_client_close() == kIOReturnAborted && d.clientCloses == 1);
      assert(d.fDirectClosedThrough == (enabled ? 7u : 0u));
      assert(d.pauses == unsigned(enabled) && d.resumes == unsigned(enabled && settled));
    }
  }
  testCursorLayerPolicy();
  std::puts("NativeGopDisplay: 21 startup paths, release-buffer/selector 74 retirement, four display closes and cursor layer policy passed");
}
