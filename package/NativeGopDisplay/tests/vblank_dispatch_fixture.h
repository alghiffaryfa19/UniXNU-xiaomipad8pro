// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "../GopCompose.h"
#include "../GopRefresh.h"
#include "../GopSubmitDiagnostics.h"
#include "../GopTimedPresent.h"
#include "../../PianoDpu/DpuModes.h"
#include "../../PianoDpu/PianoDpuFlipClient.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>

using IOReturn = int32_t;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnBadArgument = static_cast<IOReturn>(0xe00002c2);
constexpr IOReturn kIOReturnNoResources = static_cast<IOReturn>(0xe00002be);
constexpr IOReturn kIOReturnUnsupported = static_cast<IOReturn>(0xe00002c7);
constexpr IOReturn kIOReturnOffline = static_cast<IOReturn>(0xe00002d7);
constexpr unsigned kIOMessageServicePropertyChange = 1;

static uint64_t now;
uint64_t mach_absolute_time() { return now; }
uint64_t mach_continuous_time() { return now; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *stamp) { *stamp = ns; }
void absolutetime_to_nanoseconds(uint64_t stamp, uint64_t *ns) { *ns = stamp; }

struct IOTimerEventSource {
    uint64_t due = 0;
    void cancelTimeout() { due = 0; }
    IOReturn wakeAtTime(uint64_t stamp) { due = stamp; return kIOReturnSuccess; }
    IOReturn setTimeoutUS(uint32_t us) { return wakeAtTime(now + 1000ull * us); }
    IOReturn setTimeoutMS(uint32_t ms) { return setTimeoutUS(1000 * ms); }
};

struct OSSymbol {
    const char *name;
    bool isEqualTo(const char *other) const { return strcmp(name, other) == 0; }
    static const OSSymbol *withCStringNoCopy(const char *name)
    {
        static const OSSymbol symbol{name};
        return &symbol;
    }
};
class OSObject {};
struct OSDictionary {
    void release() {}
};
struct IOService {
    virtual IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) { return kIOReturnUnsupported; }
    static OSDictionary *serviceMatching(const char *) { static OSDictionary match; return &match; }
    static IOService *copyMatchingService(OSDictionary *);
};

struct PianoDpu : IOService {
    bool fDpArena = false;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
};
static PianoDpu dpu;
IOService *IOService::copyMatchingService(OSDictionary *) { return &dpu; }
IOReturn sendCursor(IOService *, PianoDpuCursorRequest &) { return kIOReturnSuccess; }

namespace pianodpd {
constexpr const char *kScanoutFunction = "DPScanout";
}
namespace dp {
IOReturn dpScanoutRequest(void *, void *, void *, OSObject *) { return kIOReturnUnsupported; }
}
bool flipFunction(const OSSymbol *, void *, void *, IOReturn *) { return false; }
IOReturn scaleRecoveryFunction(void *, void *) { return kIOReturnUnsupported; }
IOReturn scanoutRead(PianoDpuScanoutRequest *, PianoDpuScanoutDiagnostics *) { return kIOReturnUnsupported; }
bool dpuSlicesPlatformFunction(const OSSymbol *, void *, void *, void *, IOReturn *) { return false; }
bool vblankFunction(void *, void *, void *, IOReturn *);

// The fixture runs in one thread. The interrupt source hands off work explicitly
// so the work loop can run at a different time from the hardware edge.
struct IOInterruptEventSource {
    bool pending = false;
    void interruptOccurred(void *, void *, int) { pending = true; }
};
struct IOLock {};
using IOSimpleLock = IOLock;
using IOInterruptState = unsigned;
void IOLockLock(IOLock *) {}
void IOLockUnlock(IOLock *) {}
IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *) { return 0; }
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *, IOInterruptState) {}
IOLock *flipTransactionLock() { static IOLock lock; return &lock; }
IOSimpleLock *vblankGate() { static IOSimpleLock gate; return &gate; }

