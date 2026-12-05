// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "../GopModes.h"
#include "../GopDpHead.h"
#include "../GopFrameInfo.h"
#include "../GopCompose.h"
#include "../../PianoDpu/DpuModes.h"
#include "../../PianoDp/DpFake.h"
#include "../../PianoDp/DpStream.h"
#include <cassert>
#include <cstdio>
#include <cstring>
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
  kIOReturnNoResources
};
constexpr unsigned kColorID = gopmodes::kColorID, kTimingID = gopmodes::kTimingID;
enum { kElementID, kElementScore, kHardwareStarted, kDisplayWidth, kDisplayHeight, kIOServiceAsynchronous };
void logMessage(const char *, ...) {}
#define GOPLOG(...) logMessage(__VA_ARGS__)
#define OSSafeReleaseNULL(p) ((p) = nullptr)
constexpr bool kOSBooleanTrue = true, kOSBooleanFalse = false;
unsigned slept, delayCalls;
void IOSleep(unsigned ms)
{
  slept += ms;
  ++delayCalls;
}
unsigned frameInfoArg;
void PE_parse_boot_argn(const char *key, void *result, size_t size)
{
  if (!strcmp(key, "native-gop-display-frame-info")) {
    assert(size == sizeof(frameInfoArg));
    std::memcpy(result, &frameInfoArg, size);
  }
}
constexpr unsigned NATIVE_GOP_IOMFB_ABI = 2;
struct {
  unsigned verified, fallback, firmware, retries, failed;
} gInitialMode;
uint64_t gRetriedPanel;
void registerInitialModeSysctl() {}
void countInitial(unsigned &count) { ++count; }
template <class T> T &at(void *, unsigned)
{
  static T value;
  return value;
}
struct IOService {
  unsigned rematches = 0;
  uint64_t getRegistryEntryID() const { return reinterpret_cast<uintptr_t>(this); }
  void registerService(unsigned) { ++rematches; }
};
struct OSObject {};
struct OSDictionary : OSObject {
  static OSDictionary *withCapacity(unsigned)
  {
    static OSDictionary object;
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
template <class... Args> bool appendNumber(Args...) { return true; }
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
struct Event {
  static Event *source()
  {
    static Event ev;
    return &ev;
  }
  static Event *timerEventSource(void *, int) { return source(); }
  static Event *interruptEventSource(void *, int) { return source(); }
  static Event *commandGate(void *) { return source(); }
  void enable() {}
  void retain() {}
  int addEventSource(Event *) { return kIOReturnSuccess; }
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
enum { vblFired, vblankIrqFired, jobDoneAction, plugFired, gPowerStates };
struct NativeGopDisplay {
  bool fExternal = false, fPhysical = false, fPairRequested = false, fBuiltin = true, fDynamicRefresh = false,
       fHardwareAttached = false;
  bool fRefreshContract = true, fFlipMode = true, fDirectEnabled = false, fScalerEnabled = true, fFirmwareMode = false;
  bool fModeGateAttached = false, fDpuPanel = false, fPlugged = false, fDpuNightShift = false;
  unsigned fWidthMM = 239, fHeightMM = 163, fRefreshHz = 120, fDpuModeHz = 120, fFrameInfoMode = 0, fVblankArg = 1,
           fDefer = gopcompose::kDeferAlways, fFrameInfoSend = 1;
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
  template <class T> bool setProperty(const char *, T) { return true; }
  bool setProperty(const char *key, uint64_t value, unsigned)
  {
    if (!strcmp(key, "DisplayWidth"))
      width = value;
    if (!strcmp(key, "DisplayHeight"))
      height = value;
    if (!strcmp(key, "DPTimingModeId"))
      timing = value;
    return true;
  }
  int setPianoDpuMode(unsigned, unsigned &verified, pianodpu::modes::ModeCall *)
  {
    ++calls;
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
  IOReturn publishInitialMode();
  int status = kIOReturnUnsupported;
  unsigned reportedHz = 0, notReady = 0, calls = 0, cleanups = 0, width = 0, height = 0, timing = 0, timingCount = 0;
  unsigned registeredFrameInfoMode = 0;
  bool registered = false, connected = false;
};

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
  std::puts("NativeGopDisplay: 6 startup, 2 retry, and 4 frame-info mode ordering paths passed");
}
