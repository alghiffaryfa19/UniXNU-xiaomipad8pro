// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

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

static uint64_t now;
uint64_t mach_absolute_time() { return now; }
uint64_t mach_continuous_time() { return now; }
void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *stamp) { *stamp = ns; }
void absolutetime_to_nanoseconds(uint64_t stamp, uint64_t *ns) { *ns = stamp; }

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
struct NativeGopDisplay : OSObject {
    uint32_t fRefreshHz = pianodpu::modes::kInheritedModeHz, fDpuModeHz = fRefreshHz;
    bool fPhysical = false, fFlipMode = true, fRefreshContract = true, fDynamicRefresh = false;
    bool fTimedPresent = true, fTimedEstimate = true;  // fixed 120 Hz, timed-present mode 2
    bool fPowerPublished = true, fPowerPublishedOn = true, fVblankArmed = false, fVblankDead = false;
    uint64_t fVblankIrqTicks = 0, fVblankLeashFires = 0, fVblankMisses = 0;
    uint64_t fVBLDue = 0, fTickRuns = 0, fVBLLate = 0, fVBLLateMaxNs = 0;
    uint64_t fTimedVblankStamp = 0, fTimedPeriod = 0, fTimedHorizon = 0;
    uint64_t fTimedEstimates = 0, fTimedEvaluated = 0, fTimedEscapes = 0, fTimedDeferred = 0;
    const OSSymbol *fDpuVblankSymbol = nullptr;
    IOService *fDpuVblank = nullptr;
    IOInterruptEventSource *fVblankIrq;
    goptimed::VblankPhase fTimedPhase;
    gopsubmit::SubmitTimes fSubmitTimes;

    IOMFBSwapIORequest *queued = nullptr;
    bool presentationOnline() const { return true; }
    void pollDpHead() {}
    void swap_begin_gated()
    {
        if (queued && !deferTimedPresent(queued)) queued = nullptr;
    }
    bool vblankArm(bool);
    void vblankTick(bool);
    static void vblankIrqFired(OSObject *, IOInterruptEventSource *, int);
    bool deferTimedPresent(IOMFBSwapIORequest *);
};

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

int main()
{
    IOInterruptEventSource irq;
    testHardwareTimedPresent(irq);

    const auto *name = OSSymbol::withCStringNoCopy(kPianoDpuVblankFunction);
    assert(dpu.callPlatformFunction(name, false, nullptr, &irq, nullptr, nullptr) == kIOReturnBadArgument);
    gServing = false;
    PianoDpuVblankRequest request{sizeof(request), kPianoDpuVblankVersion, 1, kPianoDpuVsyncIntf1, 0};
    assert(dpu.callPlatformFunction(name, false, &request, &irq, nullptr, nullptr) == kIOReturnOffline);
    assert(!request.outLive && gFlipper.intrEn == 0);
    std::puts("GOP vblank dispatch: 2 cases passed (timed-present with 66 IRQ samples, refusal status)");
}