struct VblankClient {
    IOInterruptEventSource *source;
    uint32_t bits;
    uint64_t *timestamp;
};
constexpr unsigned kVblankClients = 2;
static VblankClient gVblankClients[kVblankClients];
static bool gServing = true;
static struct {
    bool irqLive() const { return true; }
} gHw;
static struct {
    uint32_t intrEn = 0;
    void writeEn(uint32_t bits) { intrEn = bits; }
} gFlipper;
void fireVblankClients(uint32_t bits);

struct IOSurface {};
struct IOMFBSwapIORequest {
    uint32_t layers = 1, fenceReady = 1, dropReasons = 0, id = 1;
    uint64_t requested = 0;
    IOSurface *surface;
};
constexpr size_t kSwapLayers = offsetof(IOMFBSwapIORequest, layers);
constexpr size_t kSwapFenceReady = offsetof(IOMFBSwapIORequest, fenceReady);
constexpr size_t kSwapDropReasons = offsetof(IOMFBSwapIORequest, dropReasons);
constexpr size_t kSwapID = offsetof(IOMFBSwapIORequest, id);
constexpr size_t kSwapInfoA = offsetof(IOMFBSwapIORequest, requested);
constexpr size_t kSwapMainSurface = offsetof(IOMFBSwapIORequest, surface);
template<class T> T &at(void *object, size_t offset)
{
    return *reinterpret_cast<T *>(static_cast<unsigned char *>(object) + offset);
}

#define GOPLOG(...) std::printf(__VA_ARGS__)
#define IOLog(...) GOPLOG(__VA_ARGS__)
struct NativeGopDisplay : OSObject {
    uint32_t fRefreshHz = pianodpu::modes::kInheritedModeHz, fDpuModeHz = fRefreshHz;
    bool fPhysical = false, fFlipMode = true, fRefreshContract = true, fDynamicRefresh = false;
    bool fBuiltin = true;
    bool fTimedPresent = true, fTimedEstimate = true;  // fixed 120 Hz, timed-present mode 2
    bool fPowerPublished = true, fPowerPublishedOn = true, fVblankArmed = false, fVblankDead = false;
    bool fExternal = false, fPlugged = true, fVblIdleStop = false, fVblDarkStop = true;
    bool fVblIdle = false, fVblStopped = false, fUnfinished = false;
    bool fCursorDisplayOff = false, fWakeFrameSync = false;
    uint64_t fWakeFrameOffAt = 0;
    uint32_t fVblStops = 0, fVblankMisses = 0;
    uint64_t fIdleStops = 0;
    uint64_t fVblankIrqTicks = 0;
    uint64_t fVBLDue = 0, fTickRuns = 0, fVBLLate = 0, fVBLLateMaxNs = 0;
    uint64_t fTimedVblankStamp = 0, fTimedPeriod = 0, fTimedHorizon = 0;
    uint64_t fTimedEstimates = 0, fTimedEvaluated = 0, fTimedEscapes = 0, fTimedDeferred = 0;
    const OSSymbol *fDpuVblankSymbol = nullptr;
    IOService *fDpuVblank = nullptr;
    IOInterruptEventSource *fVblankIrq;
    IOTimerEventSource timer;
    IOTimerEventSource *fVBL = &timer;
    goptimed::VblankPhase fTimedPhase;
    gopsubmit::SubmitTimes fSubmitTimes;
    struct { unsigned refreshLeft = 0; } fPipe;

    IOMFBSwapIORequest *queued = nullptr;
    IOMFBSwapIORequest *fWaitingSwap = nullptr;
    bool runScheduler = false;
    bool presentationOnline() const { return true; }
    const char *logTag() const { return ""; }
    bool hardwarePair() const { return fDynamicRefresh && !fBuiltin; }
    bool softwarePaced() const { return fDynamicRefresh && fBuiltin && fRefreshHz != fDpuModeHz; }
    void pollDpHead() {}
    void setProperty(const char *, bool) {}
    void messageClients(unsigned, void *) {}
    void darkIdleDark() {}
    void markScaleTerminal() {}
    IOService *dpuService(bool) { return nullptr; }
    bool vblankReady() const { return !fVblankDead && fVblankIrq; }
    void swap_begin_gated()
    {
        timer.cancelTimeout();
        if (queued && !deferTimedPresent(queued)) queued = nullptr;
        if (runScheduler) assert(scheduleVblank() == kIOReturnSuccess);
    }
    IOReturn scheduleVblank();
    bool timedVblankEligible() const;
    bool vblankArm(bool);
    void vblankTick(bool);
    static void vblankIrqFired(OSObject *, IOInterruptEventSource *, int);
    static void vblFired(OSObject *, IOTimerEventSource *);
    void publishDisplayPower(bool);
    bool deferTimedPresent(IOMFBSwapIORequest *);
};

constexpr size_t kSwapQueueFirst = offsetof(NativeGopDisplay, queued);

static void testHardwareTimedPresent(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    if (!display.vblankArm(true)) {
        std::fprintf(stderr, "Live DPU client was refused by NativeGopDisplay\n");
        std::exit(1);
    }
    assert(display.fVblankArmed && !display.fVblankDead);
    assert(gFlipper.intrEn == kPianoDpuVsyncIntf1);

    const uint64_t period = goprefresh::periodNs(display.fRefreshHz) + 2000;
    const uint64_t first = period * 100;
    IOSurface surface;
    IOMFBSwapIORequest swap{.requested = first + 66 * period, .surface = &surface};
    for (unsigned i = 0; i <= 65; ++i) {
        if (i == 64) display.queued = &swap;
        const uint64_t stamp = first + i * period;
        now = stamp;
        fireVblankClients(kPianoDpuVsyncIntf1);
        assert(irq.pending);
        irq.pending = false;
        now += i % 2 ? period / 4 : period / 32;
        display.vblankIrqFired(&display, &irq, 1);
        assert(display.fTimedPhase.last == stamp);
        if (i == 64) assert(display.queued == &swap && display.fTimedDeferred == 1);
    }
    assert(display.fVblankArmed && !display.fVblankDead && display.fVblankIrqTicks == 66);
    assert(display.fTimedEstimates == 1 && display.fTimedPhase.measuredPeriod == period);
    assert(display.fTimedEvaluated == 2 && !display.queued);
    assert(display.vblankArm(false));
    assert(!display.fVblankArmed && !display.fTimedPhase.anchor && !display.fTimedVblankStamp);
    assert(gFlipper.intrEn == 0);
    fireVblankClients(kPianoDpuVsyncIntf1);
    assert(!irq.pending);
}

static void testTimedPresentAcrossQueueIdle(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fDynamicRefresh = true;
    display.fVblankIrq = &irq;
    display.runScheduler = true;
    const uint64_t nominal = goprefresh::periodNs(display.fRefreshHz);
    const uint64_t period = nominal + 2000;
    const uint64_t first = period * 200;
    IOSurface surface;
    IOMFBSwapIORequest swap{.surface = &surface};

    // Model 60 Hz submissions. Between submissions the queue drains and the
    // next pair of hardware edges still arrives at the panel's 120 Hz rate.
    for (unsigned i = 0; i < 70; ++i) {
        now = first + i * period - period / 2;
        if (i % 2 == 0) {
            display.fPipe.refreshLeft = 1;
            display.swap_begin_gated();
        } else {
            display.fPipe.refreshLeft = 0;
            swap.requested = now;
            display.queued = &swap;
            display.swap_begin_gated();
            assert(display.fVblIdle && !display.queued);
        }
        now = first + i * period;
        fireVblankClients(kPianoDpuVsyncIntf1);
        if (irq.pending) {
            irq.pending = false;
            display.vblankIrqFired(&display, &irq, 1);
        }
    }
    if (display.fTimedPhase.measuredPeriod != period) {
        std::fprintf(stderr, "Queue-idle gaps left period_ns=%llu after %llu estimates\n",
                     static_cast<unsigned long long>(display.fTimedPhase.measuredPeriod),
                     static_cast<unsigned long long>(display.fTimedEstimates));
        std::exit(1);
    }
    assert(display.fTimedEstimates == 1 && display.fTimedEvaluated > 0);
    assert(display.fVblankIrqTicks == 70 && display.fTickRuns == 35 && display.fIdleStops == 35);
    assert(display.fTimedPhase.usable(now, nominal));

    // This request would wait with the nominal period, but is due with the estimate.
    swap.requested = now + nominal * 3 / 2 + 1000;
    assert(goptimed::deferred(goptimed::decide(swap.requested, {now, now, now, nominal, display.fTimedHorizon, 0})));
    assert(!display.deferTimedPresent(&swap));

    // With no more work, IRQs must neither extend the idle window nor run the queue.
    const uint64_t idleDeadline = display.fVBLDue;
    while (now < idleDeadline) {
        now += period;
        fireVblankClients(kPianoDpuVsyncIntf1);
        assert(irq.pending);
        irq.pending = false;
        display.vblankIrqFired(&display, &irq, 1);
    }
    assert(!display.fVblankArmed && !display.fTimedPhase.anchor && !display.timer.due);
    assert(display.fTickRuns == 35 && gFlipper.intrEn == 0);
    display.vblankIrqFired(&display, &irq, 1);   // a pending action after disarm
    assert(!display.fVblankArmed && !display.timer.due);
}

static void testTimedIdleStops(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    display.runScheduler = true;

    display.fTimedEstimate = false;
    assert(display.vblankArm(true));
    display.swap_begin_gated();
    assert(!display.fVblankArmed && !display.timer.due);

    display.fTimedEstimate = true;
    display.swap_begin_gated();
    assert(display.fVblankArmed && display.timer.due);
    display.publishDisplayPower(false);
    assert(!display.fVblankArmed && !display.timer.due && !display.fVblankDead);
    assert(!display.fTimedPhase.anchor && gFlipper.intrEn == 0);

    display.publishDisplayPower(true);
    display.swap_begin_gated();
    assert(display.fVblankArmed);
    now += goprefresh::periodNs(display.fRefreshHz);
    fireVblankClients(kPianoDpuVsyncIntf1);
    assert(irq.pending);
    irq.pending = false;
    display.vblankIrqFired(&display, &irq, 1);
    for (unsigned i = 0; i < 3; ++i) {
        assert(display.timer.due);
        now = display.timer.due;
        display.vblFired(&display, &display.timer);
    }
    assert(display.fVblankDead && !display.fVblankArmed && !display.timer.due);
    assert(!display.fTimedPhase.measuredPeriod && gFlipper.intrEn == 0);
}

static void testPacedVblank(IOInterruptEventSource &irq)
{
    NativeGopDisplay display;
    display.fVblankIrq = &irq;
    assert(display.vblankArm(true));
    display.fDynamicRefresh = true;
    display.fRefreshHz = 60;
    display.fVBLDue = now + goprefresh::periodNs(60);
    display.vblankIrqFired(&display, &irq, 1);
    display.vblankTick(false);
    if (display.fTickRuns || display.fVblankIrqTicks) {
        std::fputs("A 120 Hz IRQ advanced the software-paced 60 Hz display\n", stderr);
        std::exit(1);
    }
    now = display.fVBLDue;
    display.vblankTick(false);
    assert(display.fTickRuns == 1);
    display.fRefreshHz = 120;
    assert(display.vblankArm(true) && display.fTimedPeriod == goprefresh::periodNs(120));
    assert(display.vblankArm(false));
}

int main()
{
    IOInterruptEventSource irq;
    testHardwareTimedPresent(irq);
    testTimedPresentAcrossQueueIdle(irq);
    testTimedIdleStops(irq);
    testPacedVblank(irq);

    const auto *name = OSSymbol::withCStringNoCopy(kPianoDpuVblankFunction);
    assert(dpu.callPlatformFunction(name, false, nullptr, &irq, nullptr, nullptr) == kIOReturnBadArgument);
    gServing = false;
    PianoDpuVblankRequest request{sizeof(request), kPianoDpuVblankVersion, 1, kPianoDpuVsyncIntf1, 0};
    assert(dpu.callPlatformFunction(name, false, &request, &irq, nullptr, nullptr) == kIOReturnOffline);
    assert(!request.outLive && gFlipper.intrEn == 0);
    std::puts("GOP vblank dispatch: 5 cases passed (timed present, queue idle, power and watchdog, software pacing, refusal status)");
}
