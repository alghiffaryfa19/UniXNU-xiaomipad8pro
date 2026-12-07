// SPDX-License-Identifier: GPL-2.0-or-later
// NativeGopDisplay: macOS 27's display on piano's panel without a display controller driver. An IOMobileFramebufferLegacy
// (IOMobileGraphicsFamily) whose scanout is the linear BGRA framebuffer the firmware left running: ABL's splash region, which
// UEFI's SimpleFbDxe exposes as the GOP and DarwinBoot hands to XNU as the boot console (boot_args Video, PE_state.video). The DPU
// pipeline ABL started keeps scanning that memory at the panel's refresh; this driver only writes it. No display register is touched.
//
// The CPU copy of each swap's main IOSurface into the boot framebuffer, with the family hooks AppleParavirtDisplay (vma2) overrides
// (provenance: UPSTREAM). There is no virtio-gpu scanout and no wait for a virtual GPU's 3D work; the defaults are the panel's.
//
// Since 2026-11-12 the copy is a composition (GopCompose.h, host-tested; docs/drivers/native-gop-display.md §5a): layer 0 (the frame)
// with layer 1 (WindowServer's cursor, 'BGRA' premultiplied) blended over it at the layer's origin, and a cursor-only swap redraws only
// the cursor's old and new rectangles. A swap that takes a surface off the screen while the copy thread still reads it completes only
// once that read is done (the family hands the surface back to WindowServer at the completion, and WindowServer draws into it at once:
// the flicker and white bands of 2026-11-11). Flip mode copies while a cursor is on the panel (no cursor pipe yet).
//
// Discovery: IOMobileFramebuffer.framework (iomfb_populate_all_display_infos) counts the DisplayPortCount of the AppleParavirtGPU
// services when an /arm-io node is compatible "paravirtualizedgraphics,gpu", and waits for that many framebuffers. The native ADT has
// such a node (tooling/adt/make-piano-adt.py, configs/k27-gop-display.toml) and this kext provides the nub, AppleParavirtGPU (end of
// this file), so no other display kext is linked natively. probe() takes the nub only on a node marked native-gop-display (that
// opt-in ADT's own node), not with boot-arg native-gop-display=0, and not when an /arm-io/virtio-gpu exists (a virtual machine's
// ADT, where another display driver owns the nub); the refusal strings below still name the VM-era display kext of that case. One
// display is published either way, unless PianoDp's D6 probe is armed (piano-dp=1 with piano-dp-fake=S or piano-dp-fake-boot=1,
// package/PianoDp/DpFake.h, docs/drivers/displayport.md D6): then the nub reports two display ports and a second instance of this
// class, matched by the personality NativeGopDisplayExternal, is a test display backed by a RAM surface, disconnected until its plug
// schedule connects it, that touches no hardware. Without those arguments its probe refuses silently and nothing of it runs.
//
// Every step logs "NativeGopDisplay: ..." (IOLog), so the pstore console mailbox of a headless boot tells how far it got; the second
// display's lines say "NativeGopDisplay-ext: ...".
#include "../include/PianoDriverDefaults.h"
#include "IOMobileFramebufferABI.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOCommandGate.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOMessage.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <pexpert/device_tree.h>
#include <sys/kauth.h>
#include <sys/sysctl.h>
#include "../PianoDpu/PianoDpuFlipClient.h"   // the zero-copy flip's request (native-gop-display-flip=1)
#include "../PianoDpu/DpuModes.h"
#include "../PianoDp/DpFake.h"                 // D6: the second, RAM-backed test display (piano-dp-fake)
#include "GopCompose.h"                        // the composition and the swap pipeline (portable, tests/gop_host.cpp)
#include "GopDirectScanout.h"
#include "GopLayerRoles.h"                     // swap slots -> desktop/cursor roles under MaxNumLayers=2 (tests/gop_host.cpp)
#include "GopDpHead.h"
#include "../PianoDp/DpStream.h"
#include "GopFence.h"
#include "NativeGOPPresenter.h"
#include "GopSwapInfo.h"
#include "GopSwapTickets.h"
#include "GopFrameInfo.h"                      // frame info for CoreAnimation's heartbeat (native-gop-display-frame-info; tests/gop_frame_info_host.cpp)
#include "GopLateBoost.h"                      // late frames told to the GPU governor (native-gop-display-late-boost; tests/gop_late_boost_host.cpp)
#include "GopModes.h"
#include "GopPanelPower.h"
#include "PianoWakeFrameSync.h"
#include "../PianoBacklight/PianoBacklightClient.h"
#include "../PianoTouch/PianoTouchClient.h"
#include "GopRefresh.h"                        // the fixed refresh contract (native-gop-display-120=1; tests/gop_host.cpp)
#include "GopTimedPresent.h"
#include "GopColorLog.h"                       // the Night Shift observer (native-gop-display-color-log=1; tests/gop_host.cpp)
#include "GopColorBlock.h"                     // ColorSync's ICC block transport (piano-dpu-pcc; tests/gop_color_block_host.cpp)
#include "GopShot.h"
#include "GopShotDiagnostics.h"
#include "GopSubmitDiagnostics.h"
#include "CopyRows.h"
#include "../include/PianoGpuQualificationDisplay.h"
#include "../include/PianoGpuAndroidPreset.h"    // piano-gpu-r3b: the Android-curve preset once the token leaves the boot line
#include "../include/PianoDarkIdle.h"            // piano-dark-idle: the owner of the display-off mode (the panel's instance)

extern "C" void vc_progress_set(boolean_t enable, uint32_t vc_delay);   // osfmk/console/video_console.h
// The preset's boot-argument getter (the preset's cookie is unused; the line is read directly).
static bool gpuPresetBootArg(void *, const char *name, uint32_t *value) {
    return PE_parse_boot_argn(name, value, sizeof *value);
}
static void qualificationDisplay(const PianoGpuQualificationDisplay *evidence) {
    uint32_t enabled=0, gpuLevel=pianoboot::kDefaultGpuLevel;
    PE_parse_boot_argn("piano-gpu",&gpuLevel,sizeof gpuLevel);
    if(!PE_parse_boot_argn("piano-gpu-r3b",&enabled,sizeof enabled))
        enabled=pianogpu::presetArg(gpuPresetBootArg,nullptr,gpuLevel,"piano-gpu-r3b",0);   // the token left the line: the preset gives it
    if(enabled!=1)return;
    IOService *gpu=IOService::copyMatchingService(IOService::serviceMatching("PianoA830"));
    if(!gpu)return;
    gpu->callPlatformFunction("piano-gpu-qualification-display",false,const_cast<PianoGpuQualificationDisplay *>(evidence),nullptr,nullptr,nullptr);
    gpu->release();
}

using gopcompose::Job;
using gopcompose::Rect;

static uint64_t refreshAbsoluteTime(uint64_t ns);

extern "C" task_t kernel_task;

SYSCTL_DECL(_machdep);
static volatile uint32_t gCopyThreads = gopcopy::kMaxWorkers;
static struct sysctl_oid gCopyThreadsOid;
static bool gCopyThreadsRegistered = false;

static int nativeGopCopyThreadsSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = static_cast<int>(__atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value < 1)
        value = 1;
    if (value > static_cast<int>(gopcopy::kMaxWorkers))
        value = gopcopy::kMaxWorkers;
    __atomic_store_n(&gCopyThreads, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

static void registerNativeGopCopyThreadsSysctl()
{
    if (gCopyThreadsRegistered)
        return;
    bzero(&gCopyThreadsOid, sizeof gCopyThreadsOid);
    gCopyThreadsOid.oid_parent = &sysctl__machdep_children;
    gCopyThreadsOid.oid_number = OID_AUTO;
    gCopyThreadsOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gCopyThreadsOid.oid_name = "native_gop_display_copy_threads";
    gCopyThreadsOid.oid_handler = nativeGopCopyThreadsSysctl;
    gCopyThreadsOid.oid_fmt = "I";
    gCopyThreadsOid.oid_descr = "NativeGopDisplay parallel row-copy workers (1..6)";
    gCopyThreadsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gCopyThreadsOid);
    gCopyThreadsRegistered = true;
}

static void unregisterNativeGopCopyThreadsSysctl()
{
    if (!gCopyThreadsRegistered)
        return;
    sysctl_unregister_oid(&gCopyThreadsOid);
    gCopyThreadsRegistered = false;
}

// Every line of an instance names it: "NativeGopDisplay: " (the panel), "NativeGopDisplay-ext: " (D6's second display).
#define GOPLOG(fmt, ...) IOLog("NativeGopDisplay%s: " fmt, logTag(), ##__VA_ARGS__)

// NATIVE_GOP_IOMFB_ABI (tooling/k27/build-native-gop-display.sh, from the collection the kernel collection is built from):
// 1 (the default), macOS 27.0.1's vma2 collection, the offsets below; 2, macOS 27.3's mac17j collection (the 27.3 line,
// docs/k273-line.md), whose IOMobileGraphicsFamily is built for a Mac: IOMobileFramebufferLegacy is 9120 bytes (7640 in vma2) and
// IOMFBSwapIORequest 4056 (3400), same vtables. Its offsets follow the #else: each is the one the family's own functions use where
// vma2's use the 27.0.1 offset, instruction for instruction (tooling/k273/diff-field-offsets.py over the 1105 functions of the same
// length in both, every offset unambiguous); the 27.0.1 offsets read from AppleParavirtDisplay's code alone keep their value where
// the family's code shows them unchanged (the swap's rectangles, dirty region, the notify request, the IOAVElement).
#ifndef NATIVE_GOP_IOMFB_ABI
#define NATIVE_GOP_IOMFB_ABI 1
#endif
#if NATIVE_GOP_IOMFB_ABI == 2
// IOMobileFramebufferLegacy (instance 0x23a0)
static constexpr size_t kCurrentSwap = 8192;
static constexpr size_t kSwapQueueFirst = 8200;
static constexpr size_t kSwapQueueLast = 8208;
static constexpr size_t kDisplayWidth = 8624;
static constexpr size_t kDisplayHeight = 8628;
static constexpr size_t kLastCompletedSwap = 8636;
static constexpr size_t kSystemPowerState = 8652;
static constexpr size_t kAPIPowerState = 8656;
static constexpr size_t kHardwarePowered = 8660;
static constexpr size_t kSwapInfoTime = 264;
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 1144;
static constexpr size_t kSwapID = 1140;
static constexpr size_t kSwapDropReasons = 1164;
static constexpr size_t kSwapInfoA = 1072;
static constexpr size_t kSwapInfoB = 1136;
static constexpr size_t kSwapMainSurface = 3336;
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
static constexpr size_t kSwapLayer1X = 97;
static constexpr size_t kSwapLayer1Y = 101;
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
static constexpr size_t kSwapNext = 4040;
static constexpr size_t kSwapPrev = 4048;
// 2026-11-21 (BRIGHTNESS-SLIDER.md): the swap's brightness in the client's record (27.3 IOMobileFramebuffer kern_SwapSetBrightness
// 0x1b5ed92d8 stores 1 at ctx+0x3cc and the nits, a double, at ctx+0x3d6; the record starts at ctx+0x18, as SwapDirtyRegion's
// ctx+0x2f0/+0x344 are the family's rec+0x2d8/+0x32c): flag byte rec+0x3b4, packed double rec+0x3be (s_swap_submit reads rec+0x452).
static constexpr bool kRecBrightnessKnown = true;
static constexpr size_t kRecBrightnessSet = 0x3b4;
static constexpr size_t kRecBrightnessNits = 0x3be;
static constexpr size_t kNotifyAsyncReference = 24;
static constexpr size_t kNotifyMask = 120;
static constexpr size_t kNotifyLastTime = 128;
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#else
// macOS 27.0.1's (26A434, the k27 collection's) offsets, each read from AppleParavirtDisplay's code (provenance: UPSTREAM).
// IOMobileFramebufferLegacy (instance 0x1dd8)
static constexpr size_t kCurrentSwap = 6720;       // the swap being programmed
static constexpr size_t kSwapQueueFirst = 6728;    // TAILQ head of the pending swaps
static constexpr size_t kSwapQueueLast = 6736;     // its tqh_last
static constexpr size_t kDisplayWidth = 7152;      // display_width() / display_height()
static constexpr size_t kDisplayHeight = 7156;
static constexpr size_t kLastCompletedSwap = 7164; // u32: the swap swap_complete_gated finished last
static constexpr size_t kSystemPowerState = 7180;  // u32: setPowerState's state
static constexpr size_t kAPIPowerState = 7184;     // u32: setAPIPowerState's state
static constexpr size_t kHardwarePowered = 7188;   // u32: the display is powered (swap_wait fails kIOReturnOffline while it is 0)
static constexpr size_t kSwapInfoTime = 264;       // the swap info's time
// IOMobileFramebuffer (instance 144): set before power management in AppleParavirtDisplay's start_hardware block
static constexpr size_t kHardwareStarted = 140;
// IOMFBSwapIORequest
static constexpr size_t kSwapLayers = 984;         // bit 0: main surface, bit 1: cursor surface
static constexpr size_t kSwapID = 980;             // u32: the swap's ID
static constexpr size_t kSwapDropReasons = 1004;   // programmed when nothing but bit 3 is set, else dropped
static constexpr size_t kSwapInfoA = 912;          // swap info words 3 and 4
static constexpr size_t kSwapInfoB = 976;
static constexpr size_t kSwapMainSurface = 2944;   // layer i's surface at + 8 * i
static constexpr unsigned kSwapLayerCount = gopcompose::kLayers;
// Layer 1's origin on the panel, two unaligned s32 (added 2026-11-12, read the same way from AppleParavirtDisplay's code, in the
// k27 collection kc27.bin with the k27 tree's scripts/kc-disasm.py): AppleParavirtDisplay::program_hardware_gated(bool)
// (0xfffffe000869d4f8) tests bit 1 of +984, then loads ldur w2, [x8, #97] and ldur w3, [x8, #101] (+0x28, +0x2c) and calls
// program_hardware_cursor_gated(IOSurface *, int, int) with layer 1's surface (+2952) and the two words; that function adds the
// surface's hot spot (IOSurface::getImageOriginAndExtents, words 4 and 5, checked to lie inside the glyph rectangle of words 0-3) to
// them and hands the sums to program_hardware_cursor_position_gated(bool, unsigned short, unsigned short), the host cursor's hot spot
// position. So the words are where the surface's pixel (0, 0) goes on the panel. A null layer-1 surface there hides the cursor.
static constexpr size_t kSwapLayer1X = 97;
static constexpr size_t kSwapLayer1Y = 101;
// The swap's dirty region (added 2026-11-12, read the same way from the family's own code in kc27.bin):
// IOMobileFramebufferLegacy::swap_submit(IOMFBSwapRec *, ...) copies 16 bytes of the client's record (+664) to the request's +417
// (str q0, [x9, #417]) and the low bit of rec +716 to +552; IOMobileFramebufferLegacy::getCurrentDirtyRegion_gated() (0xfffffe00094c8fec)
// returns current swap + 417 when +552 bit 0 is set. The 16 bytes are an IOMFBRect (x, y, width, height; GopCompose.h dirtyRegion).
// The layers' source and destination rectangles beside it: +17 + 16 i and +81 + 16 i (layer 1's destination is +97, the cursor's origin).
static constexpr size_t kSwapDirtyRegion = 417;
static constexpr size_t kSwapDirtyValid = 552;
static constexpr size_t kSwapLayerSourceRect = 17;
static constexpr size_t kSwapLayerDestRect = 81;
static constexpr size_t kSwapNext = 3384;          // TAILQ entry of the queue
static constexpr size_t kSwapPrev = 3392;
static constexpr bool kRecBrightnessKnown = false;   // the 27.0.1 record's layout was not read
static constexpr size_t kRecBrightnessSet = 0, kRecBrightnessNits = 0;
// IOMFBNotifyRequest
static constexpr size_t kNotifyAsyncReference = 24;   // OSAsyncReference64 of the user client
static constexpr size_t kNotifyMask = 120;            // which swap info words the client wants; bit 31: as 32-bit halves
static constexpr size_t kNotifyLastTime = 128;        // the time of the previous notification (word 1 is the delta)
// IOAVElement: the element ID and its score
static constexpr size_t kElementID = 16;
static constexpr size_t kElementScore = 24;
#endif

// IOMobileFramebufferLegacy::swap_signal_gated ORs each signalled layer here
// (kc27.bin +988 and kc273 +1148 in IOMFBSwapIORequest).
static constexpr size_t kSwapFenceReady = kSwapLayers + 4;

template <typename T> static T &at(void *base, size_t offset) {return *reinterpret_cast<T *>(static_cast<uint8_t *>(base) + offset);}

// Kernel interfaces of the collection's kexts with no header here.
void iomfbUpdateSwapInfoState(IOMobileFramebufferLegacy *, IOMFBSwapIORequest *, uint32_t)
    __asm("__ZN25IOMobileFramebufferLegacy28update_swap_info_state_gatedEP18IOMFBSwapIORequest24IOMFBSwapCompletionState");
// 27.3 IOMobileFramebufferLegacy::setDisplayRefreshProperties() (0xfffffe000ac329d0, exported, called by no family code): it calls
// the virtual get_timing_attributes_gated and publishes the six words as the dictionary IOMFBDisplayRefresh (displayMinRefreshInterval,
// ...MachTime, displayMaxRefreshInterval, ...MachTime, displayRefreshStep, ...MachTime); true when published.
bool iomfbSetDisplayRefreshProperties(IOMobileFramebufferLegacy *) __asm("__ZN25IOMobileFramebufferLegacy27setDisplayRefreshPropertiesEv");
void iomfbSwapInfoDispatch(IOMobileFramebufferLegacy *, void *)
    __asm("__ZN25IOMobileFramebufferLegacy31swap_info_notify_dispatch_gatedEPNS_12SwapInfoBlobE");
#if NATIVE_GOP_IOMFB_ABI == 2
// NativeLegacyDisplay.cpp uses this 27.3 family callback with two absolute-clock latch stamps (GopFramebuffer, see NOTICE).
IOReturn iomfbRelbufInfoDispatch(IOMobileFramebufferLegacy *, uint32_t, uint64_t, uint64_t)
    __asm("__ZN25IOMobileFramebufferLegacy26relbufinfo_notify_dispatchEjyy");
#endif
IOReturn userClientSendAsyncResult(io_user_reference_t *reference, IOReturn, io_user_reference_t *args, UInt32 count, IOOptionBits)
    __asm("__ZN12IOUserClient28sendAsyncResult64WithOptionsEPyiS0_jj");   // protected in IOUserClient.h
uint64_t ioSurfaceWidth(const IOSurface *) __asm("__ZNK9IOSurface8getWidthEv");
uint64_t ioSurfaceHeight(const IOSurface *) __asm("__ZNK9IOSurface9getHeightEv");
uint64_t ioSurfaceBytesPerRow(const IOSurface *) __asm("__ZNK9IOSurface14getBytesPerRowEv");
uint64_t ioSurfaceBaseOffset(const IOSurface *) __asm("__ZNK9IOSurface13getBaseOffsetEv");
uint32_t ioSurfacePixelFormat(const IOSurface *) __asm("__ZNK9IOSurface14getPixelFormatEv");
IOMemoryDescriptor *ioSurfaceMemory(const IOSurface *) __asm("__ZNK9IOSurface19getMemoryDescriptorEv");
uint32_t ioSurfacePlaneCount(const IOSurface *) __asm("__ZNK9IOSurface13getPlaneCountEv");
uint64_t ioSurfaceBytesPerElement(const IOSurface *) __asm("__ZNK9IOSurface18getBytesPerElementEv");
uint32_t ioSurfaceUnlockSeed(const IOSurface *) __asm("__ZNK9IOSurface13getUnlockSeedEv");
#if PIANO_GOP_IOSURFACE_LAYOUT
bool ioSurfaceIsTiled(IOSurface *) __asm("__ZN9IOSurface7isTiledEv");
uint32_t ioSurfaceTileFormat(IOSurface *) __asm("__ZN9IOSurface13getTileFormatEv");
uint32_t ioSurfaceCompressionType(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface25getCompressionTypeOfPlaneEj");
#endif
static bool ioSurfaceLinear(IOSurface *surface, uint32_t planes)
{
#if PIANO_GOP_IOSURFACE_LAYOUT
    return gopdirect::readableLinear(true, ioSurfaceIsTiled(surface), ioSurfaceTileFormat(surface),
                                     planes ? ioSurfaceCompressionType(surface, 0) : 0);
#else
    return gopdirect::readableLinear(false, false, 0, 0);
#endif
}
uint64_t ioSurfacePlaneOffset(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneOffsetEj");
uint64_t ioSurfacePlaneBytesPerRow(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface19getPlaneBytesPerRowEj");
uint64_t ioSurfacePlaneBytesPerElement(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface23getPlaneBytesPerElementEj");
uint64_t ioSurfacePlaneWidth(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface13getPlaneWidthEj");
uint64_t ioSurfacePlaneHeight(const IOSurface *, uint32_t) __asm("__ZNK9IOSurface14getPlaneHeightEj");
// A cursor surface's glyph rectangle (x, y, width, height) and hot spot (x, y) as six words, returned through x8: AppleParavirtDisplay
// zeroes 24 bytes and reads them so (program_hardware_cursor_gated +0xb8..+0x110). GopCompose.h's glyphRect checks them.
struct IOSurfaceOriginAndExtents {
    uint32_t words[6];
};
IOSurfaceOriginAndExtents ioSurfaceOriginAndExtents(IOSurface *) __asm("__ZN9IOSurface24getImageOriginAndExtentsEv");
// IOAVVideoTimingData: per axis (horizontal, vertical) 32 bytes of which total +4, active +8, sync width +12, back porch +16,
// front porch +20, sync rate +24, sync polarity +28, then the pixel clock at +68.
OSObject *ioavTimingWithData(const void *data, uint32_t standardType, uint32_t timingStandard)
    __asm("__ZN22IOAVVideoTimingElement8withDataEPK19IOAVVideoTimingData16IOAVStandardType23IOAVVideoTimingStandard");
void ioavTimingSetColorElements(OSObject *, OSArray *) __asm("__ZN22IOAVVideoTimingElement16setColorElementsEP7OSArray");
OSObject *ioavColorWithCapabilities(uint32_t standardType, uint32_t depth, uint32_t encoding, uint32_t range, uint32_t eotf,
                                    uint32_t colorimetry, bool, const OSDictionary *, const OSDictionary *, const OSDictionary *,
                                    const OSSet *)
    __asm("__ZN21IOAVVideoColorElement16withCapabilitiesE16IOAVStandardTypej22IOAVVideoPixelEncoding26IOAVVideoColorDynamicRange"
          "18IOAVVideoColorEOTF20IOAVVideoColorimetrybPK12OSDictionaryS7_S7_PK5OSSet");

class NativeGopDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeGopDisplay)
public:
    IOService *probe(IOService *, SInt32 *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    void free() override;
    bool start_hardware() override;
    IOReturn stop_hardware_gated() override;
    IOReturn last_client_close() override;
    IOReturn swap_begin_gated() override;
    IOReturn swap_wait(IOMobileFramebufferUserClient *, unsigned int, unsigned int, unsigned int) override;
    IOReturn swap_submit(IOMFBSwapRec *, IOUserClient *, unsigned int *) override;
    IOReturn verify_swap(IOMFBSwapIORequest *) override;
    IOReturn swap_layer_map(IOMFBSwapIORequest *, unsigned int) override;
    IOReturn surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) override;
    IOReturn surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) override;
    IOReturn set_display_device(unsigned int) override;
    IOReturn set_digital_out_mode(unsigned int, unsigned int) override;
    IOReturn get_dot_pitch(unsigned int *) override;
    IOReturn get_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_gamma_table(IOMFBGammaTable *) override;
    IOReturn set_color_remap_mode(DisplayColorRemapMode) override;
    IOReturn get_color_remap_mode(DisplayColorRemapMode *) const override;
    IOReturn swap_set_color_matrix(IOMFBColorFixedMatrix *, IOMFBColorMatrixFunction, unsigned int) override;
    IOReturn set_matrix(unsigned int, unsigned long long const (*)[3][3]) override;   // slot 309: Night Shift (GopColorLog.h)
    IOReturn setBrightnessCorrection(unsigned int) override;                            // slot 314: its brightness correction
    IOReturn set_block(task *, unsigned int, unsigned int, unsigned long long const *, unsigned int, unsigned char const *,
                       unsigned long) override;                                         // slot 332: ColorSync's ICC blocks (GopColorBlock.h)
    IOReturn get_block(task *, unsigned int, unsigned int, unsigned long long const *, unsigned int, unsigned char *,
                       unsigned long) const override;                                   // slot 333: their readback
    IOReturn get_block_size(task *, unsigned int, unsigned int *) override;             // slot 339: their size
    IOReturn set_notify_tag_mask_gated(IOMFB_NotificationType, IOMFBNotifyRequest *, unsigned int) override;
    IOReturn supported_frame_info(unsigned int, unsigned int *, char (*)[64], unsigned int *) override;
#if NATIVE_GOP_IOMFB_ABI == 2
    bool finfo_support_io_shared_queue() override;
#endif
    IOReturn factory_portal(void *, task *) override;
    IOReturn executeFactoryConfigurations_gated() override;
    IOReturn set_frame_info_notification_state_gated(IOMFBNotifyRequest *, bool) override;
    IOReturn do_swap_info_notify_gated(IOMFBNotifyRequest *, const SwapInfoBlob *) override;
    IOReturn notify_swap_done_gated(unsigned int, ::SwapInfoBlob *, unsigned int *, unsigned int) override;
    IOReturn notify_crc_ready_gated(unsigned int) override;
    bool are_timings_enabled() const override;
    IOReturn do_power_state_change_gated() override;
    using IOMobileFramebufferLegacy::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;   // piano-dark-idle's block
    IOReturn get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *, bool) const override;

private:
    // The presentation rate exposed to macOS. fDpuModeHz tracks the verified boot scanout profile.
    uint32_t fRefreshHz;
    // native-gop-display-120=1 (default 0; GopRefresh.h, docs/drivers/native-gop-display.md "120 Hz"): the panel's own 120 Hz told
    // through every interface WindowServer reads: the timing element at fRefreshHz (120 unless native-gop-display-hz says otherwise),
    // get_timing_attributes_gated at one fRefreshHz period (the family's answers 1/60 s whatever the mode), IOMFBDisplayRefresh published
    // from it before the service registers, and the VBL tick on absolute deadlines. Off: the family's slot and the relative tick, as before.
    bool startOnce(IOService *provider);
    void releaseStartupOwners();
    void releaseDisplayResources();
    bool fHardwareAttached = false;
    bool fFirmwareMode = false;
    bool fRefreshContract = false;
    unsigned fDpuModeHz = 0;
    bool fPairRequested = false, fDynamicRefresh = false;
    bool hardwarePair() const { return fDynamicRefresh && !fBuiltin; }
    bool softwarePaced() const { return fDynamicRefresh && fBuiltin && fRefreshHz != fDpuModeHz; }
    bool fModeActive = false, fModeClosing = false;   // family gate
    uint8_t fPresentation = uint8_t(gopmodes::Presentation::online);
    OSNumber *fModeIDs[2] = {};
    OSDictionary *fModeRefresh[2] = {};
    const OSSymbol *fModeIDKey = nullptr, *fModeRefreshKey = nullptr, *fDpuModeSymbol = nullptr;
    const OSSymbol *fDpuQuarantineSymbol = nullptr;
    IOCommandGate *fModeGate = nullptr;
    bool fModeGateAttached = false;
    IOWorkLoop *fModeWorkLoop = nullptr;  // retained through free, including selectors waking at stop
    IOReturn setPianoDpuMode(unsigned hz, unsigned &verifiedHz, pianodpu::modes::ModeCall *call = nullptr);
    bool prepareRefreshPair();
    IOReturn publishInitialMode();
    IOReturn setDynamicMode(unsigned index);
    void commitDynamicMode(unsigned index);
    void disconnectMode(gopmodes::Presentation);
    void closeModes();
    gopmodes::Presentation presentationState() const
    {
        return gopmodes::Presentation(__atomic_load_n(&fPresentation, __ATOMIC_ACQUIRE));
    }
    bool presentationOnline() const { return presentationState() == gopmodes::Presentation::online; }
    mutable uint32_t fTimingAttributeCalls = 0;
    // The panel's physical size (ADT panel-width-mm / panel-height-mm, boot-arg native-gop-display-mm=WIDTHxHEIGHT; default piano's
    // 239x163 mm, about 340 dpi at 3200x2136). macOS offers its HiDPI ("looks like" half the pixels) modes by the density these give.
    uint32_t fWidthMM, fHeightMM;
    static constexpr uint32_t kColorID = gopmodes::kColorID, kTimingID = gopmodes::kTimingID;

    bool readFramebuffer();
    bool clean_queue_gated();
    void program_hardware_gated();
    struct FrameStats;
    void sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width, uint64_t height,
                   FrameStats &stats, bool thumb);
    void logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh);
    void copyLoop();
    static void copyThreadMain(void *, wait_result_t);
    struct BandWork;
    struct BandWorker;
    static void copyBandThreadMain(void *, wait_result_t);
    void composeBands(BandWorker &);
    const uint8_t *surfaceBytes(IOSurface *, IOMemoryDescriptor *, bool *cached);
    void releaseSurfaceMaps();
    void stopCopies();
    // The composition (GopCompose.h): the jobs the swaps and the refresh ticks hand the copy thread, what it draws.
    struct Mapped {                   // a surface opened for one job
        IOMemoryDescriptor *memory;   // prepared while its map is kept (SurfaceMap)
        bool cached;
    };
    bool openSource(IOSurface *, gopcompose::RowSource *, Mapped *, bool base);
    bool ensureBuffers();
    struct ScaledCopy {
        pianodpu::overlay::BaseSize size;
        uint32_t stride;
        uint8_t *pixels;
    };
    enum class ScaledResult { fallback, shown, retry };
    ScaledResult runScaledJob(const Job &);
    uint32_t callScaler(pianodpu::overlay::BaseSize, uint32_t stride, uintptr_t kind);
    bool restoreScaled();
    bool watchPresentation();
    static void scalerEvent(OSObject *, IOInterruptEventSource *, int);
    IOReturn scaleRecovery(PianoDpuScaleRecovery);
    bool runNativeRecovery(const Job &, bool retired);
    void markScaleTerminal();
    void finishScaleQuarantine();
    bool runJob(const Job &, bool retired, bool covered, bool *flipped, bool *shown);
    gopgpu::Frame gpuCopySource(IOSurface *);
    bool overlayOf(IOSurface *, int32_t x, int32_t y, gopcompose::Overlay *);
    bool compose(const gopcompose::Plan &, const Job &, IOSurface *base, IOSurface *cursor, const gopcompose::Overlay &,
                 const Rect &onPanel, bool *complete = nullptr, const ScaledCopy *scaled = nullptr, bool recovering = false,
                 bool *frameCopied = nullptr);
    void auditDamage(const gopcompose::Plan &, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow);
    void queueRefresh(Job, bool nativeRecovery = false);
    static void retainJob(const Job &);
    static void releaseJob(const Job &);
    void noteLayers(const gopcompose::SwapLayers &, uint32_t swapID);
    static void jobDoneAction(OSObject *, IOInterruptEventSource *, int);
    bool createDisplayAttributes();
    bool publishLayerLimit(unsigned count);
    void drawBars();
    static void vblFired(OSObject *, IOTimerEventSource *);
    // K11 #6 (audit #37/#38): the DPU's vsync (PianoDpu's SPI 83 line) as the tick source instead of the software vblank
    // timer, where its interrupt is live. The provider-less source is triggered by PianoDpu's handler per armed INTF
    // vsync (PianoDpuVblank, PianoDpuFlipClient.h): the panel's instance arms INTF1's bit (its tick), the DP head's
    // INTF0's (its head poll). fVBL stays as the bounded leash (2.5 frames while a tick is due; the DP head 250 ms):
    // three leash fires without a vsync in between send this instance back to the pure timer for the boot
    // (native-gop-display-vblank-irq=0 never arms it).
    void vblankTick(bool fromIrq);
    static void vblankIrqFired(OSObject *, IOInterruptEventSource *, int);
    bool vblankArm(bool arm);
    bool vblankReady() const
    {
        return fVblankArg && !fVblankDead && fVblankIrq && !(fExternal && !fPhysical) && !softwarePaced();
    }
    IOInterruptEventSource *fVblankIrq = nullptr;
    IOService *fDpuVblank = nullptr;
    const OSSymbol *fDpuVblankSymbol = nullptr;
    uint32_t fVblankArg = 1;
    bool fVblankDead = false;      // this instance's miss guard retired the client: the timers from then on
    bool fVblankArmed = false;     // the client is armed at PianoDpu
    uint32_t fVblankMisses = 0;    // leash fires without a vsync in between
    uint64_t fVblankIrqTicks = 0;
    gopmodes::PresentationPace fPresentationPace;   // family work loop
    bool fTimedPresent = false, fTimedEstimate = false;
    bool timedVblankEligible() const;
    uint64_t fTimedVblankStamp = 0;   // optional ISR output, read atomically on the work loop
    uint64_t fTimedPeriod = 0, fTimedHorizon = 0;
    goptimed::VblankPhase fTimedPhase;
    uint64_t fTimedEvaluated = 0, fTimedDeferred = 0, fTimedEscapes = 0, fTimedEstimates = 0;
    bool deferTimedPresent(IOMFBSwapIORequest *);

    struct SwapInfo {   // IOMobileFramebufferLegacy::SwapInfoBlob as AppleParavirtDisplay fills it (48 bytes)
        uint32_t swapID;
        uint64_t words[5];
    };
    static_assert(sizeof(SwapInfo) == 48, "IOMobileFramebufferLegacy::SwapInfoBlob");
    static constexpr unsigned kSwapInfoRing = 6;

    PE_Video fVideo;
    uint64_t fVideoPhys;
    IOMemoryMap *fScanoutMap;
    uint8_t *fScanout;
    bool fShotEnabled, fShotRegistered, fShotDiagnostics;
    bool fGpuScanoutGeometry = false;
    bool fGpuPresenterActive = false;
    gopshot::CaptureState fCapture;   // fCopyLock
    gopshot::BusyCounts fShotBusy;
    struct sysctl_oid fShotOid;
    void registerShot();
    static int shotSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *);
    static int shotRead(void *, const OSObject *, IOMemoryMap *, uint64_t, uint32_t);
    int shotCheckLocked(uint64_t epoch) const;
    gopcompose::Tables *fTables;   // the 'RGhA' and 'b3a8' conversions, made with the row buffers
    uint8_t *fRow;            // one source row ('RGhA': 8 bytes a pixel)
    uint32_t *fLine;          // one composed row, written to the scanout at once (it is write-combined)
    uint32_t *fOverlayRow;    // the cursor's part of a row
    uint64_t fRowBytes;
    IOTimerEventSource *fVBL;
    DisplayColorRemapMode fColorRemapMode;
    uint32_t fSurfaceFormat;
    bool fDisplayOn;
    uint64_t fFrames;
    // Each new combination of layers, and each new kind of layer (its index, size and format, or off), logged once.
    struct LayerKind {
        uint32_t layer, width, height, format;
        bool off;
    };
    static constexpr unsigned kLayerKinds = 32;
    LayerKind fKinds[kLayerKinds];
    unsigned fKindCount;
    uint32_t fMasksSeen;
    // What the last new frame copied to the panel looked like, from every 4th pixel of every 4th row of the copied (BGRA) rows, in any
    // source format: the share of non-black pixels in per mille, the mean colour and the centre pixel (0xRRGGBB).
    struct FrameStats {
        uint64_t samples, lit, raw, red, green, blue;
        uint32_t centre;
    };
    uint64_t fLastLitPerMille, fLastMean, fLastCenter;
    // The boot-time timeline (docs/boot-time.md section 10): the uptime of WindowServer's first frame and of the first frame copied
    // at least half lit (the login window), each logged once with its uptime in ms.
    uint64_t fFirstFrameMs = 0;
    bool fFirstLitLogged = false;
    // The thumbnail (boot-arg native-gop-display-thumb=SECONDS, default 30, 0 off): a coarse picture of a frame as copied, logged on the
    // first frame and then every period, so a run without a camera shows what the panel showed. kThumbCols x kThumbRows cells, each the
    // mean luminance of its samples, as one of kThumbRamp's characters.
    static constexpr unsigned kThumbCols = 80, kThumbRows = 27, kSampleStep = 4;
    uint32_t fThumbPeriod;
    uint32_t fThumbLimit, fThumbsTaken;   // boot-arg native-gop-display-thumbs=N: at most N a boot (default 3, 0: no limit)
    uint64_t fThumbNext;              // mach time the next thumbnail is due (0: on the next new frame)
    volatile bool fThumbRequested;    // a refresh copy was asked for to take it (a static screen has no new frames)
    uint32_t *fThumbLuma, *fThumbCount;
    uint64_t fTicks, fDropped, fReported;
    uint64_t fWaitFailures, fWaitReleased;
    uint64_t fCopies, fCopyNs, fCopyMaxNs, fReadNs, fConvertNs, fWriteNs, fPrepareNs;
    // The family's queue after each swap_begin_gated (a VBL tick, a submission, a deferred completion; GopCompose.h queueTick):
    // fStalled ("ticks stalled"), a swap queued while none is current, which nothing in progress will program (0 expected, as in every
    // log before 2026-11-12); fBehind (per period), a swap queued behind one that waits for its copy (native-gop-display-defer's
    // back-pressure: WindowServer swapping faster than the copies go). Until 2026-11-12 one counter was both: with the deferred
    // completions it climbed in every animation and looked like a stall (queue6's images, 114-400 a boot).
    uint64_t fSubmitted, fStalled, fBehind;
    gopsubmit::SubmitTimes fSubmitTimes;   // submit entry to matching PROGRAM
    // piano-dpu-pipeline=1 (GopSwapTickets.h): a queued swap's GPU sequence is read when the swap is first seen, not when it is
    // PROGRAMmed. The family's gate owns all of it except fPipelineUse (atomic; machdep.piano_dpu_pipeline, the live off-control).
    gopticket::Table fTickets;
    gopticket::Stats fTicketsReported;
    bool fPipeline = false;
    uint32_t fPipelineUse = 0;
    struct sysctl_oid fPipelineOid = {};
    void observeTickets();
    uint64_t fSubmitMatches, fSubmitMisses, fSubmitNs, fSubmitMaxNs;
    uint64_t fLastFrameTime, fSecondStart, fSecondFrames, fPeakFps;
    uint64_t fCopyRequestTime, fWakeMaxNs, fWakeLate, fVBLDue, fVBLLateMaxNs, fVBLLate;
    // The kernel mappings of the last surfaces copied (WindowServer swaps a few framebuffers in turn). Since 2026-11-12 a surface's
    // memory is prepared once, when it is mapped, and completed when its map is dropped (it was prepared and completed around every
    // job: the ~300 us "prepare" of each copy, which would be most of a small damage copy's cost).
    struct SurfaceMap {
        IOSurface *surface;   // retained while mapped
        IOMemoryMap *map;
        uint64_t used;
    };
    static void dropSurfaceMap(SurfaceMap &);
    static constexpr unsigned kSurfaceMaps = 8;   // the frames and the cursor's images
    SurfaceMap fSurfaceMaps[kSurfaceMaps];
    uint64_t fSurfaceMapClock;
    // The copies run on a thread of their own, so the command gate WindowServer swaps through is never held for a copy. The thread
    // draws the newest state asked for (GopCompose.h's slot: the jobs it had no time for are merged into the next). A swap completes
    // at once, unless the copy thread is reading a surface the swap takes off the screen (native-gop-display-defer, default 1): then
    // once that read is done, from the work loop (fJobDone). Flip mode: once the swap's own job is done.
    IOLock *fCopyLock;
    gopcompose::Slot fSlot;           // fCopyLock: the waiting job (its base and overlay retained)
    gopcompose::Busy fBusy;           // fCopyLock: the job the thread draws
    uint64_t fDoneSerial;             // fCopyLock: the last job done
    uint64_t fWaitSerial;             // fCopyLock: the job the waiting swap needs done (0: none waits)
    bool fCopyStop, fCopyThreadDone;
    uint64_t fCopiesSkipped;
    gopcompose::Pipeline fPipe;       // the work loop's: the layers (their surfaces retained), the refresh countdown
    gopcompose::PanelState fPanel;    // the copy thread's: what the panel shows
    bool fPanelNeedsFull = false;     // fCopyLock: a power edge invalidated GOP damage history
    uint32_t fDefer;                  // gopcompose::DeferMode
    uint32_t fRefreshPolicy;          // gopcompose::RefreshPolicy (native-gop-display-refresh)
    uint32_t fCursorMode;             // native-gop-display-cursor: 0 layer 1 not drawn, 1 its glyph rectangle, 2 the whole surface
    IOInterruptEventSource *fJobDone; // the copy thread -> the work loop: the job a swap waits for is done
    IOMFBSwapIORequest *fWaitingSwap; // the current swap while it waits
    volatile bool fLastFlipped;       // the job the swap waited for was flipped (flip mode)
    bool fFrameCovered;               // copy thread: the last frame's copy waited for its fence and saw it retired
    bool fNeedFenced;                 // copy thread: the fence the panel's state needs (the newest swap job's), when it has one
    uint32_t fNeedFence;
    volatile bool fUnfinished;        // copy thread -> work loop: a swap's job was left undrawn (its fence had not passed): retry
    volatile uint64_t fAbortSerial;   // work loop -> copy thread: the refresh with this serial stops at its next row
    uint64_t fUnfinishedJobs, fRetries, fRefreshAborts;
    uint64_t fDeferred, fDeferNs, fDeferMaxNs, fDeferStart;
    uint64_t fCursorJobs, fCursorNs, fCursorMaxNs, fCursorForced;
    uint64_t fPlaneSwaps, fPlaneMoves, fPlaneRefusals[unsigned(PianoDpuCursorResult::count)];
    uint64_t fPlaneSurfaceChanges, fPlaneSeedChanges;
    uint32_t fPlaneCacheMode;
    bool fCursorPlaneShown; // the worker's latest cursor presentation
    bool fCursorDisplayOff; // power publication also covers boots without panel sleep
    int32_t fCursorX, fCursorY;       // copy thread: where the cursor was drawn last (its layer origin)
    uint32_t fCursorLogs;
    uint32_t fGlyphW, fGlyphH;        // copy thread: the cursor surface's size last logged
    Rect fGlyphLogged;
    // The GPU's fence rule (PianoA830, docs/drivers/gpu.md): WindowServer swaps a frame when its command buffer is scheduled, not when
    // the GPU finished it, and the family's IOSurface fences do not see the A830's work. So a swap records the newest fence the GPU
    // had handed out when it was programmed, and its worker first waits until the GPU retired that fence.
    // PianoA830's registered service is found by class and asked with callPlatformFunction("native-adreno-fences"),
    // so neither kext links against the other; without it, or with boot-arg native-gop-display-gpu-fence=0, nothing waits.
    // Since 2026-11-12 a frame the GPU has not finished is never copied (50 ms before, then copied anyway: the login's white bands):
    // native-gop-display-gpu-fence-ms (default 1000, 10..10000) is only the hang guard; a job whose wait hits it is left undrawn (the
    // previous frame stays), its swap completes, and the ticks retry until the GPU retired the fence (GopCompose.h verdict).
    uint32_t fGpuFenceWaitMs;
    bool fGpuFences;
    IOService *fGpu;                  // retained once found (written once, by the swap path)
    const OSSymbol *fGpuFenceSymbol;
    const OSSymbol *fGpuFenceEventSymbol = nullptr;   // gpu-gap A: the fence wait on PianoA830's completion event
    uint64_t fGpuLookupNext;          // mach time of the next lookup while none was found
    uint64_t fGpuWaits, fGpuWaitNs, fGpuWaitMaxNs, fGpuTimeouts;
    uint64_t fGpuEventWakes, fGpuSliceWakes;   // fences retired on an event or observed by a safety poll
    uint32_t fGpuFencePollMode = gopfence::Unavailable;  // atomic, sampled once per wait
    struct sysctl_oid fGpuFencePollOid = {};
    // native-gop-display-late-boost=MHZ (default 0: off; machdep.native_gop_late_boost, root, 0 or 222..1100): GopLateBoost.h. A fence
    // wait that makes a 120 Hz swap miss its latch asks PianoA830's "piano-gpu-boost" for a floor of MHZ (needs piano-gpu-boost=1
    // there; every ceiling still wins). The state and the counters belong to the display worker; the period line reads them.
    uint32_t fLateBoostMhz = 0;       // atomic
    bool fLateBoostRegistered = false, fLateBoostUnsupported = false;
    struct sysctl_oid fLateBoostOid = {};
    const OSSymbol *fGpuBoostSymbol = nullptr;
    goplateboost::State fLateBoost;
    uint64_t fLateBoostSent = 0, fLateBoostRefused = 0, fLateBoostFailed = 0, fLateBoostLogged = 0;
    void lateBoost(IOService *gpu, uint64_t waitedNs, bool retired);
    // native-gop-display-frame-info=1|2 (default 0: off; GopFrameInfo.h): the frame-info schema and, per new-surface flip, the
    // time of its latch as the display worker saw it (1: continuous clock, 2: absolute clock), moved by
    // machdep.native_gop_frame_info_phase_us, so that WindowServer's heartbeat timers lock to the panel instead of free-running.
    uint32_t fFrameInfoMode = gopframeinfo::kOff;   // fixed before the service registers
    int32_t fFrameInfoPhaseUs = gopframeinfo::kPhaseDefaultUs;   // atomic
    // machdep.native_gop_frame_info_send (0|1, atomic; boot arg native-gop-display-frame-info-send, default 1): 0 sends no time, the
    // heartbeat free-runs as without the arg (the same boot's off-control); GopFrameInfo.h validSend.
    uint32_t fFrameInfoSend = 1;
    bool fFrameInfoRegistered = false;
    bool fRelbufInfo = false;                     // fixed before hotplug, true once SupportRelbufInfoCb is published
    struct sysctl_oid fFrameInfoOid = {}, fFrameInfoSendOid = {};
    uint64_t fFrameInfoFlipTime = 0;                // display worker: the clock right after this job's flip latched, 0 none
    uint64_t fRelbufInfoLatch = 0;                  // display worker: the same flip, on the absolute clock without phase adjustment
    gopframeinfo::Completion fFrameInfoJob;         // fCopyLock
    gopframeinfo::Pending fFrameInfoPending;        // work loop
    IOMFBSwapIORequest *fRelbufInfoSwap = nullptr;   // work loop: one release-buffer callback during this swap's retirement
    gopframeinfo::Stats fFrameInfoStats;            // work loop (queries: atomic)
    uint64_t fFrameInfoLogged = 0;
    struct FencePollTiming {
        uint64_t waits = 0, sleeps = 0, sleepNs = 0, lateSleeps = 0;
    } fFencePollTiming[2];  // legacy and deadline statistics, under fCopyLock
    // The display power for other drivers (docs/policy.md 5.6): every power change call publishes "piano-display-power" (boolean),
    // and a change of it is messaged to the interested clients (kIOMessageServicePropertyChange, the property's name), always.
    // The backlight callout (boot-arg piano-backlight=2 only; without it nothing more runs): each call is then also handed to
    // PianoBacklight (package/PianoBacklight/PianoBacklightClient.h), found by class like the GPU.
    bool fBacklightCallout;
    bool fWakeFrameSync = false;
    IOService *fBacklight;            // retained once found
    bool fPowerPublished, fPowerPublishedOn;   // what "piano-display-power" was last messaged as
    gopcompose::PanelPower fPanelPower;        // under fCopyLock
    uint32_t fPanelSystem, fPanelAPI;          // under fCopyLock: raw states for the backlight
    bool fPanelWantsTouch, fPanelNeedsWake, fPanelBacklightOnly;
    IOService *fPanelTouch;                   // the copy thread's reference for the active touch hold
    // The VBL tick while the display is off (2026-11-12, docs/power.md "Idle wakeups by driver"): it stops once nothing is queued,
    // waiting, refreshed or retried (a submitted swap calls swap_begin_gated anyway, the display's power-on starts it again), instead of
    // 60 wakeups a second for nothing. native-gop-display-vbl=0: the tick runs always, as before.
    bool fVblDarkStop, fVblStopped;
    uint32_t fVblStops;
    // native-gop-display-vbl=2 (the default with damage copies, 2026-11-12): the tick also stops while the display is on and nothing
    // moves (GopCompose.h vblIdleStops); a submitted swap, a deferred completion and the power-on call swap_begin_gated anyway.
    bool fVblIdleStop, fVblIdle;
    uint64_t fIdleStops, fTickRuns, fReportNext, fReportStart;
    // Damage copies (native-gop-display-damage, default 1, 2026-11-12; docs/drivers/native-gop-display.md §5c): a new frame whose
    // swap carries a dirty region (kSwapDirtyRegion) and whose GPU work was fence-covered recomposes only that region and the cursor's
    // rectangles, not 27 MB. After each such frame kAuditPoints panel pixels outside the region are compared with the new frame; one
    // that differs turns damage off for the boot and composes the whole panel at once. The whole panel is composed again at least every
    // native-gop-display-damage-full seconds (default 10, 0 never) while frames come. 0: every frame whole, the tick as before
    // (native-gop-display-vbl=1): the behaviour before 2026-11-12's damage copies.
    uint32_t fDamageMode, fDamageFullS;
    bool fDamageAuditOff;
    uint32_t fAuditState, fDirtyLogs;
    uint64_t fLastFullCompose;
    uint64_t fDirtyFrames, fPeriodFrames, fDirtyFramesAll;   // new frames whose swap named a region / new frames (this period), named (boot)
    uint64_t fDamageCopies, fDamageNs, fDamageMaxNs, fDamagePixels, fDamageNothing, fDamageRefreshes;
    uint64_t fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther;
    uint64_t fAuditSamples, fAuditMismatches;
    bool fAuditFailedNow;                     // copy thread: the job's audit found a pixel the region did not name
    gopcompose::SwapSequence fSequence;       // the swaps programmed, by number: a gap makes the next frame whole
    uint64_t fSwapGaps, fShapeChanges;
    gopcompose::FrameLayout fLastShape = {};
    const IOMemoryDescriptor *fLastFrameMemory = nullptr;   // identity only, for the current layer 0
    int32_t fAuditX, fAuditY;
    uint32_t fAuditShown, fAuditWanted, fAuditBad, fAuditCount;
    void publishDisplayPower(bool on);
    void backlightCallout(bool on);
    // piano-dark-idle (2026-11-29, ../include/PianoDarkIdle.h): the panel's instance owns the display-off mode. darkIdleDark: the
    // display-power message went off; darkIdleLit: the pre-lit point (before PianoDpu's up-switch and the backlight), waits
    // pianodark::kLitWaitMs at most for the drivers' lit reports. Both no-ops on another instance or with nothing armed.
    bool fDarkIdleOwner = false;
    void darkIdleDark();
    void darkIdleLit();
    void setPanelPower(bool on, uintptr_t system, uintptr_t api);
    void swapBrightness(const uint8_t *rec);   // 2026-11-21: the swap's nits to PianoBacklight
    int32_t fSwapNitsLast = -1;
    uint32_t fSwapNitsSent = 0;
    // Zero-copy flips (boot-arg native-gop-display-flip=1, with PianoDpu's piano-dpu=2 piano-dpu-flip=4; docs/drivers/dpu.md §4.1;
    // without the argument nothing of this runs): the copy thread hands a swap's surface, after the GPU fence wait, to PianoDpu's
    // "PianoDpuFlip" (package/PianoDpu/PianoDpuFlipClient.h), found by class like the GPU; refused, it copies the surface as before
    // and asks for the boot framebuffer back. The swap completes only then (native-gop-display-defer=2: on the work loop, fJobDone):
    // the surface it replaces is free once the new one latched. A flipped swap needs no refresh copies (the DPU reads the surface every
    // frame), and the VBL timer runs only while refresh copies or a stalled queue need it. The DPU has no cursor pipe yet: while a
    // cursor is on the panel every frame is composed into the boot framebuffer (and that put back), flips resume once it hides.
    bool fFlipMode;
    // native-gop-display-builtin=1 (default 1 since the 2026-12-01 args governance, =0 turns it off): the panel published as a
    // built-in display ("external" false, as a Mac's internal panel), so System Settings and CGDisplayIsBuiltin call it built-in.
    // WindowServer treats a built-in display differently (CoreBrightness's backlight service, docs/drivers/backlight.md section 5).
    bool fBuiltin;
    IOService *fDpu;                  // retained once found
    const OSSymbol *fDpuFlipSymbol;
    uint64_t fDpuLookupNext;          // mach time of the next lookup while none was found
    uint64_t fFlips, fFlipCopies;
    // The flip-mode report line: at most once a minute unless one of its non-flip counters changed (2026-11-29: every 10 s it
    // pushed the diagnostic lines out of the kernel log ring).
    uint64_t fFlipLogNext, fFlipLogged[8];
    // native-gop-display-flip-lossless=1 (default 1 since the 2026-12-01 args governance, =0 turns it off): an '&BGA' frame (WindowServer's framebuffers on 27.3) is offered to PianoDpu as
    // plain 'BGRA' at its plane 0 (gopcompose::flipLayout); off, PianoDpu refuses it by format and it is copied as before.
    // The switch is also machdep.native_gop_flip_lossless (root writes 0/1, flip mode only): one boot compares copied and flipped frames.
    bool fLosslessLayoutLogged;
    uint64_t fLosslessFlips;
    bool dpuFlip(IOSurface *surface, PianoDpuFlipRequest *request, bool producerComplete = false);
    IOMemoryDescriptor *fillFlip(IOSurface *, PianoDpuFlipRequest &, bool &normalized);
    bool callCursor(PianoDpuCursorRequest &);
    bool clearCursorPlane();
    void cursorRefusal(PianoDpuCursorResult);
    bool runCursorJob(const Job &, IOSurface *, IOSurface *, const gopcompose::Overlay &, const Rect &, bool, bool &);
    bool findFlipService();
    bool fDirectEnabled = false;
    bool fScalerEnabled = false, fScalerGeometryLogged = false; // work loop
    bool fScalerRefusalLogged = false, fScaledPixels = false;  // worker, capture reads pixels flag atomically
    bool fScaleWatching = false, fScaleOfflineAnnounced = false;  // work loop
    IOInterruptEventSource *fScaleEvent = nullptr;
    bool fScaleTerminal = false;  // atomic, worker and work loop
    enum class NativeRecovery { idle, pending, complete } fNativeRecovery = NativeRecovery::idle;  // fCopyLock
    IOMemoryMap *fScaledMap = nullptr;
    uint8_t *fScaledStage = nullptr;   // only for the lease path's producer revalidation
    size_t fScaledStageBytes = 0;
    uint8_t fDirectSlots = 0;                         // work loop, including layers the compositor omits
    // These 6 bytes sit in the padding before fDirectSources: the class is at the 16 KiB kalloc_type limit.
    uint8_t fMaxLayers = 1;                           // IOMFBNumLayers.MaxNumLayers as published (fixed before registration)
    gopcompose::LayerRoles fRoles;                    // work loop: CA's slots -> desktop/cursor (fMaxLayers == 2)
    uint8_t fDirectReadySlots = 0;
    gopcompose::ScanoutSource fDirectSources[2] = {};       // work-loop state for unchanged layers
    OSObject *fDirectSurface = nullptr;               // copy worker, held through the next confirmed latch
    OSObject *fDirectLease = nullptr;                 // copy worker, for retirement even if swaps stop
    const IOMemoryDescriptor *fDirectBacking = nullptr;
    bool fDirectNeedsShadow = false;                   // includes an indeterminate first flip
    bool fDirectAwaitingBase = false;                  // worker, a retired surface cannot feed refresh copies
    bool fDirectMayFetch = false;                     // atomic, including the call before its first latch
    bool fDirectBarrier = false, fDirectBarrierDone = false, fDirectBarrierOK = false;  // fCopyLock
    uint8_t *fDirectShadowPixels = nullptr;           // worker staging, never scanned by the DPU
    uint64_t fDirectShadowSerial = 0;                 // the completed shadow for a job retrying its latch
    uint64_t fDirectLastAttempt = 0;
    uint64_t fDirectClosedThrough = 0;                // atomic, last serial of a closed display client
    uint64_t fDirectHits = 0, fDirectFallbacks = 0;
    uint64_t fDirectRefused[unsigned(gopdirect::Reason::count)] = {};
    uint64_t fDirectDpuRefused[kPianoDpuFlipResults] = {};
    struct sysctl_oid fDirectOid = {};
    void registerDirectStats();
    static int directStats(struct sysctl_oid *, void *, int, struct sysctl_req *);
    uint32_t callDirect(PianoDpuDirectRequest &);
    bool runDirectJob(const Job &, bool retired, bool covered, bool &flipped, bool *shown);
    bool readDirectFence(pianodisplay::Fence &);
    bool directProducerReady(const Job &);
    bool directSourcesCurrent(const Job &);
    bool restoreDirect();
    bool pausePresentation(bool keepParkedOnFailure = false);
    void resumePresentation();
    // The PianoDpu callouts (docs/drivers/dpu.md §4.3-4.5), each off without its boot argument (and then nothing of this runs):
    //   piano-dpu-pcc=1|2       swap_set_color_matrix / set_gamma_table: logged (their raw bytes, B1d-0) and handed to PianoDpu's
    //                           PCC (PianoDpuColorMatrix / PianoDpuGammaTable); 2 also lets PianoDpu read a whole 0xc0c-byte table
    //   piano-dpu-panel=1       each display power change handed to PianoDpu (PianoDpuPanel: the panel's light sleep)
    //   piano-dpu-refresh=auto  each frame shown handed to PianoDpu (PianoDpuSwap: its 60/120 Hz policy)
    //   piano-dpu-modes=120     the idle refresh (PianoDpu DpuIdle.h, switched on by its own argument or sysctl): every submitted swap
    //                           (PianoDpuSwap) and the display power (PianoDpuIdleDisplay: off after the backlight, on before it,
    //                           waiting for 120 Hz); PianoDpu answers Unsupported at once when its idle refresh cannot run
    // The service is found by class like the backlight's (no link dependency), retained once found, in fields of their own.
    static constexpr unsigned kColorFunctions = 16, kGammaWords = 771;
    uint32_t fDpuPcc;
    bool fDpuPanel, fDpuSwaps, fDpuIdle;
    IOService *fDpuSlices;            // retained once found (the flip's fDpu is the copy thread's)
    const OSSymbol *fDpuSwapSymbol, *fDpuIdleDisplaySymbol;
    void dpuIdleDisplay(bool on);
    uint64_t fDpuSlicesLookupNext;
    uint32_t fColorCalls, fColorChanges, fColorSeen, fGammaCalls, fGammaChanges, fGammaHash;
    uint32_t fColorFunction[kColorFunctions];
    uint64_t fColorLast[kColorFunctions][9];
    // The ICC blocks (piano-dpu-pcc, GopColorBlock.h): set_block 0x33 / 0x34 decoded and handed to PianoDpu's PCC, the last
    // accepted payload of each kept for get_block. [0] the 0x40-byte matrix, [1] the 0x290-byte curve; fCopyLock covers them.
    // The payloads live on the heap (the fTables pattern): in-class they push sizeof(NativeGopDisplay) past the pinned
    // kernel's KALLOC_SAFE_ALLOC_SIZE (kalloc.h's _Static_assert in KALLOC_TYPE_DEFINE) and the kext does not compile.
    struct BlockState {
        uint8_t raw[2][gopblock::kCurvePayloadLen] = {};
        bool set[2] = {};
        uint32_t calls, changes[2], hash[2];
    };
    BlockState *fBlocks = nullptr;    // IOMalloc'd under fCopyLock at the first accepted set_block, IOFree'd in stop
    // native-gop-display-color-log=1 (default 0; GopColorLog.h): set_matrix / setBrightnessCorrection logged, then answered as the
    // family answers them (kIOReturnUnsupported): B1 milestone 1 records what Night Shift really sends before anything is applied.
    bool fColorLog, fDpuNightShift;
    int fNightShiftPower = -1;        // last power state accepted by the slice worker
    uint32_t fMatrixCalls, fMatrixChanges, fMatrixHash, fCorrectionCalls, fCorrectionChanges, fCorrectionLast;
    IOService *dpuService(bool now);
    IOReturn nightShiftCall(const char *name, void *value = nullptr);
    // The copy's cost (boot-arg native-gop-display-copy=BITS, default 0: nothing of this runs). A copy is ~20-39 ms for 3200x2136
    // BGRA, most of it reading the surface (uncached).
    //   bit 0: (since 2026-11-12 the default, native-gop-display-refresh=1) a frame whose copy waited for the GPU's fence and saw it
    //          retired needs no refresh copies but the last (tick 30); with native-gop-display-refresh=2 it brings that back
    //   bit 1: surfaces mapped cacheable, the rows each job reads cleaned and invalidated by VA (DC CIVAC) after the fence wait and
    //          before the read, so the read streams through the cache instead of single uncached loads
    static constexpr uint32_t kCopyFencedRefresh = 1, kCopyCachedRead = 2;
    uint32_t fCopyMode;
    uint32_t fCopyThreads = gopcopy::kMaxWorkers;
    bool fCopyThreadsSysctl = false;
    // native-gop-display-copy-ab=1 (2026-11-14, one-boot A/B of copy mode bit 1): every report period the work loop asks for the
    // other read mode (fCopyModeWanted), the copy thread takes it before its next job (its surface maps let go, so the next jobs map
    // them again the new way), and each whole-frame copy's read time is counted by the mode it really used (fAbReads/fAbReadNs:
    // [0] uncached, [1] cached), printed in the period line.
    bool fCopyAB = false;
    volatile uint32_t fCopyModeWanted = 0;
    uint64_t fAbReads[2] = {}, fAbReadNs[2] = {}, fAbCopyNs[2] = {}, fAbSwitches = 0;
    bool fCachedMapRefused;
    // Surface maps (surfaceBytes, all boot): prepared read-only because their own direction was refused; not prepared or not mapped
    // (each such frame reads black: its "cannot map" line).
    uint64_t fReadOnlyPrepares = 0, fMapFailures = 0;
    uint64_t fRefreshSkipped, fInvalidateNs, fInvalidates;
    bool gpuFence(uint32_t *fence, pianodisplay::Fence *direct = nullptr);
    bool waitGpuFence(uint32_t fence, bool *answered);
    bool gpuRetired(uint32_t fence);
    gopswapinfo::Ring<SwapInfo, kSwapInfoRing> fSwapInfo;
    bool fSwapInfoHoldEnabled = false;
    void flushSwapInfo_gated();
    // The frame on screen (fPipe's layer 0) is composed again on a few ticks after its swap (1, 2, 4, 8, 16, 30): a renderer that
    // swapped before its work was done (a GPU) is shown complete once it finishes. Only while the family keeps it on screen (it does
    // not hand a surface on a layer back to WindowServer); a frame whose fence wait saw the GPU done needs only the last.
    // D6 (docs/drivers/displayport.md, package/PianoDp/DpFake.h): the second instance, matched by the personality whose
    // NativeGopDisplayRole is "piano-dp-fake". It has no framebuffer: a RAM surface stands in (its copies and thumbnails go there,
    // nothing scans it out), none of the panel's callouts run (backlight, PianoDpu), and it starts disconnected until the plug
    // schedule connects it (connected from the start with piano-dp-fake-boot=1). Its VBL timer stops while it is disconnected.
    bool fExternal;
    bool fPhysical = false, fDpVblank = false;
    unsigned fDpPitch = 96;           // published with the physical display attributes
    uint64_t fDpGeneration = 0;       // published by the work loop, read by the compositor
    uint64_t fDpLatchedGeneration = 0; // fCopyLock, with fDoneSerial
    gopdp::HeadState fDpState;
    pianodpd::Head fDpMode;
    IOService *fDpPort = nullptr;     // copy worker
    void pollDpHead();
    bool removeDpHead();
    bool installDpHead(const pianodpd::Head &);
    bool runDpJob(const Job &, bool retired);
    void finishWaitingSwap(bool shown);
    void completeDisplaySwap_gated(IOMFBSwapIORequest *swap);
    IOReturn queryDpHead(pianodpd::Request &);
    uint64_t dpGeneration() const { return __atomic_load_n(&fDpGeneration, __ATOMIC_ACQUIRE); }
    bool fPlugged;                    // its hot-plug state as last notified
    pianodp::FakeConfig fFake;
    uint32_t fPlugStep;               // the next step of the schedule
    IOBufferMemoryDescriptor *fRamSurface;
    IOTimerEventSource *fPlugTimer;
    const char *logTag() const {return fExternal ? "-ext" : "";}
    bool setupRamSurface();
    static void plugFired(OSObject *, IOTimerEventSource *);
    uint64_t fWakeFrameAt = 0, fWakeFrameOffAt = 0;
};

OSDefineMetaClassAndStructors(NativeGopDisplay, IOMobileFramebufferLegacy)

// machdep.native_gop_flip_lossless: the '&BGA' plane-0 flip switch at run time (seeded from native-gop-display-flip-lossless,
// registered once, in flip mode only; by hand: sudo sysctl machdep.native_gop_flip_lossless=0|1). Filled in at run time like
// PianoPolicy's: an OID's parent and handler are signed pointers on arm64e.
namespace {
volatile uint32_t gFlipLossless;
struct sysctl_oid gOidFlipLossless;
bool gOidFlipLosslessRegistered;

int sysctlFlipLossless(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int v = int(__atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oidp, &v, 0, req);
    if (err || !req->newptr)
        return err;
    __atomic_store_n(&gFlipLossless, v ? 1u : 0u, __ATOMIC_RELEASE);
    IOLog("NativeGopDisplay: flip mode: '&BGA' plane-0 flips %s (machdep.native_gop_flip_lossless=%d)\n", v ? "on" : "off", v ? 1 : 0);
    return 0;
}
}  // namespace

SYSCTL_DECL(_machdep);

namespace {
uint32_t gCursorPlane;
IOLock *gCursorPlaneLock;
struct sysctl_oid gCursorPlaneOid;

bool cursorPlaneEnabled()
{
    return __atomic_load_n(&gCursorPlane, __ATOMIC_ACQUIRE) != 0;
}

IOReturn sendCursor(IOService *dpu, PianoDpuCursorRequest &cursor)
{
    cursor.frame.size = sizeof cursor;
    cursor.frame.version = kPianoDpuCursorVersion;
    return dpu->callPlatformFunction(kPianoDpuFlipFunction, false, &cursor,
                                     reinterpret_cast<void *>(kPianoDpuFlipCursor), nullptr, nullptr);
}

int cursorPlaneSysctl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    if (req->newptr && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
    int value = cursorPlaneEnabled();
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr) return err;
    if (value != 0 && value != 1) return EINVAL;
    IOLockLock(gCursorPlaneLock);
    if (!value && cursorPlaneEnabled()) {
        auto *match = IOService::serviceMatching(kPianoDpuServiceClass);
        auto *dpu = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (dpu) {
            PianoDpuCursorRequest clear{};
            clear.op = PianoDpuCursorOp::clear;
            const auto status = sendCursor(dpu, clear);
            dpu->release();
            if (status != kIOReturnSuccess && status != kIOReturnUnsupported) {
                __atomic_store_n(&gCursorPlane, 0u, __ATOMIC_RELEASE);
                IOLockUnlock(gCursorPlaneLock);
                return EIO;
            }
        }
    }
    __atomic_store_n(&gCursorPlane, uint32_t(value), __ATOMIC_RELEASE);
    IOLockUnlock(gCursorPlaneLock);
    return 0;
}

void registerCursorPlaneSysctl()
{
    if (gCursorPlaneLock) return;
    gCursorPlaneLock = IOLockAlloc();
    if (!gCursorPlaneLock) return;
    unsigned value = 1;
    PE_parse_boot_argn(kPianoDpuCursorSwitch, &value, sizeof value);
    __atomic_store_n(&gCursorPlane, value == 1 ? 1u : 0u, __ATOMIC_RELEASE);
    auto &o = gCursorPlaneOid;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_name = kPianoDpuCursorSwitch;
    o.oid_handler = cursorPlaneSysctl;
    o.oid_fmt = "I";
    o.oid_descr = "NativeGopDisplay DMA4 cursor (1) or software composition (0)";
    o.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&o);
}
} // namespace

static void registerFlipLosslessSysctl()
{
    if (gOidFlipLosslessRegistered)
        return;
    gOidFlipLosslessRegistered = true;
    struct sysctl_oid &o = gOidFlipLossless;
    o.oid_parent = &sysctl__machdep_children;
    o.oid_number = OID_AUTO;
    o.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    o.oid_arg1 = nullptr;
    o.oid_arg2 = 0;
    o.oid_name = "native_gop_flip_lossless";
    o.oid_handler = sysctlFlipLossless;
    o.oid_fmt = "I";
    o.oid_descr = "NativeGopDisplay: '&BGA' frames flipped from plane 0 (1) or copied (0)";
    o.oid_version = SYSCTL_OID_VERSION;
    o.oid_refcnt = 0;
    sysctl_register_oid(&o);
}

static int gpuFenceDeadlineSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *mode = static_cast<uint32_t *>(arg);
    int value = __atomic_load_n(mode, __ATOMIC_ACQUIRE) == gopfence::Deadline;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    __atomic_store_n(mode, value == 1 ? gopfence::Deadline : gopfence::Legacy, __ATOMIC_RELEASE);
    return 0;
}

static int flagSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *use = static_cast<uint32_t *>(arg);
    int value = __atomic_load_n(use, __ATOMIC_ACQUIRE) != 0;
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value != 0 && value != 1)
        return EINVAL;
    __atomic_store_n(use, uint32_t(value), __ATOMIC_RELEASE);
    return 0;
}

// One internal panel uses the watch. Keep its control outside the framebuffer's typed allocation.
static uint32_t gGpuFenceWatch;
static struct sysctl_oid gGpuFenceWatchOid;
static uint64_t gGpuWatchWakes, gGpuWatchTimeouts;

static inline uint64_t ticketNowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

static int frameInfoPhaseSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *phase = static_cast<int32_t *>(arg);
    int value = __atomic_load_n(phase, __ATOMIC_ACQUIRE);
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (!gopframeinfo::validPhaseUs(value))
        return EINVAL;
    __atomic_store_n(phase, value, __ATOMIC_RELEASE);
    return 0;
}

static int frameInfoSendSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *send = static_cast<uint32_t *>(arg);
    int value = static_cast<int>(__atomic_load_n(send, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (!gopframeinfo::validSend(value))
        return EINVAL;
    const uint32_t before = __atomic_exchange_n(send, static_cast<uint32_t>(value), __ATOMIC_ACQ_REL);
    if (before != static_cast<uint32_t>(value))
        IOLog("NativeGopDisplay: frame info: machdep.native_gop_frame_info_send %u -> %d (%s)\n", before, value,
               value ? "each new-surface flip reports its latch" : "no time sent: the heartbeat free-runs");
    return 0;
}

static int lateBoostSysctl(struct sysctl_oid *oid, void *arg, int, struct sysctl_req *req)
{
    auto *mhz = static_cast<uint32_t *>(arg);
    int value = static_cast<int>(__atomic_load_n(mhz, __ATOMIC_ACQUIRE));
    const int err = sysctl_handle_int(oid, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (value < 0 || !goplateboost::validMhz(static_cast<uint32_t>(value)))
        return EINVAL;
    __atomic_store_n(mhz, static_cast<uint32_t>(value), __ATOMIC_RELEASE);
    return 0;
}

static IOPMPowerState gPowerStates[2] = {   // AppleParavirtDisplay's gPowerState
    {1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0},
    {1, kIOPMDeviceUsable, kIOPMPowerOn, kIOPMPowerOn, 0, 0, 0, 0, 0, 0, 0, 0},
};

// The ADT node under the nub (the AppleParavirtGPU nub is the provider, its provider the /arm-io node).
static IORegistryEntry *adtNode(IOService *provider)
{
    return provider ? provider->getProvider() : nullptr;
}

static bool adtNumber(IORegistryEntry *node, const char *key, uint64_t *value)
{
    OSData *data = node ? OSDynamicCast(OSData, node->getProperty(key)) : nullptr;
    if (!data || (data->getLength() != 4 && data->getLength() != 8))
        return false;
    *value = data->getLength() == 4 ? *static_cast<const uint32_t *>(data->getBytesNoCopy())
                                    : *static_cast<const uint64_t *>(data->getBytesNoCopy());
    return true;
}

// D6's boot arguments as one configuration (package/PianoDp/DpFake.h): armed only with piano-dp >= 1 and piano-dp-fake=S or
// piano-dp-fake-boot=1.
static bool physicalDpFromBootArgs()
{
    return NATIVE_GOP_IOMFB_ABI == 2 && pianodpd::streamProfile([](const char *key, uint32_t fallback) {
        uint32_t value = fallback;
        return PE_parse_boot_argn(key, &value, sizeof(value)) ? value : fallback;
    }) == pianodpd::Stream::desktop;
}

static pianodp::FakeConfig fakeFromBootArgs()
{
    pianodp::FakeArgs a;
    a.dp = pianoboot::kDefaultDpLevel;
    PE_parse_boot_argn("piano-dp", &a.dp, sizeof(a.dp));
    PE_parse_boot_argn("piano-dp-fake", &a.plug, sizeof(a.plug));
    PE_parse_boot_argn("piano-dp-fake-boot", &a.boot, sizeof(a.boot));
    PE_parse_boot_argn("piano-dp-fake-unplug", &a.unplug, sizeof(a.unplug));
    PE_parse_boot_argn("piano-dp-fake-cycles", &a.cycles, sizeof(a.cycles));
    PE_parse_boot_argn("piano-dp-fake-primary", &a.primary, sizeof(a.primary));
    char mode[32] = {}, mm[32] = {};
    if (PE_parse_boot_arg_str("piano-dp-fake-mode", mode, sizeof(mode)))
        a.mode = mode;
    if (PE_parse_boot_arg_str("piano-dp-fake-mm", mm, sizeof(mm)))
        a.mm = mm;
    return pianodp::fakeConfig(a);
}

// Whether this display takes the nub: the ADT node's native-gop-display marker (configs/k27-gop-display.toml, only in the ADT made with
// make-piano-adt.py --gop-display) says yes, boot-arg native-gop-display overrides it (0: leave the nub to another display driver,
// 1: take it), and never when an /arm-io/virtio-gpu exists.
IOService *NativeGopDisplay::probe(IOService *provider, SInt32 *score)
{
    // D6's personality (NativeGopDisplayExternal) is probed on every boot: silent and refused without its arguments.
    OSString *role = OSDynamicCast(OSString, getProperty("NativeGopDisplayRole"));
    fPhysical = role && role->isEqualTo("piano-dp-physical");
    fExternal = fPhysical || (role && role->isEqualTo("piano-dp-fake"));
    if (fPhysical) {
        if (!physicalDpFromBootArgs())
            return nullptr;
        fFake.width = pianodp::kTest1080p60.horizontal.active;
        fFake.height = pianodp::kTest1080p60.vertical.active;
        fFake.hz = 60;
    } else if (fExternal) {
        fFake = fakeFromBootArgs();
        if (!fFake.armed)
            return nullptr;
    }
    IORegistryEntry *node = adtNode(provider);
    uint64_t marker = 0;
    unsigned enabled = adtNumber(node, "native-gop-display", &marker) && marker;
    PE_parse_boot_argn("native-gop-display", &enabled, sizeof(enabled));
    IORegistryEntry *virtio = IORegistryEntry::fromPath("/arm-io/virtio-gpu", gIODTPlane);
    const char *refusal = virtio ? "a virtio-gpu is present (the VM): DroidVMDisplay's display takes the nub"
                        : !enabled ? (marker ? "off (boot-arg native-gop-display=0): DroidVMDisplay's display takes the nub"
                                             : "the nub's ADT node is not marked native-gop-display: DroidVMDisplay's display takes the nub")
                        : nullptr;
    OSSafeReleaseNULL(virtio);
    GOPLOG("probe on %s (ADT %s): %s\n", provider ? provider->getName() : "?", node ? node->getName() : "?",
          refusal ? refusal : "taking it");
    if (refusal)
        return nullptr;
    return IOMobileFramebufferLegacy::probe(provider, score);
}

// The boot framebuffer: PE_state.video (DarwinBoot's boot_args Video, the GOP). The ADT node may describe it too (framebuffer-*):
// a mismatch is logged, and the ADT's description stands in only when the platform has no console info at all.
bool NativeGopDisplay::readFramebuffer()
{
    IORegistryEntry *node = adtNode(getProvider());
    uint64_t base = 0, width = 0, height = 0, stride = 0, size = 0;
    const bool described = adtNumber(node, "framebuffer-base", &base) && adtNumber(node, "framebuffer-width", &width) &&
                           adtNumber(node, "framebuffer-height", &height) && adtNumber(node, "framebuffer-stride", &stride);
    adtNumber(node, "framebuffer-size", &size);
    memset(&fVideo, 0, sizeof(fVideo));
    if (getPlatform()->getConsoleInfo(&fVideo) == kIOReturnSuccess && fVideo.v_baseAddr) {
        fVideoPhys = fVideo.v_baseAddr & ~3UL;
        GOPLOG("boot framebuffer %#llx %lux%lu row %lu depth %lu\n", fVideoPhys, fVideo.v_width, fVideo.v_height,
              fVideo.v_rowBytes, fVideo.v_depth);
        if (described && (base != fVideoPhys || width != fVideo.v_width || height != fVideo.v_height || stride != fVideo.v_rowBytes))
            GOPLOG("the ADT describes %#llx %llux%llu row %llu instead; the boot framebuffer stands\n", base, width,
                  height, stride);
    } else if (described) {
        GOPLOG("no console info; the ADT's framebuffer %#llx %llux%llu row %llu\n", base, width, height, stride);
        fVideoPhys = base;
        fVideo.v_baseAddr = base;
        fVideo.v_width = width;
        fVideo.v_height = height;
        fVideo.v_rowBytes = stride;
        fVideo.v_depth = 32;
    } else {
        GOPLOG("no boot framebuffer (no console info, no ADT framebuffer-* description)\n");
        return false;
    }
    if (fVideo.v_depth != 32 || !fVideo.v_width || !fVideo.v_height || fVideo.v_width > 16384 || fVideo.v_height > 16384 ||
        fVideo.v_rowBytes < fVideo.v_width * 4 || fVideo.v_rowBytes > UINT64_MAX / fVideo.v_height) {
        GOPLOG("unusable framebuffer: depth %lu, %lux%lu row %lu (needs 32-bit linear)\n", fVideo.v_depth,
              fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes);
        return false;
    }
    if (size && fVideo.v_rowBytes * fVideo.v_height > size)
        GOPLOG("the framebuffer (%lu bytes) is larger than the ADT's region (%llu bytes)\n",
              fVideo.v_rowBytes * fVideo.v_height, size);
    return true;
}

// Eight vertical bars, white yellow cyan green magenta red blue black (boot-arg native-gop-display-bars=1): the channel order checks.
void NativeGopDisplay::drawBars()
{
    static const uint32_t colors[8] = {0xffffffff, 0xffffff00, 0xff00ffff, 0xff00ff00, 0xffff00ff, 0xffff0000, 0xff0000ff, 0xff000000};
    for (unsigned long y = 0; y < fVideo.v_height; y++) {
        auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
        for (unsigned long x = 0; x < fVideo.v_width; x++)
            row[x] = colors[x * 8 / fVideo.v_width];
    }
}

// ---- piano-dark-idle (2026-11-29): the owner's block and sysctls (../include/PianoDarkIdle.h; PianoPowerContract.h pianopower::DarkIdle)
namespace {
pianodark::Block gDarkIdle;              // handed to the drivers by "PianoDarkIdleBlock"; never freed (the panel's instance lives for the boot)
NativeGopDisplay *gDarkIdleService;      // the panel's instance, for the sysctl's messages
struct {
    bool enabled, holding;
    uint64_t held, flushed, dropped, dispatched;
} gSwapInfoStats;   // panel only, written under the framebuffer gate, sampled by the state sysctl
bool gSwapInfoAbiLogged;
struct sysctl_oid gDarkIdleOids[2];
bool gDarkIdleOidsRegistered;
uint32_t gDarkIdleLitLogs;
// The block's clock (the drivers' pianopower::darkIdleNowUs): uptime in microseconds.
uint64_t pianopowerNowUs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

int darkIdleMaskSysctl(struct sysctl_oid *oidp, void *, int, struct sysctl_req *req)
{
    int value = int(pianodark::load(gDarkIdle.mask));
    const int err = sysctl_handle_int(oidp, &value, 0, req);
    if (err || !req->newptr)
        return err;
    if (!kauth_cred_issuser(kauth_cred_get()))
        return EPERM;
    if (value < 0 || value > int(pianodark::kBitsAll))
        return EINVAL;
    const uint32_t old = pianodark::load(gDarkIdle.mask);
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const bool message = pianodark::ownerSetMask(gDarkIdle, uint32_t(value), ns / 1000000);
    IOLog("NativeGopDisplay: machdep.piano_dark_idle=%d (was %u): display %s, bits display %u gpu %u cpu %u pollers %u\n", value, old,
          pianodark::load(gDarkIdle.dark) ? "dark" : "lit", value & 1, (value >> 1) & 1, (value >> 2) & 1, (value >> 3) & 1);
    if (message && gDarkIdleService)
        gDarkIdleService->messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-dark-idle"));
    return 0;
}

int darkIdleStateSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    constexpr size_t kCap = 4096;
    char *text = static_cast<char *>(IOMallocData(kCap));
    if (!text)
        return ENOMEM;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    size_t n = 0;
    if (!pianodark::valid(&gDarkIdle))
        n = size_t(snprintf(text, kCap, "mask=0 owner=absent"));
    else
        n = pianodark::stateLine(gDarkIdle, ns / 1000000, text, kCap);
    pianodark::appendf(text, kCap, n, " swapinfo_abi=%u swapinfo_hold=%u swapinfo_holding=%u swapinfo_held=%llu"
                       " swapinfo_flushed=%llu swapinfo_dropped=%llu swapinfo_dispatched=%llu",
                       unsigned(NATIVE_GOP_IOMFB_ABI), unsigned(__atomic_load_n(&gSwapInfoStats.enabled, __ATOMIC_RELAXED)),
                       unsigned(__atomic_load_n(&gSwapInfoStats.holding, __ATOMIC_RELAXED)),
                       __atomic_load_n(&gSwapInfoStats.held, __ATOMIC_RELAXED), __atomic_load_n(&gSwapInfoStats.flushed, __ATOMIC_RELAXED),
                       __atomic_load_n(&gSwapInfoStats.dropped, __ATOMIC_RELAXED),
                       __atomic_load_n(&gSwapInfoStats.dispatched, __ATOMIC_RELAXED));
    const int err = SYSCTL_OUT(req, text, n + 1);
    IOFreeData(text, kCap);
    return err;
}

void registerDarkIdleSysctls()
{
    if (gDarkIdleOidsRegistered)
        return;
    gDarkIdleOidsRegistered = true;
    struct sysctl_oid &m = gDarkIdleOids[0];
    m.oid_parent = &sysctl__machdep_children;
    m.oid_number = OID_AUTO;
    m.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    m.oid_name = "piano_dark_idle";
    m.oid_handler = darkIdleMaskSysctl;
    m.oid_fmt = "I";
    m.oid_descr = "piano-dark-idle bits (root): 1 display 10 Hz dark, 2 GPU slumber + dark DDR floor, 4 CPU floors/tick, 8 pollers/links; 0 off";
    m.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&m);
    struct sysctl_oid &s = gDarkIdleOids[1];
    s.oid_parent = &sysctl__machdep_children;
    s.oid_number = OID_AUTO;
    s.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    s.oid_name = "piano_dark_idle_state";
    s.oid_handler = darkIdleStateSysctl;
    s.oid_fmt = "A";
    s.oid_descr = "piano-dark-idle: per bit armed/active/transitions/last change, per driver its phase, counters and what it did (read only)";
    s.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&s);
}
}  // namespace

IOReturn NativeGopDisplay::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    if (fWakeFrameSync && name && name->isEqualTo(pianowakeframe::kFunction) && p1) {
        const uint64_t drawAt = __atomic_load_n(&fWakeFrameAt, __ATOMIC_ACQUIRE);
        const uint64_t offAt = __atomic_load_n(&fWakeFrameOffAt, __ATOMIC_ACQUIRE);
        *static_cast<uint64_t *>(p1) = drawAt > offAt ? drawAt : 0;
        return kIOReturnSuccess;
    }
    if (name && name->isEqualTo("PianoDarkIdleBlock")) {
        if (!fDarkIdleOwner || !p1)
            return kIOReturnUnsupported;
        *static_cast<pianodark::Block **>(p1) = &gDarkIdle;
        return kIOReturnSuccess;
    }
    return IOMobileFramebufferLegacy::callPlatformFunction(name, wait, p1, p2, p3, p4);
}

// The display-power message went off (after the backlight is dark, or with it): the block's `dark`, and a message when a bit became
// active (the drivers take their dark branches on their own threads).
void NativeGopDisplay::darkIdleDark()
{
    if (!fDarkIdleOwner)
        return;
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    if (pianodark::ownerDark(gDarkIdle, ns / 1000000))
        messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-dark-idle"));
}

// The pre-lit point: before PianoDpu's display-on call (its up-switch) and before the backlight. `dark` cleared, the dark slots
// recalled and messaged, then a wait of kLitWaitMs at most for every one but PianoDpu's (which follows in dpuIdleDisplay). Nothing
// dark: nothing messaged, no wait.
void NativeGopDisplay::darkIdleLit()
{
    if (!fDarkIdleOwner)
        return;
    const uint64_t t0 = pianopowerNowUs();
    uint32_t gen = 0, moved = 0;
    const uint32_t wait = pianodark::ownerLitBegin(gDarkIdle, t0, &gen, &moved);
    if (!moved)
        return;
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-dark-idle"));
    uint32_t left = pianodark::ownerLitPending(gDarkIdle, wait);
    while (left && pianopowerNowUs() - t0 < uint64_t(pianodark::kLitWaitMs) * 1000) {
        IOSleep(1);
        left = pianodark::ownerLitPending(gDarkIdle, wait);
    }
    const uint64_t us = pianopowerNowUs() - t0;
    pianodark::ownerLitEnd(gDarkIdle, uint32_t(us), left);
    if (left || ++gDarkIdleLitLogs <= 8 || gDarkIdleLitLogs % 100 == 0)
        GOPLOG("display on: piano-dark-idle: drivers back at their lit state in %llu us%s (slots %#x, %s %#x; lit %u)\n",
               (unsigned long long)us, left ? ", NOT ALL within the wait" : "", wait, left ? "still dark" : "dpu follows", left ? left : moved & ~wait,
               gen);
}

// The internal panel has one IOKit provider. Keep its counters across a failed
// candidate's detach so the replacement instance and the operator see the first result.
namespace {
struct InitialModeStats {
    unsigned verified, fallback, firmware, retries, failed;
} gInitialMode;
uint64_t gRetriedPanel;
void countInitial(unsigned &counter) { __atomic_add_fetch(&counter, 1u, __ATOMIC_RELAXED); }
int initialModeSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    if (req->newptr) return EPERM;
    char text[160];
    const auto read = [](const unsigned &n) { return __atomic_load_n(&n, __ATOMIC_RELAXED); };
    const int n = snprintf(text, sizeof text, "verified=%u fallback=%u firmware=%u start_retries=%u start_failed=%u",
        read(gInitialMode.verified), read(gInitialMode.fallback), read(gInitialMode.firmware),
        read(gInitialMode.retries), read(gInitialMode.failed));
    return SYSCTL_OUT(req, text, n + 1);
}
void registerInitialModeSysctl()
{
    static struct sysctl_oid oid;
    if (oid.oid_name) return;
    oid.oid_parent = &sysctl__machdep_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "piano_dpu_initial_mode";
    oid.oid_handler = initialModeSysctl;
    oid.oid_fmt = "A";
    oid.oid_descr = "Internal panel initial mode decisions and whole-start retries";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}
}

bool NativeGopDisplay::start(IOService *provider)
{
    if (!fExternal) registerInitialModeSysctl();
    if (startOnce(provider)) {
        if (!fExternal) __atomic_store_n(&gRetriedPanel, 0ull, __ATOMIC_RELAXED);
        return true;
    }
    releaseStartupOwners();
    releaseDisplayResources();
    if (!fExternal) {
        // The family owns private registration state. XNU detaches this failed candidate
        // and processes the provider's new matching pass with a freshly allocated instance.
        const uint64_t nub = provider->getRegistryEntryID();
        if (__atomic_exchange_n(&gRetriedPanel, nub, __ATOMIC_RELAXED) != nub) {
            countInitial(gInitialMode.retries);
            GOPLOG("ERROR internal panel start failed; retrying the whole start in 250 ms\n");
            IOSleep(250);
            provider->registerService(kIOServiceAsynchronous);
        } else {
            countInitial(gInitialMode.failed);
            GOPLOG("ERROR INTERNAL PANEL OFFLINE: whole-start recovery exhausted\n");
        }
    }
    return false;
}

bool NativeGopDisplay::startOnce(IOService *provider)
{
    IORegistryEntry *node = adtNode(provider);
    GOPLOG("start on %s (ADT %s)\n", provider->getName(), node ? node->getName() : "?");
    uint64_t number = 0;
    fRefreshHz = adtNumber(node, "refresh-hz", &number) ? static_cast<uint32_t>(number) : 60;
    uint32_t contract = 0;
    PE_parse_boot_argn("native-gop-display-120", &contract, sizeof(contract));
    fRefreshContract = contract == 1 && !fExternal;   // D6's second display keeps its own timing (fFake.hz)
    if (fRefreshContract)
        fRefreshHz = 120;
    PE_parse_boot_argn("native-gop-display-hz", &fRefreshHz, sizeof(fRefreshHz));
    if (fRefreshHz < 30 || fRefreshHz > 240)
        fRefreshHz = 60;
    uint32_t modes = 120;   // governed default: the absent fallback is the M3 120 Hz profile the installed line gave; explicit 0 stays off
    PE_parse_boot_argn("piano-dpu-modes", &modes, sizeof(modes));
    fDpuModeHz = fExternal ? 0 : pianodpu::modes::bootModeHz(modes);
    uint32_t builtin = 1;   // governed default on: the token leaves the line; an explicit =0 still turns it off
    PE_parse_boot_argn("native-gop-display-builtin", &builtin, sizeof(builtin));
    fBuiltin = builtin == 1 && !fExternal;   // D6's second display stays external
    uint32_t dynamicRefresh = fBuiltin ? 1 : 0;
    PE_parse_boot_argn("piano-dpu-dyn-refresh", &dynamicRefresh, sizeof(dynamicRefresh));
    fWidthMM = adtNumber(node, "panel-width-mm", &number) ? static_cast<uint32_t>(number) : 239;
    fHeightMM = adtNumber(node, "panel-height-mm", &number) ? static_cast<uint32_t>(number) : 163;
    char mm[32] = {};
    if (PE_parse_boot_arg_str("native-gop-display-mm", mm, sizeof(mm))) {
        uint32_t w = 0, h = 0;
        const char *c = mm;
        while (*c >= '0' && *c <= '9')
            w = w * 10 + uint32_t(*c++ - '0');
        if (*c == 'x')
            for (++c; *c >= '0' && *c <= '9';)
                h = h * 10 + uint32_t(*c++ - '0');
        if (w >= 50 && w <= 2000 && h >= 50 && h <= 2000) {
            fWidthMM = w;
            fHeightMM = h;
        }
    }
    if (fWidthMM < 50 || fWidthMM > 2000 || fHeightMM < 50 || fHeightMM > 2000) {
        fWidthMM = 239;
        fHeightMM = 163;
    }
    // native-gop-display-refresh: 0 none, 1 (default) all six after a frame no fence covered and only the last after one it did,
    // 2 all six after every frame (the default before 2026-11-12; native-gop-display-copy bit 0 brings it back to 1).
    fRefreshPolicy = gopcompose::kRefreshUncovered;
    PE_parse_boot_argn("native-gop-display-refresh", &fRefreshPolicy, sizeof(fRefreshPolicy));
    if (fRefreshPolicy > gopcompose::kRefreshAlways)
        fRefreshPolicy = gopcompose::kRefreshUncovered;
    // native-gop-display-defer: 0 a swap completes at once (before 2026-11-12), 1 at once unless the copy thread reads a surface it
    // takes off the screen, 2 (default) once its own job is done (flip mode's rule): a surface goes back to WindowServer only after
    // the copy of the frame that replaced it.
    fDefer = gopcompose::kDeferAlways;
    PE_parse_boot_argn("native-gop-display-defer", &fDefer, sizeof(fDefer));
    if (fDefer > gopcompose::kDeferAlways)
        fDefer = gopcompose::kDeferAlways;
    // native-gop-display-cursor: 0 layer 1 (the cursor) not drawn (before 2026-11-12), 1 (default) its glyph rectangle blended at the
    // layer's origin, 2 the whole cursor surface (should IOSurface's extents ever be wrong).
    fCursorMode = 1;
    PE_parse_boot_argn("native-gop-display-cursor", &fCursorMode, sizeof(fCursorMode));
    fGpuFenceWaitMs = 1000;
    PE_parse_boot_argn("native-gop-display-gpu-fence-ms", &fGpuFenceWaitMs, sizeof(fGpuFenceWaitMs));
    if (fGpuFenceWaitMs < 10 || fGpuFenceWaitMs > 10000)
        fGpuFenceWaitMs = 1000;
    fThumbPeriod = 30;
    PE_parse_boot_argn("native-gop-display-thumb", &fThumbPeriod, sizeof(fThumbPeriod));
    fThumbLimit = 3;   // the console ring is 7 MiB and a thumbnail is about 3 KB: a few say what the panel showed
    PE_parse_boot_argn("native-gop-display-thumbs", &fThumbLimit, sizeof(fThumbLimit));
    unsigned gpuFence = 1;
    PE_parse_boot_argn("native-gop-display-gpu-fence", &gpuFence, sizeof(gpuFence));
    fGpuFences = gpuFence != 0;
    uint32_t timedPresent = 2;
    if (NATIVE_GOP_IOMFB_ABI == 2 && !fExternal)
        PE_parse_boot_argn("native-gop-display-timed-present", &timedPresent, sizeof(timedPresent));
    fTimedEstimate = timedPresent == 2;
    fTimedPresent = timedPresent == 1 || fTimedEstimate;
    fGpuFenceSymbol = OSSymbol::withCStringNoCopy("native-adreno-fences");
    // gpu-gap A (20261130-ui-perf/ANALYSIS.md): machdep.piano_gpu_fence_event=1 lets the fence wait block on PianoA830's
    // completion event, the 1 ms poll as the bounded timeout; the GPU answers "native-adreno-fence-event-wait".
    fGpuFenceEventSymbol = OSSymbol::withCStringNoCopy("native-adreno-fence-event-wait");
    fGpuBoostSymbol = OSSymbol::withCStringNoCopy("piano-gpu-boost");
    unsigned lateBoost = 607;
    PE_parse_boot_argn("native-gop-display-late-boost", &lateBoost, sizeof(lateBoost));
    if (!goplateboost::validMhz(lateBoost)) {
        GOPLOG("native-gop-display-late-boost=%u is not 0 or %u..%u MHz: off\n", lateBoost, goplateboost::kMinMhz, goplateboost::kMaxMhz);
        lateBoost = 0;
    }
    fLateBoostMhz = lateBoost;
    PE_parse_boot_argn("native-gop-display-copy", &fCopyMode, sizeof(fCopyMode));
    fCopyThreads = gopcopy::kMaxWorkers;
    PE_parse_boot_argn("native-gop-display-copy-threads", &fCopyThreads, sizeof(fCopyThreads));
    if (fCopyThreads < 1 || fCopyThreads > gopcopy::kMaxWorkers)
        fCopyThreads = gopcopy::kMaxWorkers;
    if (!fExternal) {
        __atomic_store_n(&gCopyThreads, fCopyThreads, __ATOMIC_RELEASE);
        registerNativeGopCopyThreadsSysctl();
        fCopyThreadsSysctl = true;
    }
    unsigned copyAB = 0;
    PE_parse_boot_argn("native-gop-display-copy-ab", &copyAB, sizeof(copyAB));
    fCopyAB = copyAB != 0;
    fCopyModeWanted = fCopyMode;
    if (fExternal) {   // D6: its own timing and size; nothing scans the RAM surface, so no refresh copies; none of the panel's callouts
        fRefreshHz = fFake.hz;
        fWidthMM = fFake.widthMm;
        fHeightMM = fFake.heightMm;
        fRefreshPolicy = gopcompose::kRefreshOff;
        if (!fPhysical) GOPLOG("D6 (piano-dp-fake): a second display %ux%u@%u, %ux%u mm, primary %u, %s; RAM-backed, no hardware touched%s%s\n",
               fFake.width, fFake.height, fFake.hz, fFake.widthMm, fFake.heightMm, fFake.primary,
               fFake.atBoot ? "connected from its start" : "disconnected until its plug timer", *fFake.note ? "; " : "", fFake.note);
        // Other drivers find the panel's display by class (PianoBacklight, PianoKeyboard, PianoPolicy, PianoSensors, PianoTouch);
        // with two instances that lookup may return this one. It publishes no display power, and D6's images run none of them.
        GOPLOG("D6: drivers that look NativeGopDisplay up by class may find this instance: test it without them\n");
    }
    // The display power's capability for its readers (docs/policy.md 5.6), before the service registers: each change of
    // piano-display-power is messaged, so PianoPolicy (and any other reader) needs no polling. D6's instance publishes neither.
    if (!fExternal)
        setProperty("piano-display-power-messages", true);
    if (!fExternal) {
        uint32_t swapInfoHold = 1;
        PE_parse_boot_argn("piano-gop-swapinfo-hold", &swapInfoHold, sizeof(swapInfoHold));
        fSwapInfoHoldEnabled = swapInfoHold && gopswapinfo::kHoldsABI(NATIVE_GOP_IOMFB_ABI);
        if (swapInfoHold && !fSwapInfoHoldEnabled && !__atomic_exchange_n(&gSwapInfoAbiLogged, true, __ATOMIC_RELAXED))
            GOPLOG("piano-gop-swapinfo-hold unavailable on IOMFB ABI %u\n", unsigned(NATIVE_GOP_IOMFB_ABI));
    }
    // piano-dark-idle (2026-11-29): the panel's first instance owns the mode (the block, the boot argument, the two sysctls), before the
    // service registers, so the drivers' DarkIdle finds the block at the publication.
    if (!fExternal && !gDarkIdleService) {
        uint32_t darkIdle = 15;
        PE_parse_boot_argn("piano-dark-idle", &darkIdle, sizeof(darkIdle));
        if (!pianodark::valid(&gDarkIdle)) pianodark::init(gDarkIdle, darkIdle);
        gDarkIdleService = this;
        fDarkIdleOwner = true;
        __atomic_store_n(&gSwapInfoStats.enabled, fSwapInfoHoldEnabled, __ATOMIC_RELAXED);
        __atomic_store_n(&gSwapInfoStats.holding, false, __ATOMIC_RELAXED);
        registerDarkIdleSysctls();
        GOPLOG("piano-dark-idle=%u: the display-off mode (machdep.piano_dark_idle, _state; bits 1 display, 2 GPU, 4 CPU, 8 pollers)\n",
               pianodark::load(gDarkIdle.mask));
    }
    // Damage copies (2026-11-12, §5c): native-gop-display-damage=0 brings back every frame copied whole and, unless
    // native-gop-display-vbl says otherwise, the 60 Hz tick while the display is on.
    fDamageMode = 1;
    PE_parse_boot_argn("native-gop-display-damage", &fDamageMode, sizeof(fDamageMode));
    if (fDamageMode > 1)
        fDamageMode = 1;
    if (fExternal)   // D6's RAM surface: nothing scans it, nothing to save
        fDamageMode = 0;
    fPipe.damage = fDamageMode != 0;
    fDamageFullS = 10;
    PE_parse_boot_argn("native-gop-display-damage-full", &fDamageFullS, sizeof(fDamageFullS));
    if (fDamageFullS > 3600)
        fDamageFullS = 10;
    fAuditState = 0x9e3779b9u;
    unsigned vbl = fDamageMode ? 2 : 1;
    PE_parse_boot_argn("native-gop-display-vbl", &vbl, sizeof(vbl));
    fVblDarkStop = vbl != 0 && !fExternal;
    fVblIdleStop = vbl >= 2 && !fExternal;
    unsigned backlight = pianoboot::kDefaultBacklightLevel;
    PE_parse_boot_argn("piano-backlight", &backlight, sizeof(backlight));
    fBacklightCallout = backlight >= 2 && !fExternal;
    unsigned wakeFrameSync = 1;
    PE_parse_boot_argn(pianowakeframe::kSwitch, &wakeFrameSync, sizeof(wakeFrameSync));
    fWakeFrameSync = fBacklightCallout && wakeFrameSync == 1;
    if (fWakeFrameSync)
        setProperty(pianowakeframe::kSwitch, true);
    if (!fExternal)
        PE_parse_boot_argn("piano-dpu-pcc", &fDpuPcc, sizeof(fDpuPcc));
    unsigned colorLog = 0;
    PE_parse_boot_argn("native-gop-display-color-log", &colorLog, sizeof(colorLog));
    unsigned nightShift = 1;   // governed default on: the token leaves the line; an explicit =0 still turns it off
    PE_parse_boot_argn("native-gop-display-night-shift", &nightShift, sizeof(nightShift));
    fDpuNightShift = gopcolor::nightShiftEnabled(nightShift, fExternal);
    fColorLog = (colorLog == 1 && !fExternal) || fDpuNightShift;
    if (fDpuNightShift) {
        fDpuPcc = 0;
        GOPLOG("night shift: set_matrix (slot 309, location 9) and setBrightnessCorrection (slot 314) routed to PianoDpu\n");
    } else if (fColorLog)
        GOPLOG("color log: set_matrix (slot 309) and setBrightnessCorrection (slot 314) logged, then answered unsupported as the "
               "family does (native-gop-display-color-log=1; nothing applied)\n");
    unsigned dpuPanel = 0;   // Use the installed backlight-only path. The panel-sleep test passes =1.
    PE_parse_boot_argn("piano-dpu-panel", &dpuPanel, sizeof(dpuPanel));
    fDpuPanel = dpuPanel == 1 && !fExternal;
    if (fDpuPanel) {
        unsigned touch = pianoboot::kDefaultTouchLevel;
        PE_parse_boot_argn("piano-touch", &touch, sizeof(touch));
        fPanelWantsTouch = touch != 0;
    }
    char dpuRefresh[16] = {};
    fDpuSwaps = !fExternal && PE_parse_boot_arg_str("piano-dpu-refresh", dpuRefresh, sizeof(dpuRefresh)) && !strcmp(dpuRefresh, "auto");
    // PianoDpu's idle refresh runs only under the M3 120 Hz profile; it is switched on there (argument or sysctl), not here.
    fDpuIdle = !fExternal && fDpuModeHz == pianodpu::modes::kInheritedModeHz;
    if (fDpuIdle)
        fDpuIdleDisplaySymbol = OSSymbol::withCStringNoCopy("PianoDpuIdleDisplay");
    if (fDpuPcc || fDpuPanel || fDpuSwaps || fDpuIdle) {
        fDpuSwapSymbol = OSSymbol::withCStringNoCopy("PianoDpuSwap");
        GOPLOG("PianoDpu callouts:%s%s%s%s\n", fDpuPcc ? " colour matrices, gamma tables, ColorSync's ICC blocks (piano-dpu-pcc)" : "",
              fDpuPanel ? " display power (piano-dpu-panel)" : "", fDpuSwaps ? " frames shown (piano-dpu-refresh=auto)" : "",
              fDpuIdle ? " swaps and display power for the idle refresh (piano-dpu-modes=120)" : "");
    }
    if ((fCopyMode & kCopyFencedRefresh) && fRefreshPolicy == gopcompose::kRefreshAlways)
        fRefreshPolicy = gopcompose::kRefreshUncovered;
    if (fCopyAB)
        GOPLOG("copy A/B: surface reads uncached and cached by turns, one report period each (native-gop-display-copy-ab); "
              "the period line counts each copy by the mode it used\n");
    if (fCopyMode)
        GOPLOG("copy mode %#x:%s%s (native-gop-display-copy)\n", fCopyMode,
              fCopyMode & kCopyFencedRefresh ? " refresh copies only when no GPU fence covered the frame (and the last one)" : "",
              fCopyMode & kCopyCachedRead ? " cached surface reads with DC CIVAC first" : "");
    GOPLOG("parallel row copy: %u workers (native-gop-display-copy-threads), runtime sysctl machdep.native_gop_display_copy_threads (1..6)\n",
           fCopyThreads);
    // Flip mode is on by default where PianoDpu serves flips (piano-dpu=2 with piano-dpu-flip=4 or more, 2026-11-12): the ladder's
    // last step needs no argument of this driver; native-gop-display-flip=0 keeps the copy, =1 asks PianoDpu whatever its level.
    unsigned dpuLevel = pianoboot::kDefaultDpuLevel, dpuFlip = 4;   // matches DpuFlip.cpp governed default (piano-dpu-flip=4); explicit =0..3 still overrides
    PE_parse_boot_argn("piano-dpu", &dpuLevel, sizeof(dpuLevel));
    PE_parse_boot_argn("piano-dpu-flip", &dpuFlip, sizeof(dpuFlip));
    unsigned flip = dpuLevel >= 2 && dpuFlip >= 4 ? 1 : 0;
    PE_parse_boot_argn("native-gop-display-flip", &flip, sizeof(flip));
    unsigned directScanout = kPianoDpuDirectDefault, dpStream = 0;
    PE_parse_boot_argn("piano-dpu-direct-scanout", &directScanout, sizeof(directScanout));
    PE_parse_boot_argn("piano-dp-stream", &dpStream, sizeof(dpStream));
    fDirectEnabled = flip && !fExternal && pianoDpuDirectEnabled(directScanout, fDpuSwaps, !fBuiltin && dynamicRefresh == 1, dpStream);
    fPairRequested = gopmodes::wantsPair(dynamicRefresh, NATIVE_GOP_IOMFB_ABI, fExternal, fDpuModeHz, fBuiltin, fDirectEnabled);
    if (dynamicRefresh == 1 && !fExternal && !fPairRequested)
        GOPLOG("dynamic refresh requires ABI 2 and piano-dpu-modes=120\n");
    fFlipMode = flip != 0 && !fExternal;
    if (fFlipMode) {
        fDpuFlipSymbol = OSSymbol::withCString(kPianoDpuFlipFunction);
        fFlipMode = fDpuFlipSymbol != nullptr;
        fDirectEnabled &= fFlipMode;
        fDefer = gopcompose::kDeferAlways;
        GOPLOG("flip mode (native-gop-display-flip): each frame offered to PianoDpu (piano-dpu=2 piano-dpu-flip=4), "
               "with composition fallback; a swap completes once on the panel\n");
        unsigned lossless = 1;   // governed default on: the token leaves the line; an explicit =0 still disables, the sysctl still overrides
        PE_parse_boot_argn("native-gop-display-flip-lossless", &lossless, sizeof(lossless));
        __atomic_store_n(&gFlipLossless, lossless ? 1u : 0u, __ATOMIC_RELEASE);
        if (lossless)
            GOPLOG("flip mode: '&BGA' plane-0 flips enabled (native-gop-display-flip-lossless=1): plane 0's offset and row bytes are "
                  "offered as linear 'BGRA'; other layouts are copied\n");
        if (fFlipMode) {
            registerCursorPlaneSysctl();
            registerFlipLosslessSysctl();
            GOPLOG("flip mode: machdep.native_gop_flip_lossless=%u (root writes 0/1: copied or flipped '&BGA' frames)\n", lossless ? 1u : 0u);
        }
    }
    if (fPhysical) {
        fDefer = gopcompose::kDeferAlways;
        fCopyAB = false;
        fThumbPeriod = 0;
    }
    unsigned scaler = 1;
    PE_parse_boot_argn("piano-dpu-scaler", &scaler, sizeof(scaler));
    fScalerEnabled = fFlipMode && pianoDpuScalerEnabled(scaler);
    static const char *const deferNames[3] = {"at once (native-gop-display-defer=0)",
                                              "at once unless the copy thread reads a surface it takes off the screen",
                                              "once its frame or cursor is on the panel"};
    static const char *const refreshNames[3] = {"none", "after frames no GPU fence covered (the last only after covered ones)",
                                                "after every frame"};
    GOPLOG("composition: layer 0 the frame, layer 1 the cursor %s; a swap completes %s; refresh copies %s; a frame is copied only "
           "once the GPU retired its fence (hang guard %u ms)\n",
           fCursorMode == 0 ? "not drawn (native-gop-display-cursor=0)" : fCursorMode == 2 ? "blended, its whole surface" :
                                                                                            "blended (its glyph rectangle, premultiplied alpha)",
           deferNames[fDefer], refreshNames[fRefreshPolicy], fGpuFenceWaitMs);
    if (fDamageMode)
        GOPLOG("damage: a fence-covered frame whose swap names its dirty region recomposes only that region and the cursor's (its "
               "refreshes what was drawn since the last whole one); %u panel pixels outside it are checked after each, one that "
               "differs turns damage off for the boot; the whole panel again every %u s while frames come%s; the VBL tick %s "
               "(native-gop-display-damage=0: every frame whole, as before)\n", gopcompose::kAuditPoints, fDamageFullS,
               fDamageFullS ? "" : " (0: never)", fVblIdleStop ? "stops while nothing moves" : "runs while the display is on");
    else if (!fExternal)
        GOPLOG("damage copies off (native-gop-display-damage=0): every frame composed whole; the VBL tick %s\n",
               fVblIdleStop ? "stops while nothing moves (native-gop-display-vbl=2)" : "runs while the display is on");
    if (fExternal) {
        if (!setupRamSurface()) {
            provider->setProperty("DisplayPortCount", 1ULL, 32);   // WindowServer then waits for the panel alone
            GOPLOG("not published: the nub reports 1 display port again\n");
            return false;
        }
    } else {
        if (!readFramebuffer())
            return false;
        uint64_t base = 0, size = 0;
        fScalerEnabled = fScalerEnabled && fVideoPhys == pianodpu::kSplash && fVideo.v_width == pianodpu::kPanelWidth &&
                          fVideo.v_height == pianodpu::kPanelHeight && fVideo.v_rowBytes == pianodpu::kSplashStride &&
                          adtNumber(node, "framebuffer-base", &base) && base == fVideoPhys &&
                          adtNumber(node, "framebuffer-size", &size) && size == pianodpu::kSplashBytes;
        const uint64_t visible = fVideo.v_rowBytes * fVideo.v_height;
        const uint64_t padded = (visible + PAGE_MASK) & ~uint64_t(PAGE_MASK);
        // Metal imports whole pages. Extend the mapping only within the ADT's
        // reserved framebuffer, and only when its physical base agrees with GOP.
        fGpuScanoutGeometry = padded >= visible && !(fVideoPhys & PAGE_MASK) &&
            !(fVideo.v_rowBytes & 3) && fVideo.v_rowBytes <= UINT32_MAX &&
            (padded == visible || (adtNumber(node, "framebuffer-base", &base) && base == fVideoPhys &&
                                   adtNumber(node, "framebuffer-size", &size) && size >= padded));
        IOMemoryDescriptor *memory = IOMemoryDescriptor::withPhysicalAddress(
            fVideoPhys, fGpuScanoutGeometry ? padded : visible, kIODirectionInOut);
        if (memory) {
            fScanoutMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            memory->release();
        }
        if (!fScanoutMap) {
            GOPLOG("cannot map the framebuffer at %#llx\n", fVideoPhys);
            return false;
        }
        fScanout = reinterpret_cast<uint8_t *>(fScanoutMap->getVirtualAddress());
        GOPLOG("framebuffer mapped write-combined at %p (%lu bytes)\n", fScanout, fVideo.v_rowBytes * fVideo.v_height);
    }
    // The panel until WindowServer's first frame (GopCompose.h startPlan): a verbose boot's text console keeps the framebuffer as it
    // drew it (it repaints only what changes, so a colour under it stays around the text, crossed by lines: the bluish background of
    // 2026-11-12), a graphics boot's is cleared to black; native-gop-display-fill=0xRRGGBB paints a colour, -bars=1 the colour bars.
    // The boot console stops drawing at WindowServer's first frame.
    unsigned bars = 0;
    PE_parse_boot_argn("native-gop-display-bars", &bars, sizeof(bars));
    uint32_t fillRgb = 0;
    const bool fillGiven = PE_parse_boot_argn("native-gop-display-fill", &fillRgb, sizeof(fillRgb));
    int verbose = 0;
    uint32_t vcText = 0;
    PE_parse_boot_argn("-v", &verbose, sizeof(verbose));
    PE_parse_boot_argn("vc-text", &vcText, sizeof(vcText));
    const bool textConsole = !fExternal && gopcompose::textConsole(fVideo.v_display, verbose != 0, vcText);
    const gopcompose::StartPlan plan = fPhysical ? gopcompose::StartPlan{} :
        gopcompose::startPlan(bars != 0, fillGiven, fillRgb, textConsole);
    if (fScanout && plan.kind == gopcompose::StartFill::Bars) {
        drawBars();
    } else if (fScanout && plan.kind != gopcompose::StartFill::Keep) {
        for (unsigned long y = 0; y < fVideo.v_height; y++) {
            auto *row = reinterpret_cast<volatile uint32_t *>(fScanout + y * fVideo.v_rowBytes);
            for (unsigned long x = 0; x < fVideo.v_width; x++)
                row[x] = plan.pixel;
        }
    }
    if (fScanout) switch (plan.kind) {
    case gopcompose::StartFill::Bars:
        GOPLOG("framebuffer shows the colour bars\n");
        break;
    case gopcompose::StartFill::Colour:
        GOPLOG("framebuffer filled with #%06x (native-gop-display-fill)%s\n", plan.pixel & 0xffffff,
               textConsole ? "; the verbose console's text is drawn over it, around which the colour stays" : "");
        break;
    case gopcompose::StartFill::Keep:
        GOPLOG("framebuffer left to the boot console's text (%s) until WindowServer's first frame\n",
               verbose ? "-v" : vcText ? "vc-text" : "no graphics mode");
        break;
    case gopcompose::StartFill::Black:
        GOPLOG("framebuffer cleared to black\n");
        break;
    }
    unsigned shot = 1;   // governed default on: absence enables the shot; an explicit 0 or any non-1 still disables
    PE_parse_boot_argn("native-gop-display-shot", &shot, sizeof shot);
    fShotEnabled = !fExternal && shot == 1;
    unsigned snapshot = 0;
    fShotDiagnostics = fShotEnabled && PE_parse_boot_argn("piano-dpu-snapshot", &snapshot, sizeof snapshot) && snapshot == 1;
    fShotRegistered = false;
    fShotBusy = {};
    fCopyLock = IOLockAlloc();
    thread_t copier = nullptr;
    if (!fCopyLock || kernel_thread_start(copyThreadMain, this, &copier) != KERN_SUCCESS) {
        GOPLOG("no copy thread\n");
        if (fCopyLock)
            IOLockFree(fCopyLock);
        fCopyLock = nullptr;
        OSSafeReleaseNULL(fScanoutMap);
        OSSafeReleaseNULL(fRamSurface);
        fScanout = nullptr;
        if (fExternal)
            provider->setProperty("DisplayPortCount", 1ULL, 32);
        return false;
    }
    thread_deallocate(copier);
    GOPLOG("copy thread started\n");
    // IOMobileFramebufferLegacy::start waits for IOSurfaceRoot, calls start_hardware, creates the default surface and registers.
    if (!IOMobileFramebufferLegacy::start(provider)) {
        GOPLOG("IOMobileFramebufferLegacy::start failed\n");
        if (fHardwareAttached) {
            getWorkLoop()->runAction([](OSObject *owner, void *, void *, void *, void *) {
                return static_cast<NativeGopDisplay *>(owner)->stop_hardware_gated();
            }, this);
            PMstop();
        }
        if (fExternal)
            provider->setProperty("DisplayPortCount", 1ULL, 32);
        return false;
    }
    if (fShotEnabled)
        registerShot();
    uint32_t gpuCopy = 1;
    PE_parse_boot_argn("sheng-fb-gpu", &gpuCopy, sizeof(gpuCopy));
    if (gpuCopy && !fExternal && fGpuScanoutGeometry && fDefer == gopcompose::kDeferAlways &&
        gopgpu::activate(fScanoutMap, {NGP_VERSION, NGP_BGRX8888, fVideo.v_width, fVideo.v_height, fVideo.v_rowBytes,
                                       fVideo.v_rowBytes * fVideo.v_height}, fJobDone)) {
        __atomic_store_n(&fGpuPresenterActive, true, __ATOMIC_RELEASE);
        GOPLOG("GPU scanout presenter active (machdep.native_gop_gpu_presenter)\n");
    }
    if (!fExternal && fGpuFences && fGpuFenceSymbol) {
        __atomic_store_n(&gGpuFenceWatch, 1u, __ATOMIC_RELEASE);
        auto &oid = gGpuFenceWatchOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &gGpuFenceWatch;
        oid.oid_name = "native_gop_fence_watch";
        oid.oid_handler = flagSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay internal-panel fence watch (0 off, 1 use the GPU fence IRQ when available)";
        oid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&oid);
    }
    if (!hardwarePair() && gopfence::deadlineControlAvailable(fDpuModeHz, fRefreshHz, fFlipMode, fGpuFences && fGpuFenceSymbol)) {
        auto &oid = fGpuFencePollOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fGpuFencePollMode;
        oid.oid_name = "native_gop_fence_deadline";
        oid.oid_handler = gpuFenceDeadlineSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay 120 Hz fence poll sleep (0 legacy, 1 system-critical)";
        oid.oid_version = SYSCTL_OID_VERSION;
        __atomic_store_n(&fGpuFencePollMode, gopfence::Deadline, __ATOMIC_RELEASE);
        sysctl_register_oid(&oid);
        GOPLOG("120 Hz GPU fence poll: machdep.native_gop_fence_deadline=0 (root writes 0/1)\n");
    }
    uint32_t pipeline = 1;
    PE_parse_boot_argn("piano-dpu-pipeline", &pipeline, sizeof(pipeline));
    fPipeline = gopticket::enabled(pipeline, NATIVE_GOP_IOMFB_ABI, !fExternal && !fPhysical, fFlipMode,
                                   fDefer == gopcompose::kDeferAlways, fGpuFences && fGpuFenceSymbol, fDirectEnabled, hardwarePair());
    if (fPipeline) {
        auto &oid = fPipelineOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fPipelineUse;
        oid.oid_name = "piano_dpu_pipeline";
        oid.oid_handler = flagSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay swap pipeline: a queued swap waits for the GPU sequence read when it was queued (1) or when it is programmed (0)";
        oid.oid_version = SYSCTL_OID_VERSION;
        __atomic_store_n(&fPipelineUse, 1u, __ATOMIC_RELEASE);
        sysctl_register_oid(&oid);
    }
    if (pipeline)
        GOPLOG("pipeline: piano-dpu-pipeline=%u: %s\n", pipeline, fPipeline
               ? "on, machdep.piano_dpu_pipeline=1 (root writes 0/1): a queued swap's GPU sequence is read when it is queued"
               : "not enabled (needs 1, the internal panel, flip mode, GPU fences, no direct scanout or hardware refresh pair)");
    if (!hardwarePair() && goplateboost::available(fDpuModeHz, fRefreshHz, fFlipMode, fGpuFences && fGpuFenceSymbol && fGpuBoostSymbol)) {
        auto &oid = fLateBoostOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fLateBoostMhz;
        oid.oid_name = "native_gop_late_boost";
        oid.oid_handler = lateBoostSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay 120 Hz late-frame GPU floor in MHz (0 off, 222..1100)";
        oid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&oid);
        fLateBoostRegistered = true;
        GOPLOG("late boost: native-gop-display-late-boost=%u: machdep.native_gop_late_boost=%u (root writes 0 or %u..%u MHz; a fence "
               "wait of %u us or more asks piano-gpu-boost for that floor for %u ms, %u us or more renews it)\n",
               fLateBoostMhz, fLateBoostMhz, goplateboost::kMinMhz, goplateboost::kMaxMhz, goplateboost::kEnterUs,
               goplateboost::kHoldMs, goplateboost::kSustainUs);
    } else {
        if (fLateBoostMhz)
            GOPLOG("late boost: native-gop-display-late-boost=%u ignored (needs the fixed 120 Hz flip path with GPU fences)\n",
                   fLateBoostMhz);
        fLateBoostMhz = 0;
    }
    if (fFrameInfoMode) {
        auto &oid = fFrameInfoOid;
        oid.oid_parent = &sysctl__machdep_children;
        oid.oid_number = OID_AUTO;
        oid.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        oid.oid_arg1 = &fFrameInfoPhaseUs;
        oid.oid_name = "native_gop_frame_info_phase_us";
        oid.oid_handler = frameInfoPhaseSysctl;
        oid.oid_fmt = "I";
        oid.oid_descr = "NativeGopDisplay frame info: reported time = latch + this many microseconds (-4000..4000; > 0: one period back)";
        oid.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&oid);
        auto &send = fFrameInfoSendOid;
        send.oid_parent = &sysctl__machdep_children;
        send.oid_number = OID_AUTO;
        send.oid_kind = static_cast<int>(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
        send.oid_arg1 = &fFrameInfoSend;
        send.oid_name = "native_gop_frame_info_send";
        send.oid_handler = frameInfoSendSysctl;
        send.oid_fmt = "I";
        send.oid_descr = "NativeGopDisplay frame info: 1 each new-surface flip reports its latch time, 0 none (the heartbeat free-runs)";
        send.oid_version = SYSCTL_OID_VERSION;
        sysctl_register_oid(&send);
        fFrameInfoRegistered = true;
    }
    if (fDirectEnabled)
        registerDirectStats();
    GOPLOG("started, display %ux%u at %u Hz, %ux%u mm, %s copies, thumbnail %s%u s (at most %u, 0: no limit)\n",
          display_width(), display_height(), __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED),
          fWidthMM, fHeightMM, fRefreshPolicy ? "with refresh" : "no refresh",
          fThumbPeriod ? "every " : "off: ", fThumbPeriod, fThumbLimit);
    return true;
}

void NativeGopDisplay::releaseStartupOwners()
{
    if (fDarkIdleOwner) {   // piano-dark-idle: the sysctls go; the block stays (drivers keep its address, this kext stays loaded)
        if (gDarkIdleOidsRegistered) {
            sysctl_unregister_oid(&gDarkIdleOids[0]);
            sysctl_unregister_oid(&gDarkIdleOids[1]);
            gDarkIdleOidsRegistered = false;
        }
        fDarkIdleOwner = false;
        gDarkIdleService = nullptr;
    }
    if (fCopyThreadsSysctl) {
        unregisterNativeGopCopyThreadsSysctl();
        fCopyThreadsSysctl = false;
    }
}

void NativeGopDisplay::stop(IOService *provider)
{
    GOPLOG("stop\n");
    if (fCopyLock) {
        IOLockLock(fCopyLock);
        fCopyStop = true;
        IOLockWakeup(fCopyLock, &fSlot, true);
        IOLockUnlock(fCopyLock);
    }
    gopgpu::deactivate(fScanoutMap);
    releaseStartupOwners();
    if (fModeWorkLoop)
        fModeWorkLoop->runAction([](OSObject *owner, void *, void *, void *, void *) {
            static_cast<NativeGopDisplay *>(owner)->closeModes();
            return IOReturn(kIOReturnSuccess);
        }, this);
    if (fDirectOid.oid_name)
        sysctl_unregister_oid(&fDirectOid);
    if (fPipelineOid.oid_name) {
        sysctl_unregister_oid(&fPipelineOid);
        fPipelineOid = {};
    }
    if (fFrameInfoRegistered) {
        sysctl_unregister_oid(&fFrameInfoSendOid);
        sysctl_unregister_oid(&fFrameInfoOid);
        fFrameInfoRegistered = false;
    }
    if (fLateBoostRegistered) {
        sysctl_unregister_oid(&fLateBoostOid);   // drains a running handler
        fLateBoostRegistered = false;
    }
    if (__atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE) != gopfence::Unavailable) {
        sysctl_unregister_oid(&fGpuFencePollOid);
        __atomic_store_n(&fGpuFencePollMode, gopfence::Unavailable, __ATOMIC_RELEASE);
    }
    if (!fExternal && gGpuFenceWatchOid.oid_name) {
        sysctl_unregister_oid(&gGpuFenceWatchOid);
        gGpuFenceWatchOid = {};
        __atomic_store_n(&gGpuFenceWatch, 0u, __ATOMIC_RELEASE);
    }
    if (fShotRegistered) {
        sysctl_unregister_oid(&fShotOid);   // drains active handlers before the boot mapping is released
        fShotRegistered = false;
    }
    IOMobileFramebufferLegacy::stop(provider);
    releaseDisplayResources();
}

void NativeGopDisplay::releaseDisplayResources()
{
    stopCopies();
    releaseSurfaceMaps();
    if (fTables)
        IOFree(fTables, sizeof(gopcompose::Tables));
    if (fBlocks)
        IOFree(fBlocks, sizeof(BlockState));
    if (fRow)
        IOFree(fRow, fRowBytes);
    if (fLine)
        IOFree(fLine, fRowBytes / 2);
    if (fOverlayRow)
        IOFree(fOverlayRow, fRowBytes / 2);
    fTables = nullptr;
    fBlocks = nullptr;
    fRow = nullptr;
    fLine = nullptr;
    fOverlayRow = nullptr;
    if (fThumbLuma)
        IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
    if (fThumbCount)
        IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    fThumbLuma = fThumbCount = nullptr;
    for (const void *&surface : fPipe.layers.surface) {   // the layers' references
        if (surface)
            reinterpret_cast<const OSObject *>(surface)->release();
        surface = nullptr;
    }
    OSSafeReleaseNULL(fScanoutMap);
    OSSafeReleaseNULL(fScaledMap);
    if (fScaledStage)
        IOFreeData(fScaledStage, fScaledStageBytes);
    OSSafeReleaseNULL(fRamSurface);
    fScanout = nullptr;
    OSSafeReleaseNULL(fPlugTimer);
    OSSafeReleaseNULL(fVblankIrq);   // F3: stop_hardware_gated disarmed the client first (PianoDpu's IRQ gate drained any
                                     // in-flight trigger) and disabled and removed the source: the primary handler has no
                                     // entry to load and no work loop to signal here any more
    OSSafeReleaseNULL(fDpuVblank);
    OSSafeReleaseNULL(fDpuVblankSymbol);
    OSSafeReleaseNULL(fGpu);
    OSSafeReleaseNULL(fGpuFenceSymbol);
    OSSafeReleaseNULL(fGpuFenceEventSymbol);
    OSSafeReleaseNULL(fGpuBoostSymbol);
    OSSafeReleaseNULL(fDpu);
    OSSafeReleaseNULL(fDpPort);
    OSSafeReleaseNULL(fDpuFlipSymbol);
    OSSafeReleaseNULL(fScaleEvent);
    OSSafeReleaseNULL(fJobDone);
    OSSafeReleaseNULL(fDpuSlices);
    OSSafeReleaseNULL(fDpuSwapSymbol);
    OSSafeReleaseNULL(fDpuIdleDisplaySymbol);
}

void NativeGopDisplay::free()
{
    OSSafeReleaseNULL(fModeGate);
    OSSafeReleaseNULL(fModeWorkLoop);
    OSSafeReleaseNULL(fModeIDKey);
    OSSafeReleaseNULL(fModeRefreshKey);
    OSSafeReleaseNULL(fDpuModeSymbol);
    OSSafeReleaseNULL(fDpuQuarantineSymbol);
    for (unsigned i = 0; i < gopmodes::count(true); ++i) {
        OSSafeReleaseNULL(fModeIDs[i]);
        OSSafeReleaseNULL(fModeRefresh[i]);
    }
    IOMobileFramebufferLegacy::free();
}

// Called by IOMobileFramebufferLegacy::start before it creates the default surface and registers the service (it tests bit 0).
bool NativeGopDisplay::start_hardware()
{
    if (!createDisplayAttributes())
        return false;
    {   // The verified timing is published. Set the schema before the family registers this display.
        unsigned frameInfo = 1, send = 1;
        int phaseUs = gopframeinfo::kPhaseDefaultUs;
        PE_parse_boot_argn("native-gop-display-frame-info", &frameInfo, sizeof(frameInfo));
        PE_parse_boot_argn("native-gop-display-frame-info-phase-us", &phaseUs, sizeof(phaseUs));
        PE_parse_boot_argn("native-gop-display-frame-info-send", &send, sizeof(send));
        if (!gopframeinfo::validPhaseUs(phaseUs))
            phaseUs = gopframeinfo::kPhaseDefaultUs;
        if (!gopframeinfo::validSend(send))
            send = 1;
        fFrameInfoPhaseUs = phaseUs;
        fFrameInfoSend = send;
        const bool on = gopframeinfo::enabled(frameInfo, NATIVE_GOP_IOMFB_ABI, !fExternal, fDpuModeHz, fRefreshHz, fRefreshContract,
                                              fFlipMode, fDefer == gopcompose::kDeferAlways, fPairRequested && !fBuiltin);
        fFrameInfoMode = on ? frameInfo : static_cast<unsigned>(gopframeinfo::kOff);
        if (frameInfo)
            GOPLOG("frame info: native-gop-display-frame-info=%u: %s (schema Presentation_time, Presentation_delta; each new-surface "
                   "flip reports its latch on the %s clock, moved by machdep.native_gop_frame_info_phase_us=%d; "
                   "machdep.native_gop_frame_info_send=%u, 0: no time sent, the heartbeat free-runs)\n", frameInfo,
                   on ? "on" : "off: needs the 27.3 layout, 120 Hz panel scanout and completion at the latch",
                   frameInfo == gopframeinfo::kAbsolute ? "absolute" : "continuous", phaseUs, send);
    }
    if (fDynamicRefresh)
        GOPLOG("M3: display attributes published (120 and 60 Hz, 8-bit SDR sRGB, %s)\n",
               hardwarePair() ? "hardware timing pair" : "software pacing over 120 Hz scanout");
    else if (fDpuModeHz)
        GOPLOG("M3: display attributes published (one %lux%lu@%u timing, 8-bit SDR sRGB)\n",
               fVideo.v_width, fVideo.v_height, fRefreshHz);
    else
        GOPLOG("display attributes published (one %lux%lu@%u timing, 8-bit SDR sRGB)\n", fVideo.v_width, fVideo.v_height, fRefreshHz);
    fVBL = IOTimerEventSource::timerEventSource(this, vblFired);
    if (!fVBL || getWorkLoop()->addEventSource(fVBL) != kIOReturnSuccess) {   // the work loop of the family's command gate
        GOPLOG("Failed to create VBL timer\n");
        OSSafeReleaseNULL(fVBL);
        return false;
    }
    // K11 #6: the DPU's vsync as the tick (the timer becomes the leash; native-gop-display-vblank-irq=0: the timer as before).
    {
        uint32_t vblankArg = 1;
        PE_parse_boot_argn("native-gop-display-vblank-irq", &vblankArg, sizeof vblankArg);
        fVblankArg = vblankArg && !fFirmwareMode ? 1u : 0u;
        fVblankIrq = IOInterruptEventSource::interruptEventSource(this, vblankIrqFired);
        if (!fVblankIrq || getWorkLoop()->addEventSource(fVblankIrq) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fVblankIrq);
            fVblankArg = 0;
            GOPLOG("no vblank-irq source: the software timer ticks\n");
        }
    }
    if (fDynamicRefresh) {
        fModeGate = IOCommandGate::commandGate(this);
        if (!fModeGate || getWorkLoop()->addEventSource(fModeGate) != kIOReturnSuccess) {
            stop_hardware_gated();
            return false;
        }
        fModeGateAttached = true;
    }
    if (fDynamicRefresh || fPhysical) {
        fModeWorkLoop = getWorkLoop();
        fModeWorkLoop->retain();
    }
    // The completions of the swaps that wait for the copy thread, on the same work loop.
    fJobDone = IOInterruptEventSource::interruptEventSource(this, jobDoneAction);
    if (!fJobDone || getWorkLoop()->addEventSource(fJobDone) != kIOReturnSuccess) {
        OSSafeReleaseNULL(fJobDone);
        fFlipMode = false;
        fDirectEnabled = false;
        fDpuPanel = false;
        fDefer = gopcompose::kDeferNever;
        if (fPhysical) {
            stop_hardware_gated();
            return false;
        }
        GOPLOG("no work-loop source for the deferred completions: every swap completes at once, flip mode off\n");
        // No flip, no DMA4 cursor: back to the one composed plane, still before the family registers us.
        if (fMaxLayers != 1 && !publishLayerLimit(1)) {
            stop_hardware_gated();
            return false;
        }
    }
    if (NATIVE_GOP_IOMFB_ABI == 2 && !fExternal) {
        // WindowServer reads this root boolean separately from the ordinary detach
        // limit. The panel can consume cursor-only swaps on slot 1.
        if (fFlipMode && fCursorMode && cursorPlaneEnabled() &&
            !setProperty("IOMFBRGBSupportsCursorOnSCLregionKey", true))
            GOPLOG("could not publish the SCL cursor capability\n");
        unsigned relbufInfo = 1;
        PE_parse_boot_argn("gop-relbufinfo", &relbufInfo, sizeof(relbufInfo));
        if (relbufInfo == 1) {
            if (fFrameInfoMode && fJobDone && !fDirectEnabled)
                fRelbufInfo = setProperty("SupportRelbufInfoCb", 1ULL, 32);
            GOPLOG("gop-relbufinfo=1: %s\n", fRelbufInfo ? "active" :
                   "inactive (requires published capability and the verified fixed 120 Hz frame-info flip path)");
        }
    }
    if (fExternal && !fPhysical) {   // D6: the plug schedule's timer, on the same work loop
        fPlugTimer = IOTimerEventSource::timerEventSource(this, plugFired);
        if (!fPlugTimer || getWorkLoop()->addEventSource(fPlugTimer) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fPlugTimer);
            GOPLOG("no plug timer: the second display stays as it starts\n");
        }
    }
    fHardwareAttached = true;
    fVBL->enable();
    at<uint8_t>(this, kHardwareStarted) = 1;
    PMinit();
    getPlatform()->PMRegisterDevice(getProvider(), this);   // the provider is no power-managed AppleARMIODevice here
    registerPowerDriver(this, gPowerStates, 2);
    if (fPhysical) {
        hotPlug_notify(0);
        fVBL->setTimeoutMS(10);
        return true;
    }
    if (fExternal) {   // D6: disconnected (or connected with piano-dp-fake-boot=1) until the schedule's first step
        fPlugged = fFake.atBoot;
        hotPlug_notify(fPlugged ? 1 : 0);
        const pianodp::PlugStep first = pianodp::plugStep(fFake, 0);
        if (fPlugTimer && first.valid)
            fPlugTimer->setTimeoutMS(first.atS * 1000);
        if (first.valid)
            GOPLOG("hardware started (VBL timer %u Hz while connected, power states registered, hot plug %u; %s in %u s)\n", fRefreshHz,
                   fPlugged ? 1u : 0u, first.connect ? "plugged" : "unplugged", first.atS);
        else
            GOPLOG("hardware started (VBL timer %u Hz, power states registered, hot plug %u; no change scheduled)\n", fRefreshHz,
                   fPlugged ? 1u : 0u);
        return true;
    }
    // The panel is always there: report it plugged in (the digital out state IOMobileFramebufferGetDigitalOutState answers). Unplugged
    // (0), WindowServer kept the display disabled and composited a virtual one as the main display.
    hotPlug_notify(1);
    GOPLOG("hardware started (VBL timer %u Hz, power states registered, hot plug 1)\n", fRefreshHz);
    return true;
}

IOReturn NativeGopDisplay::stop_hardware_gated()
{
    gopgpu::deactivate(fScanoutMap);
    fHardwareAttached = false;
    fTickets.clear();
    closeModes();
    if (fPhysical)
        __atomic_store_n(&fDpGeneration, 0ull, __ATOMIC_RELEASE);
    if (fModeGateAttached) {
        fModeGateAttached = false;
        getWorkLoop()->removeEventSource(fModeGate);
    }
    if (fVblankArmed) vblankArm(false);   // K11 #6: the client goes before its source leaves the work loop
    if (fVblankIrq) {   // released in stop(), once an in-flight trigger has nowhere left to fire
        // Review 2026-12-02 F3: the disarm above is the drain — PianoDpu's vblankFunction takes its IRQ gate (the SPI 83
        // handler holds it across the load of the client entry and the interruptOccurred of its source), so when the call
        // returns no trigger of this source is in flight. This kext holds no lock of its own over PianoDpu's table: the
        // (dis)arm's platform function is the synchronization, sound here because this is the family's command-gate context
        // on the work loop, not interrupt context. Disabling first: an already signalled source gets no action on this work
        // loop once removed, and the release in stop() below cannot be reached by the handler any more.
        fVblankIrq->disable();
        getWorkLoop()->removeEventSource(fVblankIrq);
    }
    if (fVBL) {
        fVBL->cancelTimeout();
        getWorkLoop()->removeEventSource(fVBL);
        OSSafeReleaseNULL(fVBL);
    }
    if (fScaleWatching) {
        scaleRecovery(PianoDpuScaleRecovery::detach);
        fScaleWatching = false;
    }
    if (fScaleEvent)
        getWorkLoop()->removeEventSource(fScaleEvent);
    if (fJobDone)   // released in stop(), once the copy thread (which fires it) has ended
        getWorkLoop()->removeEventSource(fJobDone);
    if (fPlugTimer) {   // released in stop()
        fPlugTimer->cancelTimeout();
        getWorkLoop()->removeEventSource(fPlugTimer);
    }
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::last_client_close()
{
    if (auto *loop = fDirectEnabled ? getWorkLoop() : nullptr) {
        loop->runAction([](OSObject *owner, void *, void *, void *, void *) {
            auto *display = static_cast<NativeGopDisplay *>(owner);
            if (display->fHardwareAttached && display->presentationOnline()) {
                // Queued jobs still own their IOSurfaces. Drain the
                // worker and prevent those serials from leasing again.
                __atomic_store_n(&display->fDirectClosedThrough, display->fPipe.serial, __ATOMIC_RELEASE);
                if (display->pausePresentation())
                    display->resumePresentation();
            }
            return IOReturn(kIOReturnSuccess);
        }, this);
    }
    return IOMobileFramebufferLegacy::last_client_close();
}

// D6: the second display's frame store, RAM only this kext writes (its copies and thumbnails) and nothing scans out.
bool NativeGopDisplay::setupRamSurface()
{
    memset(&fVideo, 0, sizeof(fVideo));
    fVideo.v_width = fFake.width;
    fVideo.v_height = fFake.height;
    fVideo.v_rowBytes = fFake.width * 4;
    fVideo.v_depth = 32;
    fVideoPhys = 0;
    if (fPhysical)
        return true;
    const uint64_t bytes = static_cast<uint64_t>(fVideo.v_rowBytes) * fVideo.v_height;
    fRamSurface = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut, bytes, 4096);
    fScanout = fRamSurface ? static_cast<uint8_t *>(fRamSurface->getBytesNoCopy()) : nullptr;
    if (!fScanout) {
        OSSafeReleaseNULL(fRamSurface);
        GOPLOG("no RAM surface of %llu bytes\n", bytes);
        return false;
    }
    if (!fPhysical) GOPLOG("RAM surface %lux%lu row %lu (%llu bytes): frames are copied there and never scanned out\n", fVideo.v_width,
           fVideo.v_height, fVideo.v_rowBytes, bytes);
    return true;
}

IOReturn NativeGopDisplay::queryDpHead(pianodpd::Request &request)
{
    return getProvider()->callPlatformFunction(pianodpd::kHeadFunction, false, &request, nullptr, nullptr, nullptr);
}

void NativeGopDisplay::finishWaitingSwap(bool shown)
{
    auto *swap = fWaitingSwap;
    fWaitingSwap = nullptr;
    fPipe.swapDone(false);
    if (!swap || at<IOMFBSwapIORequest *>(this, kCurrentSwap) != swap)
        return;
    if (shown) {
        swap_complete_gated();
    } else {
        // k27.3 dropSwap_gated unlinks its argument before retiring it.
        auto **first = &at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        at<IOMFBSwapIORequest *>(swap, kSwapNext) = *first;
        at<IOMFBSwapIORequest **>(swap, kSwapPrev) = first;
        auto **next = &at<IOMFBSwapIORequest *>(swap, kSwapNext);
        if (*first)
            at<IOMFBSwapIORequest **>(*first, kSwapPrev) = next;
        else
            at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = next;
        *first = swap;
        dropSwap_gated(swap, false);
        ++fDropped;
    }
}

bool NativeGopDisplay::removeDpHead()
{
    __atomic_store_n(&fDpGeneration, 0ull, __ATOMIC_RELEASE);
    IOLockLock(fCopyLock);
    const bool busy = fBusy.serial != 0;
    const Job pending = fSlot.job;
    const bool queued = fSlot.busy;
    fSlot = {};
    if (!busy)
        fWaitSerial = 0;
    IOLockUnlock(fCopyLock);
    if (queued)
        releaseJob(pending);
    if (busy)
        return false;
    finishWaitingSwap(false);
    while (auto *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)) {
        dropSwap_gated(swap, false);
        ++fDropped;
    }
    for (const void *surface : fPipe.layers.surface)
        if (surface)
            static_cast<const OSObject *>(surface)->release();
    releaseSurfaceMaps();
    const auto serial = fPipe.serial;
    fPipe = {};
    fPipe.serial = serial;
    fRoles = {};
    fDirectSlots = fDirectReadySlots = 0;
    fPanel = {};
    OSSafeReleaseNULL(fRamSurface);
    fScanout = nullptr;
    fDpState.observe({});
    fPlugged = false;
    __atomic_store_n(&fDpPitch, 96u, __ATOMIC_RELAXED);
    hotPlug_notify(0);
    return true;
}

bool NativeGopDisplay::installDpHead(const pianodpd::Head &head)
{
    const auto &mode = head.mode;
    const uint32_t stride = mode.horizontal.active * 4;
    auto *ram = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, kIODirectionInOut,
                                                           stride * mode.vertical.active, 4096);
    auto *pixels = ram ? static_cast<uint8_t *>(ram->getBytesNoCopy()) : nullptr;
    if (!pixels) {
        OSSafeReleaseNULL(ram);
        return false;
    }
    fDpMode = head;
    fVideo.v_width = mode.horizontal.active;
    fVideo.v_height = mode.vertical.active;
    fVideo.v_rowBytes = stride;
    fWidthMM = head.sink.widthMm;
    fHeightMM = head.sink.heightMm;
    fRefreshHz = (mode.refresh16_16 + 32768) >> 16;
    if (!createDisplayAttributes() || !iomfbSetDisplayRefreshProperties(this)) {
        ram->release();
        return false;
    }
    pianodpd::Request confirmed;
    if (queryDpHead(confirmed) != kIOReturnSuccess || confirmed.head.generation != head.generation ||
        !fDpState.observe(confirmed.head).plug) {
        ram->release();
        return false;
    }
    OSSafeReleaseNULL(fRamSurface);
    fRamSurface = ram;
    fScanout = pixels;
    fPlugged = true;
    __atomic_store_n(&fDpPitch, gopdp::dotPitch(mode.horizontal.active, head.sink.widthMm), __ATOMIC_RELAXED);
    __atomic_store_n(&fDpGeneration, head.generation, __ATOMIC_RELEASE);
    hotPlug_notify(1);
    GOPLOG("DP generation %llu connected, EDID %#x:%#x, %ux%u, INTF_0 frame %u\n",
           head.generation, head.sink.manufacturer, head.sink.product,
           mode.horizontal.active, mode.vertical.active, head.frame);
    return true;
}

void NativeGopDisplay::pollDpHead()
{
    pianodpd::Request request;
    const IOReturn result = queryDpHead(request);
    if (result != kIOReturnSuccess)
        return;
    const auto &head = request.head;
    const bool live = gopdp::publishable(head);
    if (fPlugged && (!dpGeneration() || !live || head.generation != dpGeneration())) {
        if (!removeDpHead())
            return;
        if (fVblankArmed) vblankArm(false);   // K11 #6: no INTF0 vsync while unplugged; the 50 ms watch poll returns
        // Publish a replacement on a later work-loop tick, after unplug.
        return;
    }
    if (!live) {
        if (fVblankArmed) vblankArm(false);
        return;
    }
    if (!fPlugged) {
        installDpHead(head);
        return;
    }
    if (fWaitingSwap)
        jobDoneAction(this, nullptr, 0);
    if (fDpState.observe(head).vblank) {
        fDpVblank = true;
        swap_begin_gated();
        fDpVblank = false;
    }
    // K11 #6: the head poll rides INTF0's vsync while it is live (armed once here; fVBL the 250 ms leash, armed with
    // the client), the 50 ms poll stays for the unplugged watch and a retired client falls back to the 4 ms plugged one.
    if (vblankReady() && fPlugged) {
        if (!fVblankArmed && vblankArm(true)) {
            fVblankMisses = 0;
            if (fVBL) fVBL->setTimeoutMS(250);   // the leash starts with the arm: an INTF0 that never fires retires in 750 ms
        }
    } else if (fVblankArmed)
        vblankArm(false);
}

static void invalidateRows(const gopcompose::RowSource &, int64_t x0, int64_t x1, int64_t y0, int64_t y1);

bool NativeGopDisplay::runDpJob(const Job &job, bool retired)
{
    if (!retired || !job.displayGeneration || job.displayGeneration != dpGeneration())
        return false;
    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    const uint32_t width = uint32_t(fVideo.v_width), height = uint32_t(fVideo.v_height);
    gopcompose::Overlay overlay;
    overlayOf(cursor, job.x1, job.y1, &overlay);
    const auto onPanel = gopcompose::overlayOnPanel(overlay, width, height);
    gopcompose::RowSource baseRows{}, cursorRows{};
    Mapped baseMap{}, cursorMap{};
    const bool showCursor = cursor && !onPanel.empty();
    if (!fScanout || !ensureBuffers() ||
        (base && !openSource(base, &baseRows, &baseMap, true)) ||
        (showCursor && !openSource(cursor, &cursorRows, &cursorMap, false)))
        return false;
    if (baseMap.cached)
        invalidateRows(baseRows, 0, width, 0, height);
    if (cursorMap.cached)
        invalidateRows(cursorRows, onPanel.x - overlay.x, onPanel.right() - overlay.x,
                       onPanel.y - overlay.y, onPanel.bottom() - overlay.y);
    __asm__ volatile("dsb sy" ::: "memory");

    // A full composed image is needed in each inactive DP slot. Reuse the
    // compositor's row conversion and cursor blend on this copy worker.
    const auto *baseSource = base ? &baseRows : nullptr;
    const auto *cursorSource = showCursor ? &cursorRows : nullptr;
    for (uint32_t y = 0; y < height; ++y) {
        if (job.displayGeneration != dpGeneration())
            return false;
        gopcompose::composeRow(fLine, fRow, int32_t(y), 0, int32_t(width), baseSource, cursorSource, overlay, onPanel, *fTables);
        memcpy(fScanout + size_t(y) * fVideo.v_rowBytes, fLine, width * 4);
    }
    if (!fDpPort) {
        auto *match = IOService::serviceMatching("PianoDp");
        if (match) {
            fDpPort = IOService::copyMatchingService(match);
            match->release();
        }
    }
    if (!fDpPort)
        return false;
    const uint32_t stride = uint32_t(fVideo.v_rowBytes);
    pianodpd::Pixels pixels{fScanout, stride, stride * height};
    pianodpd::Request request{.action = pianodpd::Action::present, .generation = job.displayGeneration};
    for (unsigned attempt = 0; attempt < 4 && job.displayGeneration == dpGeneration(); ++attempt) {
        const auto result = fDpPort->callPlatformFunction(pianodpd::kSubmitFunction, false, &request, &pixels, nullptr, nullptr);
        if (result != kIOReturnBusy)
            return result == kIOReturnSuccess && request.result == pianodpd::Result::ok;
        IOSleep(1);
    }
    return false;
}

// D6, on the work loop: the plug schedule's next step (hot plug 1 or 0), then the timer for the one after it.
void NativeGopDisplay::plugFired(OSObject *owner, IOTimerEventSource *timer)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    const pianodp::PlugStep step = pianodp::plugStep(display->fFake, display->fPlugStep);
    if (!step.valid)
        return;
    display->fPlugStep++;
    display->fPlugged = step.connect;
    display->hotPlug_notify(step.connect ? 1 : 0);
    const pianodp::PlugStep next = pianodp::plugStep(display->fFake, display->fPlugStep);
    IOLog("NativeGopDisplay-ext: hot plug %u, %u s after the start (piano-dp-fake: connection %u of %u)%s\n", step.connect ? 1u : 0u,
          step.atS, step.plugNumber, display->fFake.cycles, next.valid ? "" : "; the schedule is done");
    if (next.valid)
        timer->setTimeoutMS((next.atS - step.atS) * 1000);
    if (step.connect)
        display->swap_begin_gated();   // the VBL ticks again (they stop while disconnected)
}

// K11 #6: the tick body, shared by the leash (vblFired) and the DPU's vsync (vblankIrqFired). fromIrq skips the timer's
// stale-epoch guard: the leash is this source's staleness bound.
void NativeGopDisplay::vblankTick(bool fromIrq)
{
    if (fromIrq && (!fVblankArmed || softwarePaced()))
        return;   // a queued interrupt may outlive disarm or a mode change
    if (fromIrq) {
        ++fVblankIrqTicks;
        fVblankMisses = 0;
    }
    if (fPhysical) {
        pollDpHead();
        return;
    }
    if (!presentationOnline())
        return;
    uint64_t now = mach_absolute_time(), late = 0;
    if (!fromIrq && fDynamicRefresh && (!fVBLDue || now < fVBLDue))
        return;  // a callback from before cancel/rearm cannot consume the new epoch
    if (fTimedPresent) {
        if (fromIrq && fVblankArmed && !(fPowerPublished && !fPowerPublishedOn)) {
            const uint64_t stamp = __atomic_load_n(&fTimedVblankStamp, __ATOMIC_ACQUIRE);
            if (fTimedPhase.observe(stamp, fTimedPeriod, fTimedEstimate))
                ++fTimedEstimates;
        } else {
            fTimedPhase.reset();
        }
    }
    if (fVblIdle) {
        // An idle queue needs no display work. Keep only the timed-present
        // samples and the watchdog until the idle sampling deadline.
        if (fVBLDue && fVblankArmed && fPowerPublishedOn && now < fVBLDue) {
            fVBL->setTimeoutUS(2500000 / fRefreshHz);
        } else if (fVBLDue) {
            if (fVblankArmed) vblankArm(false);
            fVBL->cancelTimeout();
            fVBLDue = 0;
        }
        return;
    }
    fTickRuns++;
    if (fVBLDue && now > fVBLDue)
        absolutetime_to_nanoseconds(now - fVBLDue, &late);
    if (late > 20000000) {
        fVBLLate++;
        if (late > fVBLLateMaxNs)
            fVBLLateMaxNs = late;
    }
    swap_begin_gated();
}

void NativeGopDisplay::vblankIrqFired(OSObject *owner, IOInterruptEventSource *, int)
{
    static_cast<NativeGopDisplay *>(owner)->vblankTick(true);
}

bool NativeGopDisplay::timedVblankEligible() const
{
    return fTimedPresent && fFlipMode && fRefreshContract && !hardwarePair() &&
           fRefreshHz == pianodpu::modes::kInheritedModeHz && fDpuModeHz == fRefreshHz;
}

// (Dis)arm this instance's client at PianoDpu (the panel instance INTF1's bit, the DP head's INTF0's; PianoDpuVblank,
// PianoDpuFlipClient.h). False: the arm was refused while the line looked live (a handler without PianoDpu's serving
// state) — the caller retires the client for the boot. A disarm with nothing armed still reports the state.
bool NativeGopDisplay::vblankArm(bool arm)
{
    if (!fDpuVblankSymbol) fDpuVblankSymbol = OSSymbol::withCStringNoCopy(kPianoDpuVblankFunction);
    if (!fDpuVblankSymbol) return false;
    if (!fDpuVblank) {
        OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
        IOService *found = match ? IOService::copyMatchingService(match) : nullptr;
        if (match) match->release();
        if (!found) return false;
        fDpuVblank = found;
    }
    PianoDpuVblankRequest r{};
    r.size = sizeof r;
    r.version = kPianoDpuVblankVersion;
    r.arm = arm ? 1u : 0u;
    r.mask = fPhysical ? kPianoDpuVsyncIntf0 : kPianoDpuVsyncIntf1;
    uint64_t *timestamp = nullptr;
    if (arm && timedVblankEligible()) {
        nanoseconds_to_absolutetime(goprefresh::periodNs(fRefreshHz), &fTimedPeriod);
        nanoseconds_to_absolutetime(1000000000ull, &fTimedHorizon);
        timestamp = &fTimedVblankStamp;
    }
    const IOReturn status = fDpuVblank->callPlatformFunction(fDpuVblankSymbol, false, &r, fVblankIrq, timestamp, nullptr);
    if (!arm) {
        fVblankArmed = false;
        if (fTimedPresent) {
            __atomic_store_n(&fTimedVblankStamp, 0ull, __ATOMIC_RELAXED);
            fTimedPhase.reset();
        }
        return true;
    }
    fVblankArmed = status == kIOReturnSuccess && r.outLive;
    if (!fVblankArmed) {
        fVblankDead = true;
        GOPLOG("vblank: the DPU's vsync is not live (%#x): the software timer ticks\n", status);
    }
    return fVblankArmed;
}

void NativeGopDisplay::vblFired(OSObject *owner, IOTimerEventSource *)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    if (display->fPhysical) {
        // K11 #6: the DP head's INTF0 vsync ticks the head poll while it is armed (fVBL is the 250 ms leash: this fire
        // is one); the leash fires count the misses (three without a vsync: the 4/50 ms polls return for the boot).
        if (display->fVblankArmed) {
            if (++display->fVblankMisses >= 3 && display->vblankArm(false)) {
                display->fVblankDead = true;
                IOLog("NativeGopDisplay%s: vblank: %u head polls without an INTF0 vsync: the 4/50 ms polls\n", display->logTag(),
                      display->fVblankMisses);
            }
        }
        display->pollDpHead();
        if (display->fVBL)
            display->fVBL->setTimeoutMS(display->fVblankArmed ? 250 : display->fPlugged ? 4 : 50);
        return;
    }
    if (display->fVblankArmed) {
        if (++display->fVblankMisses >= 3 && display->vblankArm(false)) {
            display->fVblankDead = true;
            IOLog("NativeGopDisplay%s: vblank: %u ticks without a DPU vsync (SPI 83): the software timer ticks\n", display->logTag(),
                  display->fVblankMisses);
        }
    }
    display->vblankTick(false);
}

// piano-dpu-pipeline=1: each request of the family's finalized queue gets the GPU's newest sequence the first time it is seen
// here, before anything is promoted (GopSwapTickets.h). The requests are compared, never retained or read after this call.
void NativeGopDisplay::observeTickets()
{
    gopticket::Seen seen[gopticket::kSlots];
    unsigned count = 0;
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
    for (; swap && count < gopticket::kSlots; swap = at<IOMFBSwapIORequest *>(swap, kSwapNext))
        seen[count++] = {swap, at<uint32_t>(swap, kSwapID), at<uint32_t>(swap, kSwapLayers), at<uint32_t>(swap, kSwapFenceReady)};
    fTickets.observe(seen, count, swap != nullptr, ticketNowUs(), [this](uint32_t *sequence) { return gpuFence(sequence, nullptr); });
}

// AppleParavirtDisplay::clean_queue_gated: whether a queued swap is ready to be programmed.
bool NativeGopDisplay::clean_queue_gated()
{
    if (at<IOMFBSwapIORequest *>(this, kCurrentSwap) || !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst))
        return false;
    if (dropObsoleteSwaps_gated())
        return false;
    dropNoOpSwaps_gated();
    dropAbortedSwaps_gated(false);
    dropDummySwaps_gated();
    return at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr;
}

bool NativeGopDisplay::deferTimedPresent(IOMFBSwapIORequest *swap)
{
    if (!fVblankArmed || !fTimedPhase.anchor || at<uint32_t>(swap, kSwapLayers) != 1 ||
        !(at<uint32_t>(swap, kSwapFenceReady) & 1u) || (at<uint32_t>(swap, kSwapDropReasons) & ~8u) ||
        !at<IOSurface *>(swap, kSwapMainSurface))
        return false;
    const uint64_t requested = at<uint64_t>(swap, kSwapInfoA);   // IOMFB ingests this stamp in continuous time
    if (!requested)
        return false;
    const uint64_t now = mach_absolute_time();
    if (!fTimedPhase.usable(now, fTimedPeriod))
        return false;
    const uint64_t measured = fTimedPhase.measuredPeriod;
    const goptimed::Clock clock{now, mach_continuous_time(), fTimedPhase.anchor, measured ? measured : fTimedPeriod,
                                fTimedHorizon, fSubmitTimes.peek(at<uint32_t>(swap, kSwapID)), measured != 0};
    const auto decision = goptimed::decide(requested, clock);
    ++fTimedEvaluated;
    if (decision == goptimed::Decision::LatchEscape)
        ++fTimedEscapes;
    if (!goptimed::deferred(decision))
        return false;
    ++fTimedDeferred;
    return true;   // keep the head linked; the next IRQ or watchdog tick retries it
}

// AppleParavirtDisplay::swap_begin_gated: the family calls it when a swap is submitted, the VBL timer every refresh.
IOReturn NativeGopDisplay::swap_begin_gated()
{
    if (!presentationOnline())
        return kIOReturnOffline;
    if (!fVBL)
        return kIOReturnNotReady;
    if (fPhysical) {
        if (!fDpVblank || !dpGeneration())
            return kIOReturnSuccess;
    } else {
        fVBL->cancelTimeout();
    }
    if ((fDpuPanel || fDirectEnabled) && fPowerPublished && !fPowerPublishedOn) {
        if (fPipeline)
            fTickets.clear();   // nothing read before the display went off is used after it
        fVblStopped = true;
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    if (fPipeline)
        observeTickets();
    const uint64_t pacedPeriod = softwarePaced() ? refreshAbsoluteTime(goprefresh::periodNs(fRefreshHz)) : 0;
    uint64_t pacedWake = 0;
    uint64_t frames = fFrames;
    bool waitingForTime = false;
    while (clean_queue_gated()) {
        const uint64_t now = pacedPeriod ? mach_absolute_time() : 0;
        if (pacedPeriod && (pacedWake = fPresentationPace.deferUntil(now)))
            break;
        IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst);
        if (fPhysical && (at<uint32_t>(swap, kSwapDropReasons) & ~8u)) {
            dropSwap_gated(swap, false);
            ++fDropped;
            continue;
        }
        if (fTimedPresent && deferTimedPresent(swap)) {
            waitingForTime = true;
            break;
        }
        at<IOMFBSwapIORequest *>(this, kCurrentSwap) = swap;
        iomfbUpdateSwapInfoState(this, swap, 2);
        IOMFBSwapIORequest *next = at<IOMFBSwapIORequest *>(swap, kSwapNext);
        IOMFBSwapIORequest **prev = at<IOMFBSwapIORequest **>(swap, kSwapPrev);
        if (next)
            at<IOMFBSwapIORequest **>(next, kSwapPrev) = prev;
        else
            at<IOMFBSwapIORequest **>(this, kSwapQueueLast) = prev;
        *prev = next;
        if ((at<uint32_t>(swap, kSwapDropReasons) & ~8u) == 0) {
            if (pacedPeriod)
                fPresentationPace.didProgram(now, pacedPeriod);
            program_hardware_gated();
        } else {
            dropSwap_gated(swap, false);
            fDropped++;
        }
    }
    // The refresh countdown of the frame on screen (none while a swap waits for the copy thread; the copy thread skips the ones a
    // fence-covered frame does not need, GopCompose.h refreshNeeded).
    Job refresh;
    if (fFrames == frames && fRefreshPolicy && fPipe.refreshJob(&refresh))
        queueRefresh(refresh);
    // A swap's job left undrawn (its GPU fence had not passed): the whole panel again from the current state, once the GPU is done.
    if (__atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE) && fPipe.retryJob(true, &refresh)) {
        fRetries++;
        queueRefresh(refresh);
    }
    // A thumbnail that is due while no new frame comes: one refresh of the frame on screen takes it.
    if (fThumbPeriod && fThumbNext && !fThumbRequested && mach_absolute_time() >= fThumbNext && fPipe.forcedRefreshJob(&refresh)) {
        fThumbRequested = true;
        queueRefresh(refresh);
    }
    switch (gopcompose::queueTick(at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr,
                                  at<IOMFBSwapIORequest *>(this, kCurrentSwap) != nullptr)) {
    case gopcompose::QueueTick::Behind:
        fBehind++;
        break;
    case gopcompose::QueueTick::Stalled:
        if (!waitingForTime)
            fStalled++;
        break;
    case gopcompose::QueueTick::Idle:
        break;
    }
    // About every 10 s while swaps arrive (by the clock since 2026-11-12: the tick stops while nothing moves, so counting its calls no
    // longer measures time; a period that spans such a stop is longer, and its length is logged).
    fTicks++;
    const uint64_t reportNow = mach_absolute_time();
    uint64_t tenSeconds = 0;
    nanoseconds_to_absolutetime(10000000000ull, &tenSeconds);
    if (!fReportNext) {
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
    }
    if (reportNow >= fReportNext && fSubmitted + fFrames + fDropped + fStalled != fReported) {
        fReported = fSubmitted + fFrames + fDropped + fStalled;
        uint64_t periodNs = 0;
        absolutetime_to_nanoseconds(reportNow - fReportStart, &periodNs);
        fReportStart = reportNow;
        fReportNext = reportNow + tenSeconds;
        GOPLOG("period %llu ms: %llu VBL ticks, %llu times the tick stopped while nothing moved%s\n", periodNs / 1000000, fTickRuns,
              fIdleStops, fVblIdleStop || fFlipMode ? "" : " (native-gop-display-vbl < 2: it runs while the display is on)");
        if (fTimedPresent) {
            const bool phase = fTimedPhase.usable(reportNow, fTimedPeriod);
            uint64_t measuredNs = 0;
            if (phase && fTimedPhase.measuredPeriod)
                absolutetime_to_nanoseconds(fTimedPhase.measuredPeriod, &measuredNs);
            GOPLOG("timed-present: mode=%u phase=%u evaluated=%llu deferred=%llu escapes=%llu estimates=%llu period_ns=%llu (since start)\n",
                   fTimedEstimate ? 2u : 1u, unsigned(phase), fTimedEvaluated, fTimedDeferred, fTimedEscapes, fTimedEstimates, measuredNs);
        }
        fTickRuns = fIdleStops = 0;
        if (fDamageMode) {
            const uint64_t damageFrames = fDamageCopies + fDamageNothing + fWholeNoRegion + fWholeUncovered + fWholePeriodic + fWholeOther;
            GOPLOG("damage: %llu of %llu frames from their dirty regions, mean %llu.%llu%% of the panel, %llu us mean, %llu us max "
                  "(%llu with nothing of the frame to draw, %llu refreshes of what was drawn); whole: %llu without a region, %llu not "
                  "fence-covered, %llu periodic, %llu other (first, after a flip or an undrawn frame, damage off); %llu of %llu new "
                  "frames named a region; audit %llu points, %llu differed%s\n",
                  fDamageCopies, damageFrames,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) / 10 : 0,
                  fDamageCopies ? fDamagePixels * 1000 / fDamageCopies / (fVideo.v_width * fVideo.v_height) % 10 : 0,
                  fDamageCopies ? fDamageNs / fDamageCopies / 1000 : 0, fDamageMaxNs / 1000, fDamageNothing, fDamageRefreshes,
                  fWholeNoRegion, fWholeUncovered, fWholePeriodic, fWholeOther, fDirtyFrames, fPeriodFrames,
                  fAuditSamples, fAuditMismatches, fDamageAuditOff ? " (damage off for this boot)" : "");
            fDamageCopies = fDamageNs = fDamageMaxNs = fDamagePixels = fDamageNothing = fDamageRefreshes = 0;
            fWholeNoRegion = fWholeUncovered = fWholePeriodic = fWholeOther = fDirtyFrames = fPeriodFrames = 0;
            fAuditSamples = fAuditMismatches = 0;
        }
        GOPLOG("%llu swaps submitted, %llu shown, %llu dropped, %llu ticks stalled (current %p), last frame %llu.%llu%% "
              "non-black mean #%06llx centre #%06llx; %llu copies mean %llu us (prepare %llu read %llu convert %llu write %llu) max %llu us, "
              "%llu waits released\n",
              fSubmitted, fFrames, fDropped, fStalled, at<IOMFBSwapIORequest *>(this, kCurrentSwap), fLastLitPerMille / 10,
              fLastLitPerMille % 10, fLastMean, fLastCenter,
              fCopies, fCopies ? fCopyNs / fCopies / 1000 : 0, fCopies ? fPrepareNs / fCopies / 1000 : 0,
              fCopies ? fReadNs / fCopies / 1000 : 0, fCopies ? fConvertNs / fCopies / 1000 : 0, fCopies ? fWriteNs / fCopies / 1000 : 0,
              fCopyMaxNs / 1000, fWaitReleased);
        uint64_t reportNs=0;
        absolutetime_to_nanoseconds(reportNow, &reportNs);
        const PianoGpuQualificationDisplay evidence={reportNs/1000,periodNs/1000,fSubmitted,fFrames,fDropped,fCopies,
            fCopies?fCopyNs/fCopies/1000:0,fCopyMaxNs/1000,fCopies?fPrepareNs/fCopies/1000:0,
            fCopies?fReadNs/fCopies/1000:0,fCopies?fConvertNs/fCopies/1000:0,fCopies?fWriteNs/fCopies/1000:0};
        qualificationDisplay(&evidence);
        if (fCopiesSkipped)
            GOPLOG("%llu copies skipped for newer ones\n", fCopiesSkipped);
        GOPLOG("at most %llu frames in a second\n", fPeakFps);
        const bool cursorPlane = cursorPlaneEnabled();
        const uint64_t planeSwaps = __atomic_load_n(&fPlaneSwaps, __ATOMIC_RELAXED);
        const uint64_t planeMoves = __atomic_load_n(&fPlaneMoves, __ATOMIC_RELAXED);
        uint64_t refused[unsigned(PianoDpuCursorResult::count)] = {}, totalRefused = 0;
        for (unsigned i = 1; i < unsigned(PianoDpuCursorResult::count); ++i) {
            refused[i] = __atomic_load_n(&fPlaneRefusals[i], __ATOMIC_RELAXED);
            totalRefused += refused[i];
        }
        const uint64_t flipNow[] = {fFlipCopies, fCursorForced, fReadOnlyPrepares, fMapFailures, planeSwaps, planeMoves,
                                    uint64_t(cursorPlane), totalRefused};
        const bool flipChanged = memcmp(flipNow, fFlipLogged, sizeof flipNow) != 0;
        if (fFlipMode && (flipChanged || reportNow >= fFlipLogNext)) {
            char refusals[512];
            size_t used = 0;
            refusals[0] = 0;
            for (unsigned i = 1; i < unsigned(PianoDpuCursorResult::count) && used < sizeof refusals; ++i) {
                if (!refused[i]) continue;
                used += size_t(snprintf(refusals + used, sizeof refusals - used, "%s%s=%llu", used ? "," : "",
                                        kPianoDpuCursorResults[i], static_cast<unsigned long long>(refused[i])));
            }
            GOPLOG("flip mode: %llu swaps flipped (no copy, no refresh copies; %llu '&BGA' plane 0), %llu copied (PianoDpu refused "
                  "them, is not serving, or a cursor was on the panel: %llu); surface maps: %llu prepared read-only, %llu failed; "
                  "cursor_plane=%s plane_swaps=%llu plane_moves=%llu plane_surface_changes=%llu plane_seed_changes=%llu "
                  "plane_cache_mode=%#x refusals=%s\n",
                  fFlips, fLosslessFlips, fFlipCopies, fCursorForced, fReadOnlyPrepares, fMapFailures, cursorPlane ? "on" : "off",
                  static_cast<unsigned long long>(planeSwaps), static_cast<unsigned long long>(planeMoves),
                  static_cast<unsigned long long>(__atomic_load_n(&fPlaneSurfaceChanges, __ATOMIC_RELAXED)),
                  static_cast<unsigned long long>(__atomic_load_n(&fPlaneSeedChanges, __ATOMIC_RELAXED)),
                  __atomic_load_n(&fPlaneCacheMode, __ATOMIC_RELAXED), used ? refusals : "none");
            memcpy(fFlipLogged, flipNow, sizeof flipNow);
            fFlipLogNext = reportNow + 6 * tenSeconds;
        }
        if (fCursorJobs)
            GOPLOG("cursor: %llu updates of its old and new rectangles, mean %llu us max %llu us, last at (%d, %d)\n", fCursorJobs,
                  fCursorNs / fCursorJobs / 1000, fCursorMaxNs / 1000, fCursorX, fCursorY);
        if (fDeferred || fBehind)
            GOPLOG("%llu swaps completed once the copy thread was done (native-gop-display-defer=%u), mean %llu us max %llu us after "
                  "they were programmed; %llu times a newer swap was queued behind the one waiting (not stalls)\n", fDeferred, fDefer,
                  fDeferred ? fDeferNs / fDeferred / 1000 : 0, fDeferMaxNs / 1000, fBehind);
        if (fPipeline) {
            const gopticket::Stats &s = fTickets.stats, &p = fTicketsReported;
            const uint64_t used = s.used - p.used;
            GOPLOG("pipeline: use=%u tickets %llu (ready mask set %llu clear %llu, layers main-only %llu other %llu); PROGRAM took "
                   "%llu (%llu queued before it, mean lead %llu us; %llu excluded later GPU work, %llu sequences); no ticket %llu, "
                   "switch off %llu, stale %llu, ahead %llu, no answer %llu; pruned %llu cleared %llu failed %llu overflow %llu\n",
                   __atomic_load_n(&fPipelineUse, __ATOMIC_ACQUIRE), s.captured - p.captured, s.readySet - p.readySet,
                   s.readyClear - p.readyClear, s.mainOnly - p.mainOnly, s.otherLayers - p.otherLayers, used,
                   s.overlapped - p.overlapped, used ? (s.leadUs - p.leadUs) / used : 0, s.early - p.early, s.excluded - p.excluded,
                   s.program - p.program, s.off - p.off, s.stale - p.stale, s.ahead - p.ahead, s.noAnswer - p.noAnswer,
                   s.pruned - p.pruned, s.cleared - p.cleared, s.failed - p.failed, s.overflow - p.overflow);
            fTicketsReported = s;
        }
        if (fRefreshSkipped)
            GOPLOG("%llu refresh copies not needed (their frame's fence wait saw the GPU done)\n", fRefreshSkipped);
        if (fUnfinishedJobs || fRetries || fRefreshAborts)
            GOPLOG("%llu jobs left undrawn (the GPU had not finished their frame within %u ms: the previous one stayed), %llu tick "
                  "retries, %llu refresh copies cut short by a swap\n", fUnfinishedJobs, fGpuFenceWaitMs, fRetries, fRefreshAborts);
        fUnfinishedJobs = fRetries = fRefreshAborts = 0;
        fCursorJobs = fCursorNs = fCursorMaxNs = fDeferred = fDeferNs = fDeferMaxNs = fBehind = 0;
        if (fSubmitMatches || fSubmitMisses)
            GOPLOG("%llu swaps from submit to programmed mean %llu us max %llu us, %llu unmatched PROGRAMs\n",
                  fSubmitMatches, fSubmitMatches ? fSubmitNs / fSubmitMatches / 1000 : 0,
                  fSubmitMaxNs / 1000, fSubmitMisses);
        GOPLOG("scheduling: %llu copy wakeups over 20 ms (longest %llu ms), %llu VBL ticks over 20 ms late (latest by %llu ms)\n",
              fWakeLate, fWakeMaxNs / 1000000, fVBLLate, fVBLLateMaxNs / 1000000);
        if (fGpuWaits)
            GOPLOG("%llu copies waited for the GPU's fence, mean %llu us max %llu us, %llu gave up after %u ms; event %llu "
                  "slice %llu (completed fence waits by IRQ wake or safety poll)\n", fGpuWaits,
                  fGpuWaitNs / fGpuWaits / 1000, fGpuWaitMaxNs / 1000, fGpuTimeouts, fGpuFenceWaitMs, fGpuEventWakes,
                  fGpuSliceWakes);
        if (!fExternal) {
            const auto watchWakes = __atomic_exchange_n(&gGpuWatchWakes, 0, __ATOMIC_RELAXED);
            const auto watchTimeouts = __atomic_exchange_n(&gGpuWatchTimeouts, 0, __ATOMIC_RELAXED);
            if (watchWakes || watchTimeouts)
                GOPLOG("display fence watch: %llu ready, %llu safety timeouts\n", watchWakes, watchTimeouts);
        }
        if (fFrameInfoMode) {
            const auto &f = fFrameInfoStats;
            if (f.stamped + f.unstamped + f.packets != fFrameInfoLogged) {
                fFrameInfoLogged = f.stamped + f.unstamped + f.packets;
                GOPLOG("frame info: mode %u phase %d us send %u; since boot %llu schema queries, %llu masks (%llu refused), %llu swaps "
                       "reported with their latch, %llu without one (not flipped or send 0: nothing sent; %llu latched while send 0), "
                       "%llu packets, %llu send errors, %llu times that did not advance\n", fFrameInfoMode,
                       __atomic_load_n(&fFrameInfoPhaseUs, __ATOMIC_ACQUIRE), __atomic_load_n(&fFrameInfoSend, __ATOMIC_ACQUIRE),
                       __atomic_load_n(&fFrameInfoStats.queries, __ATOMIC_RELAXED), f.masks, f.badMasks, f.stamped, f.unstamped,
                       f.held, f.packets, f.sendErrors, f.notAdvancing);
            }
        }
        if (fLateBoostRegistered) {
            // Totals since boot (the worker's own counters, read without its lock: a line may be one wait behind).
            const uint64_t late = fLateBoost.lateWaits, sent = fLateBoostSent;
            if (late + sent + fLateBoostRefused + fLateBoostFailed != fLateBoostLogged) {
                fLateBoostLogged = late + sent + fLateBoostRefused + fLateBoostFailed;
                GOPLOG("late boost: %u MHz (machdep.native_gop_late_boost; 0: off); since boot %llu fence waits of %u us or more, "
                       "%llu boosts begun, %llu requests taken, %llu refused (machdep.piano_gpu_boost=0), %llu failed%s\n",
                       __atomic_load_n(&fLateBoostMhz, __ATOMIC_ACQUIRE), late, goplateboost::kEnterUs, fLateBoost.begun, sent,
                       fLateBoostRefused, fLateBoostFailed,
                       fLateBoostUnsupported ? "; PianoA830 runs without piano-gpu-boost=1: no request is sent" : "");
            }
        }
        if (__atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE) != gopfence::Unavailable) {
            FencePollTiming samples[2];
            IOLockLock(fCopyLock);
            for (unsigned arm = 0; arm < 2; ++arm) {
                samples[arm] = fFencePollTiming[arm];
                fFencePollTiming[arm] = {};
            }
            IOLockUnlock(fCopyLock);
            for (unsigned arm = 0; arm < 2; ++arm) {
                const auto &s = samples[arm];
                if (s.waits)
                    GOPLOG("GPU fence poll %s: %llu waits, %llu sleeps, %llu us total sleep, %llu sleeps over 2 ms\n",
                           arm ? "deadline" : "legacy", s.waits, s.sleeps, s.sleepNs / 1000, s.lateSleeps);
            }
        }
        if (fCopyMode) {   // what the copy mode saved: refresh copies not made (at this period's mean copy time), the reads' cost
            const uint64_t mean = fCopies ? fCopyNs / fCopies : 0;
            GOPLOG("copy mode %#x: %llu refresh copies skipped (about %llu ms of copying saved, mean copy %llu us); "
                  "%llu cache invalidations mean %llu us%s\n", fCopyMode, fRefreshSkipped, fRefreshSkipped * mean / 1000000, mean / 1000,
                  fInvalidates, fInvalidates ? fInvalidateNs / fInvalidates / 1000 : 0,
                  fCachedMapRefused ? " (a cacheable mapping was refused: those surfaces read uncached)" : "");
            fInvalidates = fInvalidateNs = 0;
        }
        if (fCopyAB) {
            GOPLOG("copy A/B: uncached %llu copies, read mean %llu us, copy mean %llu us; cached %llu copies, read mean %llu us, "
                  "copy mean %llu us; %llu switches; next period %s\n", fAbReads[0], fAbReads[0] ? fAbReadNs[0] / fAbReads[0] / 1000 : 0,
                  fAbReads[0] ? fAbCopyNs[0] / fAbReads[0] / 1000 : 0, fAbReads[1], fAbReads[1] ? fAbReadNs[1] / fAbReads[1] / 1000 : 0,
                  fAbReads[1] ? fAbCopyNs[1] / fAbReads[1] / 1000 : 0, fAbSwitches,
                  (fCopyModeWanted & kCopyCachedRead) ? "uncached" : "cached");
            fAbReads[0] = fAbReads[1] = fAbReadNs[0] = fAbReadNs[1] = fAbCopyNs[0] = fAbCopyNs[1] = 0;
            __atomic_store_n(&fCopyModeWanted, fCopyModeWanted ^ kCopyCachedRead, __ATOMIC_RELEASE);
        }
        fRefreshSkipped = 0;
        fGpuWaits = fGpuWaitNs = fGpuWaitMaxNs = fGpuTimeouts = 0;
        fGpuEventWakes = fGpuSliceWakes = 0;
        fSubmitMatches = fSubmitMisses = fSubmitNs = fSubmitMaxNs = 0;
        fPeakFps = 0;
        fWakeLate = fWakeMaxNs = fVBLLate = fVBLLateMaxNs = 0;
        fCopies = fCopyNs = fCopyMaxNs = fPrepareNs = fReadNs = fConvertNs = fWriteNs = 0;
    }
    if (fPhysical)
        return kIOReturnSuccess;
    // D6: no tick while the second display is disconnected and nothing is queued (a submitted swap calls this anyway).
    if (fExternal && !fPlugged && !at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)) {
        if (fVblankArmed) vblankArm(false);   // K11 #6: the stops disarm the vsync client with the tick
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    // No queue tick while nothing needs one. Completion and new swaps call this directly.
    if (gopcompose::vblIdleStops(fFlipMode || fVblIdleStop, fPipe.refreshLeft, __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE),
                                 fWaitingSwap != nullptr, at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr)) {
        if (!fVblIdle)
            fIdleStops++;
        fVblIdle = true;
        // The queue can empty between every pair of swaps. Give mode 2 a full
        // calibration window across those gaps, with room for the first edge.
        if (!fExternal && fPowerPublished && fPowerPublishedOn && fTimedEstimate && timedVblankEligible() &&
            vblankReady() && (fVblankArmed || vblankArm(true))) {
            fVBLDue = mach_absolute_time() + fTimedPeriod * (goptimed::VblankPhase::kSpanFrames + 2);
            return fVBL->setTimeoutUS(2500000 / fRefreshHz);
        }
        if (fVblankArmed) vblankArm(false);
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    if (fVblIdle)
        fVBLDue = 0;   // the idle deadline is not part of the active refresh grid
    fVblIdle = false;
    // The display off: no tick while nothing needs one (the panel is dark; a submitted swap calls this anyway, the power-on restarts it).
    if (gopcompose::vblStops(fVblDarkStop, fPowerPublished && !fPowerPublishedOn, fPipe.refreshLeft,
                             __atomic_load_n(&fUnfinished, __ATOMIC_ACQUIRE), fWaitingSwap != nullptr,
                             at<IOMFBSwapIORequest *>(this, kSwapQueueFirst) != nullptr)) {
        if (!fVblStopped && (++fVblStops <= 4 || fVblStops % 64 == 0))
            GOPLOG("display off: the VBL tick stopped, nothing queued or to refresh (stop %u; native-gop-display-vbl=0 keeps it)\n", fVblStops);
        fVblStopped = true;
        if (fVblankArmed) vblankArm(false);   // K11 #6: dark means no vsync kicks either
        fVBLDue = 0;
        return kIOReturnSuccess;
    }
    fVblStopped = false;
    uint64_t period;
    nanoseconds_to_absolutetime(1000000000ULL / fRefreshHz, &period);
    // K11 #6: the DPU's vsync (SPI 83) ticks while its interrupt is live: the client armed, fVBL the leash only (2.5
    // frames without a vsync: one miss; three: the software timer returns). The tick runs at the true frame start now,
    // so the refresh grid keeps its phase through fVBLDue.
    if (vblankReady()) {
        if (!fVblankArmed) vblankArm(true);
        if (fVblankArmed) {
            fVBLDue = fRefreshContract ? goprefresh::nextDeadline(fVBLDue, mach_absolute_time(), period)
                                       : mach_absolute_time() + period;
            return fVBL->setTimeoutUS(2500000 / fRefreshHz);
        }
    } else if (fVblankArmed)
        vblankArm(false);
    if (fRefreshContract) {   // GopRefresh.h nextDeadline: on a grid one period apart; a submission mid-period keeps the phase
        fVBLDue = pacedWake ? pacedWake : goprefresh::nextDeadline(fVBLDue, mach_absolute_time(), period);
        return fVBL->wakeAtTime(fVBLDue);
    }
    fVBLDue = mach_absolute_time() + period;
    return fVBL->setTimeoutUS(1000000 / fRefreshHz);
}

// CoreAnimation asks swap_wait, without blocking, whether its last swaps are done before it composes the next frame. The family
// answers kIOReturnBusy for the last completed swap as long as no later one replaces it (a display controller is still scanning it
// out). Here the panel shows a copy, so it is done: told it is busy, WindowServer updated at about 10 frames a second however little
// it drew (measured with the VM-era display kext). The surfaces themselves stay on their layers (the family hands one back only when a
// later swap replaces it, and such a swap waits while the copy thread reads it: GopCompose.h admitSwap).
IOReturn NativeGopDisplay::swap_wait(IOMobileFramebufferUserClient *client, unsigned int swapID, unsigned int options, unsigned int timeout)
{
    if (!presentationOnline())
        return kIOReturnOffline;
    IOReturn result = IOMobileFramebufferLegacy::swap_wait(client, swapID, options, timeout);
    if (!presentationOnline())
        return kIOReturnOffline;
    if (result == kIOReturnBusy && (options & 0x7fffffffu) == 0 && swapID == at<uint32_t>(this, kLastCompletedSwap) &&
        !__atomic_load_n(&fDirectMayFetch, __ATOMIC_ACQUIRE)) {
        fWaitReleased++;
        return kIOReturnSuccess;
    }
    if (result != kIOReturnSuccess && (++fWaitFailures <= 20 || fWaitFailures % 1000 == 0))
        GOPLOG("swap_wait(%u, 0x%x, %u) = 0x%x (%llu failures): last %u power %u/%u powered %u started 0x%x current %p queue %p\n",
              swapID, options, timeout, result, fWaitFailures, at<uint32_t>(this, kLastCompletedSwap), at<uint32_t>(this, kSystemPowerState),
              at<uint32_t>(this, kAPIPowerState), at<uint32_t>(this, kHardwarePowered), at<uint8_t>(this, kHardwareStarted),
              at<IOMFBSwapIORequest *>(this, kCurrentSwap), at<IOMFBSwapIORequest *>(this, kSwapQueueFirst));
    return result;
}

// Diagnostic: record entry before the family can program the swap synchronously.
// This interval includes queueing, so it is not an IOSurface fence duration.
IOReturn NativeGopDisplay::swap_submit(IOMFBSwapRec *rec, IOUserClient *client, unsigned int *out)
{
    if (fPhysical) {
        uint64_t generation = dpGeneration();
        if (!generation || !fModeWorkLoop)
            return kIOReturnOffline;
        // The generation must still match when the family actually queues the swap.
        return fModeWorkLoop->runAction([](OSObject *owner, void *record, void *user, void *result, void *epoch) {
            auto *display = static_cast<NativeGopDisplay *>(owner);
            if (!display->presentationOnline() || display->dpGeneration() != *static_cast<const uint64_t *>(epoch))
                return IOReturn(kIOReturnOffline);
            if (record)
                display->fSubmitTimes.record(gopsubmit::diagnosticID(static_cast<IOMFBSwapRec *>(record), NATIVE_GOP_IOMFB_ABI),
                                             mach_absolute_time());
            return display->IOMobileFramebufferLegacy::swap_submit(static_cast<IOMFBSwapRec *>(record),
                static_cast<IOUserClient *>(user), static_cast<unsigned int *>(result));
        }, this, rec, client, out, &generation);
    }
    if (!presentationOnline())
        return kIOReturnOffline;
    if (rec)
        fSubmitTimes.record(gopsubmit::diagnosticID(rec, NATIVE_GOP_IOMFB_ABI), mach_absolute_time());
    if (rec && fBacklightCallout)
        swapBrightness(reinterpret_cast<const uint8_t *>(rec));
    return IOMobileFramebufferLegacy::swap_submit(rec, client, out);
}

// AppleParavirtDisplay::do_power_state_change_gated: the display is on while both the system and WindowServer (setAPIPowerState)
// want it on; each change goes to WindowServer as a power state notification. The copy worker orders the opt-in physical
// transition around the jobs it presents, outside this gate.
IOReturn NativeGopDisplay::do_power_state_change_gated()
{
#if NATIVE_GOP_IOMFB_ABI == 2
    static_assert(gopswapinfo::kSwapInfoHeld(2) + 6 == sizeof(IOMobileFramebufferLegacy));
    // Pin the first driver field and the hold ring past the generated base.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
    static_assert(__builtin_offsetof(NativeGopDisplay, fRefreshHz) >= sizeof(IOMobileFramebufferLegacy));
    static_assert(__builtin_offsetof(NativeGopDisplay, fSwapInfo) >= sizeof(IOMobileFramebufferLegacy));
#pragma clang diagnostic pop
#endif
    if (!presentationOnline())
        return kIOReturnSuccess;
    bool on = at<uint32_t>(this, kSystemPowerState) && at<uint32_t>(this, kAPIPowerState);
    if (fTimedPresent && (!on || on != fDisplayOn)) {
        __atomic_store_n(&fTimedVblankStamp, 0ull, __ATOMIC_RELAXED);
        fTimedPhase.reset();
    }
    if (fPipeline && !on)
        fTickets.clear();
    if (!fExternal) {
        IOLockLock(fCopyLock);
        if (fCapture.setPower(on))
            fPanelNeedsFull = true;
        IOLockUnlock(fCopyLock);
    }
    if (fDpuNightShift && fNightShiftPower != int(on)) {
        const IOReturn status = nightShiftCall("PianoDpuNightShiftPower", reinterpret_cast<void *>(uintptr_t(on)));
        if (status == kIOReturnSuccess)
            fNightShiftPower = int(on);
        else
            GOPLOG("display %s: Night Shift power notification failed (%#x)\n", on ? "on" : "off", status);
    }
    if (fDirectEnabled && !on && !pausePresentation())
        return kIOReturnIOError;
    if (fDpuPanel || fDirectEnabled) {
        if (!on) {
            publishDisplayPower(false);
            if (fBacklightCallout)
                backlightCallout(false);
        }
        IOLockLock(fCopyLock);
        fPanelSystem = at<uint32_t>(this, kSystemPowerState);
        fPanelAPI = at<uint32_t>(this, kAPIPowerState);
        if (fPanelPower.request(on))
            IOLockWakeup(fCopyLock, &fSlot, true);
        const bool publishOn = on && fPanelPower.canPresent();
        IOLockUnlock(fCopyLock);
        if (fDirectEnabled && !on)
            resumePresentation();
        if (!on)
            dpuIdleDisplay(false);
        if (publishOn) {
            darkIdleLit();   // piano-dark-idle: the drivers back at their lit state first (the GPU's DDR vote before 120 Hz)
            dpuIdleDisplay(true);
            publishDisplayPower(true);
            if (fBacklightCallout)
                backlightCallout(true);
        }
    } else {
        if (on) {
            darkIdleLit();          // piano-dark-idle: the drivers back at their lit state first (the GPU's DDR vote before 120 Hz)
            dpuIdleDisplay(true);   // the panel back at 120 Hz before anything lights the backlight
        }
        if (!fExternal)
            publishDisplayPower(on);
        if (fBacklightCallout)
            backlightCallout(on);
        if (!on)
            dpuIdleDisplay(false);  // after the backlight is dark
    }
    if (fModeGateAttached)
        fModeGate->commandWakeup(&fPanelPower, false);
    if (on == fDisplayOn)
        return kIOReturnSuccess;
    fDisplayOn = on;
    at<uint32_t>(this, kHardwarePowered) = on;
    const bool holdChanged = gopswapinfo::setHeld<NATIVE_GOP_IOMFB_ABI>(this, fSwapInfoHoldEnabled, !on);
    if (holdChanged)
        __atomic_store_n(&gSwapInfoStats.holding, !on, __ATOMIC_RELAXED);
    GOPLOG("display %s\n", on ? "on" : "off");
    powerstate_notify(true, on);
    // Send the wake backlog before restarting an idle tick. There may be no
    // pending swap to drive a notification after a long sleep.
    if (on && holdChanged)
        flushSwapInfo_gated();
    if (on && !fDpuPanel && !fDirectEnabled && (fVblStopped || fVblIdle))
        swap_begin_gated();
    return kIOReturnSuccess;
}

// The PianoDpu slice service, looked up at once (now) or at most once a second (the swap
// path), retained once found.
IOService *NativeGopDisplay::dpuService(bool now)
{
    IOService *found = __atomic_load_n(&fDpuSlices, __ATOMIC_ACQUIRE);
    if (found)
        return found;
    if (!now) {
        const uint64_t t = mach_absolute_time();
        if (t < fDpuSlicesLookupNext)
            return nullptr;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fDpuSlicesLookupNext = t + second;
    }
    OSDictionary *match = IOService::serviceMatching("PianoDpu");
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    if (!dpu)
        return nullptr;
    if (!__atomic_compare_exchange_n(&fDpuSlices, &found, dpu, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {   // another caller was first
        dpu->release();
        return found;
    }
    GOPLOG("PianoDpu service found: %s\n", dpu->getName());
    return dpu;
}

// PianoDpu's idle refresh (DpuIdle.h): the display power. On returns once the panel runs the published 120 Hz again (PianoDpu
// bounds the wait: 150 ms; from a 10 Hz dark rate, or behind a transaction still in flight, up to ~0.7 s), so the backlight
// never lights a stretched frame; off only records it (the dark rate follows). Every
// change is sent, whatever PianoDpu's state: it answers Unsupported at once when its idle refresh cannot run on this boot.
void NativeGopDisplay::dpuIdleDisplay(bool on)
{
    if (!fDpuIdle || !fDpuIdleDisplaySymbol)
        return;
    IOService *dpu = dpuService(on);
    if (!dpu)
        return;
    const IOReturn status = dpu->callPlatformFunction(fDpuIdleDisplaySymbol, false, reinterpret_cast<void *>(uintptr_t(on)), nullptr,
                                                      nullptr, nullptr);
    if (status == kIOReturnTimeout)
        GOPLOG("display on: PianoDpu's idle refresh was not back at 120 Hz within its wait; the backlight goes on anyway\n");
}

// Every call: "piano-display-power" (PianoPolicy, PianoBacklight, PianoKeyboard read it), and on a change of it a property-change
// message to the interested clients. Their handlers run here, inside the framebuffer's gated power change: they only record it.
void NativeGopDisplay::publishDisplayPower(bool on)
{
    if (fWakeFrameSync && !on)
        __atomic_store_n(&fWakeFrameOffAt, mach_absolute_time(), __ATOMIC_RELEASE);
    setProperty("piano-display-power", on);
    if (fPowerPublished && on == fPowerPublishedOn)
        return;
    if (!on && fVblIdle && fVBLDue && fVblankArmed) {
        vblankArm(false);
        fVBL->cancelTimeout();
        fVBLDue = 0;
    }
    if (!on) __atomic_store_n(&fCursorDisplayOff, true, __ATOMIC_RELEASE);
    if (fFlipMode && !fExternal) {
        if (auto *dpu = dpuService(false)) {
            PianoDpuCursorRequest cursor{};
            cursor.op = on ? PianoDpuCursorOp::displayOn : PianoDpuCursorOp::displayOff;
            if (sendCursor(dpu, cursor) == kIOReturnOffline)
                markScaleTerminal();
        }
    }
    if (on) __atomic_store_n(&fCursorDisplayOff, false, __ATOMIC_RELEASE);
    fPowerPublished = true;
    fPowerPublishedOn = on;
    messageClients(kIOMessageServicePropertyChange, const_cast<char *>("piano-display-power"));
    if (!on)
        darkIdleDark();   // piano-dark-idle: the drivers' dark branches follow this message
}

// piano-backlight=2: every call, with both power states as they are (PianoBacklight logs their raw values, so an intermediate state
// WindowServer might use for dimming shows up), only records a request there: nothing waits for the backlight's I2C.
// The double as signed 16.16 with integer operations only (kernel code; the same as PianoBacklight's nitsFixedFromDouble, whose
// host test covers it): 0 for a negative, zero, NaN or infinite value, saturated at INT32_MAX.
static inline int32_t swapNitsFixed(uint64_t bits)
{
    const uint32_t exponent = uint32_t(bits >> 52) & 0x7ffu;
    if ((bits >> 63) || exponent == 0 || exponent == 0x7ffu)
        return 0;
    const uint64_t mantissa = (bits & ((uint64_t(1) << 52) - 1)) | (uint64_t(1) << 52);
    const int shift = int(exponent) - 1075 + 16;
    if (shift >= 0)
        return shift > 10 ? INT32_MAX : (mantissa << shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa << shift);
    return shift <= -64 ? 0 : (mantissa >> -shift) > uint64_t(INT32_MAX) ? INT32_MAX : int32_t(mantissa >> -shift);
}

// 2026-11-21: a swap that carries WindowServer's brightness (CoreBrightness's slider, keys and ramps) hands the nits, as 16.16,
// to PianoBacklight, which clamps, tells the user's moves from the ramps and applies them (BRIGHTNESS-SLIDER.md).
void NativeGopDisplay::swapBrightness(const uint8_t *rec)
{
    if (!kRecBrightnessKnown || !(rec[kRecBrightnessSet] & 1))
        return;
    uint64_t bits = 0;
    memcpy(&bits, rec + kRecBrightnessNits, sizeof bits);
    const int32_t fixed = swapNitsFixed(bits);
    if (fixed == fSwapNitsLast)
        return;
    fSwapNitsLast = fixed;
    if (!fBacklight) {
        OSDictionary *match = IOService::serviceMatching(pianobacklight::kServiceClass);
        IOService *backlight = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!backlight)
            return;
        fBacklight = backlight;
    }
    const IOReturn r = fBacklight->callPlatformFunction("PianoBacklightNits", false, reinterpret_cast<void *>(uintptr_t(uint32_t(fixed))),
                                                        nullptr, nullptr, nullptr);
    if (++fSwapNitsSent <= 8 || fSwapNitsSent % 64 == 0)
        GOPLOG("PianoSwapBrightnessV1 swap brightness 16.16 %d to PianoBacklight: %#x (%u sent)\n", fixed, r, fSwapNitsSent);
}

void NativeGopDisplay::backlightCallout(bool on)
{
    if (!fBacklight) {
        OSDictionary *match = IOService::serviceMatching(pianobacklight::kServiceClass);
        IOService *backlight = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!backlight) {
            GOPLOG("display %s: no PianoBacklight service yet (it reads piano-display-power when it starts)\n",
                  on ? "on" : "off");
            return;
        }
        fBacklight = backlight;
    }
    const uintptr_t system = at<uint32_t>(this, kSystemPowerState), api = at<uint32_t>(this, kAPIPowerState);
    fBacklight->callPlatformFunction("PianoBacklightDisplay", false, reinterpret_cast<void *>(uintptr_t(on)),
                                     reinterpret_cast<void *>(system), reinterpret_cast<void *>(api), nullptr);
}

// The copy worker drains the in-flight job before it gets here. On wake the
// work loop publishes display power and allows the backlight to light again.
void NativeGopDisplay::setPanelPower(bool on, uintptr_t system, uintptr_t api)
{
    void *const enable = reinterpret_cast<void *>(uintptr_t(on));
    if (on) {
        if (fPanelNeedsWake) {
            fPanelNeedsWake = false;
            IOService *dpu = dpuService(true);
            const IOReturn result = dpu ? dpu->callPlatformFunction("PianoDpuPanel", false, enable, nullptr, nullptr, nullptr)
                                        : kIOReturnNotReady;
            if (result != kIOReturnSuccess) {
                fPanelBacklightOnly = true;
                GOPLOG("panel wake failed (%#x), using backlight-only power for this boot\n", result);
            }
        }
        if (fPanelTouch)
            fPanelTouch->callPlatformFunction(pianotouch::kFunctionPanel, false, enable, nullptr, nullptr, nullptr);
        OSSafeReleaseNULL(fPanelTouch);
        return;
    }

    if (fPanelBacklightOnly)
        return;   // the display gate has already queued the backlight blank
    IOService *dpu = dpuService(true);
    IOService *backlight = pianobacklight::service();
    if (!dpu || !backlight || !fBacklightCallout || backlight->callPlatformFunction(
            pianobacklight::kFunctionDisplay, false, nullptr, reinterpret_cast<void *>(system), reinterpret_cast<void *>(api),
            this) != kIOReturnSuccess) {
        GOPLOG("panel sleep refused: DPU service or confirmed backlight blank unavailable\n");
        return;
    }
    // PianoDpu's display-off gate (machdep.piano_dpu_panel bit 0 with piano-dark-idle bit 0): not wanted now, the backlight-only
    // display off stands and the touch keeps scanning (an older PianoDpu without the query answers unsupported: go on as before).
    if (dpu->callPlatformFunction("PianoDpuPanelWanted", false, nullptr, nullptr, nullptr, nullptr) == kIOReturnNotReady)
        return;
    if (fPanelWantsTouch) {
        if (!fPanelTouch) {
            OSDictionary *match = IOService::serviceMatching(pianotouch::kServiceClass);
            fPanelTouch = match ? IOService::copyMatchingService(match) : nullptr;
            OSSafeReleaseNULL(match);
        }
        if (!fPanelTouch || fPanelTouch->callPlatformFunction(pianotouch::kFunctionPanel, false, nullptr, nullptr, nullptr,
                                                            nullptr) != kIOReturnSuccess) {
            GOPLOG("panel sleep refused: touch SPI did not park\n");
            return;
        }
    }
    const IOReturn result = dpu->callPlatformFunction("PianoDpuPanel", false, nullptr, nullptr, nullptr, nullptr);
    if (result == kIOReturnTimeout)
        fPanelBacklightOnly = true;
    // A refusal after DCS started still needs the wake call to check whether the panel recovered.
    fPanelNeedsWake |= result == kIOReturnSuccess || result == kIOReturnIOError;
    if (result != kIOReturnSuccess && result != kIOReturnNotReady)
        GOPLOG("panel sleep refused by PianoDpu (%#x)\n", result);
}

// AppleParavirtDisplay::program_hardware_gated (its slot 473): show the swap, then complete it. Every layer the swap hands over goes into
// the composition (GopCompose.h, since 2026-11-12): layer 0 the frame at (0, 0), layer 1 WindowServer's cursor at its origin (it swaps
// the cursor as a layer of its own, also alone: 'swap layers 0x2: 1: 128x128'), layers 2 and 3 only logged (no position is known for
// them; none was seen with a surface). The swap completes at once, unless the copy thread is reading a surface it takes off the screen
// (native-gop-display-defer=1) or, in flip mode, until its own job is done: then jobDoneAction completes it.
void NativeGopDisplay::program_hardware_gated()
{
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    const uint32_t swapID = at<uint32_t>(swap, kSwapID);
    const uint64_t submitted = fSubmitTimes.take(swapID);
    if (submitted) {
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - submitted, &waited);
        fSubmitMatches++;
        fSubmitNs += waited;
        if (waited > fSubmitMaxNs)
            fSubmitMaxNs = waited;
    } else {
        fSubmitMisses++;
    }
    gopcompose::SwapLayers layers;
    layers.mask = at<uint8_t>(swap, kSwapLayers) & ((1u << kSwapLayerCount) - 1);
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++)
        layers.surface[layer] = (layers.mask >> layer & 1) ? at<IOSurface *>(swap, kSwapMainSurface + 8 * layer) : nullptr;
    if (layers.mask & 2) {   // unaligned words
        memcpy(&layers.x1, reinterpret_cast<const uint8_t *>(swap) + kSwapLayer1X, sizeof(layers.x1));
        memcpy(&layers.y1, reinterpret_cast<const uint8_t *>(swap) + kSwapLayer1Y, sizeof(layers.y1));
    }
    // MaxNumLayers=2 (the cursor's own layer) lets CA detach: whatever slot it uses, layer 0 stays the desktop and layer 1
    // the cursor (GopLayerRoles.h). One layer: the slots are the roles, as before.
    const bool roleMapped = fMaxLayers > 1;
    gopcompose::SlotKind kinds[kSwapLayerCount] = {};
    if (roleMapped)
        for (unsigned i = 0; i < kSwapLayerCount; i++) {
            if (!(layers.mask >> i & 1))
                continue;
            memcpy(&layers.destination[i], reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect + 16 * i,
                   sizeof(layers.destination[i]));
            layers.geometryMask |= 1u << i;
            if (const auto *surface = static_cast<const IOSurface *>(layers.surface[i]))
                kinds[i] = gopcompose::slotKind(i, ioSurfacePixelFormat(surface), ioSurfaceWidth(surface), ioSurfaceHeight(surface),
                                                fVideo.v_width, fVideo.v_height);
        }
    bool cursorSwap = layers.surface[1] != nullptr;
    if (roleMapped) {
        cursorSwap = false;
        for (unsigned i = 0; i < kSwapLayerCount; ++i)
            cursorSwap |= kinds[i] == gopcompose::SlotKind::cursor && layers.surface[i];
    }
    if (!fScaleWatching && fFlipMode && !__atomic_load_n(&fDirectMayFetch, __ATOMIC_ACQUIRE) &&
        fCursorMode && cursorSwap && cursorPlaneEnabled())
        watchPresentation(); // also receive an asynchronous DMA4 retirement failure
    fSequence.next(swapID);
    if ((layers.mask & 1) && layers.surface[0] && (!roleMapped || kinds[0] == gopcompose::SlotKind::base)) {   // a new desktop frame
        uint32_t dirty[4];
        memcpy(dirty, reinterpret_cast<const uint8_t *>(swap) + kSwapDirtyRegion, sizeof(dirty));
        const bool valid = at<uint8_t>(swap, kSwapDirtyValid) & 1;
        layers.dirty = gopcompose::dirtyRegion(valid, dirty, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height));
        fPeriodFrames++;
        if (layers.dirty.known) {
            fDirtyFrames++;
            fDirtyFramesAll++;
        }
        // Another size, format or row length than the frame before (a display mode change): its region is about another picture.
        IOSurface *frame = static_cast<IOSurface *>(const_cast<void *>(layers.surface[0]));
        const uint32_t format = ioSurfacePixelFormat(frame), planes = ioSurfacePlaneCount(frame);
        const bool plane0 = planes && (format == gopcompose::kFormatBGRALossless || format == gopcompose::kFormatB3A8);
        const gopcompose::FrameLayout shape{ioSurfaceWidth(frame), ioSurfaceHeight(frame),
            plane0 ? ioSurfacePlaneBytesPerRow(frame, 0) : ioSurfaceBytesPerRow(frame),
            plane0 ? ioSurfacePlaneOffset(frame, 0) : ioSurfaceBaseOffset(frame), format, planes};
        const IOMemoryDescriptor *memory = ioSurfaceMemory(frame);
        const bool reallocated = frame == fPipe.layers.surface[0] && memory != fLastFrameMemory;
        if ((shape != fLastShape || reallocated) && fFrames && layers.dirty.known) {
            layers.dirty.known = false;
            if (++fShapeChanges <= 4)
                GOPLOG("damage: swap %u's frame is a %llux%llu surface of another shape than the last one: composed whole\n", swapID,
                       ioSurfaceWidth(frame), ioSurfaceHeight(frame));
        }
        fLastShape = shape;
        fLastFrameMemory = memory;
        if (fScalerEnabled && (shape.width != pianodpu::kPanelWidth || shape.height != pianodpu::kPanelHeight)) {
            gopdirect::Rect src, dst;
            const auto *bytes = reinterpret_cast<const uint8_t *>(swap);
            memcpy(&src, bytes + kSwapLayerSourceRect, sizeof src);
            memcpy(&dst, bytes + kSwapLayerDestRect, sizeof dst);
            const auto size = gopdirect::scaledBase(src, dst, shape.width, shape.height);
            if (size.scaled() && watchPresentation()) {
                layers.scaledWidth = size.width;
                layers.scaledHeight = size.height;
            }
            if (!size.scaled() && !fScalerGeometryLogged) {
                fScalerGeometryLogged = true;
                GOPLOG("RGB scaler refused swap geometry or splash bounds; using legacy presentation\n");
            }
        }
        // A swap that never reached this driver since the last frame (dropped, aborted, cancelled) took its change along: whole.
        if (fSequence.takeGap() && layers.dirty.known && fFrames) {
            layers.dirty.known = false;
            if (++fSwapGaps <= 4 || fSwapGaps % 100 == 0)
                GOPLOG("damage: swap %u does not follow the last one programmed (%llu such gaps): its frame is composed whole\n", swapID,
                       fSwapGaps);
        }
        // The first regions, with the layer's own rectangles beside them (what WindowServer means by them is read from these lines).
        if (fDamageMode && (valid || fDirtyLogs < 2) && fDirtyLogs < 12) {
            fDirtyLogs++;
            uint32_t source[4], dest[4];
            memcpy(source, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerSourceRect, sizeof(source));
            memcpy(dest, reinterpret_cast<const uint8_t *>(swap) + kSwapLayerDestRect, sizeof(dest));
            GOPLOG("dirty region of swap %u: valid %u words %u %u %u %u -> %s %d,%d %dx%d; layer 0 source %u,%u %ux%u dest %u,%u %ux%u\n",
                   swapID, valid ? 1u : 0u, dirty[0], dirty[1], dirty[2], dirty[3],
                   layers.dirty.known ? (layers.dirty.rect.empty() ? "nothing changed:" : "rect") : "none (the frame is composed whole):",
                   layers.dirty.rect.x, layers.dirty.rect.y, layers.dirty.rect.w, layers.dirty.rect.h, source[0], source[1], source[2],
                   source[3], dest[0], dest[1], dest[2], dest[3]);
        }
        if (fDamageMode && fFrames == 99 && !fDirtyFramesAll)
            GOPLOG("damage: none of WindowServer's first 100 frames named a dirty region: every frame is composed whole\n");
    }
    noteLayers(layers, swapID);
    if (fDpuIdle && !fDpuSwaps && fDpuSwapSymbol) {   // the idle refresh: any submitted swap is activity (refresh=auto: below)
        IOService *dpu = dpuService(false);
        if (dpu)
            dpu->callPlatformFunction(fDpuSwapSymbol, false, nullptr, nullptr, nullptr, nullptr);
    }
    gopcompose::SwapLayers composed = layers;
    uint32_t readySlots = at<uint32_t>(swap, kSwapFenceReady);
    bool detachedOther = false;   // role-mapped: a slot the compositor cannot show (2, 3) holds a surface
    if (roleMapped) {
        const unsigned baseSlot = fRoles.baseSlot;
        composed = fRoles.resolve(layers, kinds);
        if (fRoles.baseSlot != baseSlot)   // rare (a detach layout change): every change is logged
            GOPLOG("swap %u: the desktop moved from slot %u to slot %u; composed as layer 0\n", swapID, baseSlot,
                   unsigned(fRoles.baseSlot));
        // Direct scanout sees the roles too (layer 0 the desktop, layer 1 the cursor): its slot masks, ready bits and sources
        // must name the surfaces the job composes, or every detached layout is refused and dropped (review agy, Diff B P0).
        readySlots = gopcompose::roleReadySlots(readySlots, fRoles.baseSlot, fRoles.cursorSlot());
        composed.mask &= 3u;
        for (unsigned i = 0; i < kSwapLayerCount; ++i)
            detachedOther |= fRoles.kind[i] == gopcompose::SlotKind::other;
    }
    const gopcompose::SwapLayers &scanoutView = composed;   // == layers on the one-layer contract
    uint8_t rawChanges = 0;
    if (fDirectEnabled || fPhysical) {
        rawChanges = gopcompose::trackDirectSlots(scanoutView, readySlots, roleMapped, fDirectSlots, fDirectReadySlots);
    }
    gopcompose::SwapLayers composedJob = composed;
    if (roleMapped)
        for (unsigned i = 2; i < kSwapLayerCount; ++i)   // slots 2 and 3 still pass through for their references
            if (layers.mask >> i & 1) {
                composedJob.mask |= 1u << i;
                composedJob.surface[i] = layers.surface[i];
            }
    if (!fCursorMode) {   // native-gop-display-cursor=0: layer 1 is neither drawn nor held
        composedJob.mask &= ~2u;
        composedJob.surface[1] = nullptr;
    }
    uint32_t fence = 0;
    pianodisplay::Fence producer;
    bool fenced = gpuFence(&fence, fDirectEnabled ? &producer : nullptr);
    if (fPipeline) {   // the sequence read when this swap was queued, if it has one that is still good; else the one just read
        const gopticket::Selection selection = fTickets.select(swap, swapID, ticketNowUs(),
            fFlipMode && __atomic_load_n(&fPipelineUse, __ATOMIC_ACQUIRE) != 0, fenced, fence);
        fenced = selection.fenced;
        fence = selection.fence;
    }
    gopcompose::LayerChange change;
    Job job = fPipe.swapJob(composedJob, fenced, fence, fFlipMode, &change);
    if (fPhysical) {
        job.displayGeneration = dpGeneration();
        job.scanoutFamilyReady = (fDirectSlots & ~fDirectReadySlots & 3u) == 0;
    }
    if (fDirectEnabled) {
        if (job.kind == Job::kNone && rawChanges) {
            // Ignored slots can still invalidate the currently scanned frame.
            job.kind = Job::kFull;
            job.fenced = fenced;
            job.fence = fence;
            job.flip = true;
            job.serial = ++fPipe.serial;
            fPipe.snapshot(job);
        }
        job.scanoutActive = fDirectSlots;
        job.scanoutChanged = rawChanges;
        for (unsigned i = 0; i < 2; ++i) {
            if (rawChanges & (1u << i)) {
                const auto *surface = static_cast<const IOSurface *>(scanoutView.surface[i]);
                fDirectSources[i] = surface ? gopcompose::ScanoutSource{producer, ioSurfaceMemory(surface), ioSurfaceUnlockSeed(surface)}
                                            : gopcompose::ScanoutSource{};
            }
            job.scanout[i] = fDirectSources[i];
        }
        job.scanoutFamilyReady = (fDirectSlots & ~fDirectReadySlots) == 0;
        // The swap's rectangles are slot 0's: a desktop from another slot, or one under a detached video, is never handed off.
        if ((rawChanges & 1u) && job.base && !fRoles.baseSlot && !detachedOther) {
            gopdirect::Rect src, dst;
            const auto *bytes = reinterpret_cast<const uint8_t *>(swap);
            memcpy(&src, bytes + kSwapLayerSourceRect, sizeof src);
            memcpy(&dst, bytes + kSwapLayerDestRect, sizeof dst);
            job.scanoutFullscreen = gopdirect::fullPanel(src) && gopdirect::fullPanel(dst);
        }
    }
    for (const void *taken : change.taken)   // the layers' own references
        if (taken)
            reinterpret_cast<const OSObject *>(taken)->retain();
    if (change.base) {
        if (!fFrames++) {   // WindowServer's first frame: the verbose boot console stops drawing over the framebuffer
            if (!fExternal) {
                // Pausing the console leaves its progress meter drawing into the boot framebuffer.
                vc_progress_set(FALSE, 0);
                PE_initialize_console(nullptr, kPEDisableScreen);
            }
            uint64_t ns = 0;
            absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
            fFirstFrameMs = ns / 1000000ull;
            GOPLOG("first frame (swap %u)%s (at %llu ms)\n", swapID,
                   fExternal ? ": WindowServer draws on the second display" : "; boot console released from the screen", fFirstFrameMs);
        }
        uint64_t now = mach_absolute_time(), second = 0;
        fLastFrameTime = now;
        absolutetime_to_nanoseconds(now - fSecondStart, &second);
        if (second >= 1000000000) {
            if (fSecondFrames > fPeakFps)
                fPeakFps = fSecondFrames;
            fSecondStart = now;
            fSecondFrames = 0;
        }
        fSecondFrames++;
        if (fDpuSwaps && fDpuSwapSymbol) {   // PianoDpu's refresh policy: a frame is shown
            IOService *dpu = dpuService(false);
            if (dpu)
                dpu->callPlatformFunction(fDpuSwapSymbol, false, nullptr, nullptr, nullptr, nullptr);
        }
    }
    // The job and the completion rule in one step under the lock: the copy thread cannot take a job that reads a surface this swap
    // releases between the check and the offer (the offer merges such a job into this one, which reads only what stays on screen).
    retainJob(job);
    IOLockLock(fCopyLock);
    const gopcompose::Admission admission = gopcompose::admitSwap(fSlot, fBusy, job, change, fDefer);
    const bool wait = admission.waitSerial && fDoneSerial < admission.waitSerial;
    if (wait)
        fWaitSerial = admission.waitSerial;
    if (wait && admission.abortBusy)   // the refresh in the way stops at its next row
        __atomic_store_n(&fAbortSerial, fBusy.serial, __ATOMIC_RELEASE);
    if (admission.hadJob) {
        if (admission.offer == gopcompose::Offer::Taken)
            fCopyRequestTime = mach_absolute_time();
        IOLockWakeup(fCopyLock, &fSlot, true);
    }
    IOLockUnlock(fCopyLock);
    if (admission.hadJob && admission.offer == gopcompose::Offer::Merged) {
        if (!admission.displaced.refresh)
            fCopiesSkipped++;   // a swap's job the copy thread had no time for: this newer state replaces it
        releaseJob(admission.displaced);
    }
    for (const void *released : change.released)   // still held by any job that reads them
        if (released)
            reinterpret_cast<const OSObject *>(released)->release();
    if (wait) {
        fPipe.pending = true;
        fPipe.waitSerial = admission.waitSerial;
        fWaitingSwap = swap;
        fDeferStart = mach_absolute_time();
        return;
    }
    completeDisplaySwap_gated(swap);
}

// PianoDpu's "PianoDpuFlip" (the copy thread only): surface on the panel, or with nullptr the boot framebuffer back. True once the
// hardware latched it. PianoDpu's service is looked up once a second until found (it registers only with piano-dpu=2).
bool NativeGopDisplay::findFlipService()
{
    if (!fDpu) {
        const uint64_t now = mach_absolute_time();
        if (now < fDpuLookupNext)
            return false;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fDpuLookupNext = now + second;
        OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
        IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
        OSSafeReleaseNULL(match);
        if (!dpu)
            return false;
        fDpu = dpu;
        GOPLOG("flips through %s: a 'BGRA' swap is shown by the DPU itself, the others are copied\n", dpu->getName());
    }
    return true;
}

IOMemoryDescriptor *NativeGopDisplay::fillFlip(IOSurface *surface, PianoDpuFlipRequest &request, bool &normalized)
{
    IOMemoryDescriptor *memory = nullptr;
    if (surface) {
        const uint32_t format = ioSurfacePixelFormat(surface), planes = ioSurfacePlaneCount(surface);
        // plane 0 is read only for an '&BGA' surface that has one (no plane accessor with a plane count of 0)
        const bool planar = format == gopcompose::kFormatBGRALossless && planes >= 1;
        const gopcompose::FlipLayout layout = gopcompose::flipLayout(
            format, planes, ioSurfaceBaseOffset(surface), ioSurfaceBytesPerRow(surface), planar ? ioSurfacePlaneOffset(surface, 0) : 0,
            planar ? ioSurfacePlaneBytesPerRow(surface, 0) : 0, planar ? ioSurfacePlaneBytesPerElement(surface, 0) : 0,
            __atomic_load_n(&gFlipLossless, __ATOMIC_ACQUIRE) != 0);
        normalized = format == gopcompose::kFormatBGRALossless && layout.format == gopcompose::kFormatBGRA;
        request.surface = surface;
        memory = ioSurfaceMemory(surface);
        if (memory)
            memory->retain();
        request.memory = memory;
        request.offset = layout.offset;
        request.rowBytes = layout.rowBytes;
        request.width = ioSurfaceWidth(surface);
        request.height = ioSurfaceHeight(surface);
        request.format = layout.format;
        request.planes = planes;
        request.copyUs = fCopies ? static_cast<uint32_t>(fCopyNs / fCopies / 1000) : 0;
        if (normalized && !fLosslessLayoutLogged) {
            fLosslessLayoutLogged = true;
            GOPLOG("flip '&BGA': plane 0 offset %llu row %llu, 4-byte pixels -> 'BGRA' request (linear; no decode, no copy)\n",
                  request.offset, request.rowBytes);
        }
    }
    return memory;
}

bool NativeGopDisplay::dpuFlip(IOSurface *surface, PianoDpuFlipRequest *request, bool producerComplete)
{
    if (!findFlipService())
        return false;
    *request = {};
    request->size = sizeof(*request);
    request->version = kPianoDpuFlipVersion;
    bool normalized = false;
    IOMemoryDescriptor *memory = fillFlip(surface, *request, normalized);
    void *handoff = producerComplete ? reinterpret_cast<void *>(kPianoDpuFlipProducerComplete) : nullptr;
    const IOReturn result = fDpu->callPlatformFunction(fDpuFlipSymbol, false, request, handoff, nullptr, nullptr);
    OSSafeReleaseNULL(memory);
    if (result == kIOReturnOffline)
        markScaleTerminal();
    if (result != kIOReturnSuccess)
        return false;
    static unsigned refusals;
    if (surface && request->result != kPianoDpuFlipShown && refusals++ < 8)
        GOPLOG("flip refused (%s): %llux%llu row %llu format %#x%s; copied\n", pianoDpuFlipResultName(request->result),
              request->width, request->height, request->rowBytes, request->format, normalized ? " (from '&BGA' plane 0)" : "");
    if (normalized && request->result == kPianoDpuFlipShown)
        fLosslessFlips++;
    return request->result == kPianoDpuFlipShown;
}

bool NativeGopDisplay::callCursor(PianoDpuCursorRequest &cursor)
{
    if (!findFlipService()) return false;
    cursor.frame.size = sizeof cursor;
    cursor.frame.version = kPianoDpuCursorVersion;
    const auto status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &cursor,
                                                  reinterpret_cast<void *>(kPianoDpuFlipCursor), nullptr, nullptr);
    if (status == kIOReturnOffline)
        markScaleTerminal();
    return status == kIOReturnSuccess && cursor.result == PianoDpuCursorResult::shown;
}

bool NativeGopDisplay::clearCursorPlane()
{
    if (!fCursorPlaneShown) return true;
    PianoDpuCursorRequest cursor{};
    cursor.op = PianoDpuCursorOp::clear;
    if (!callCursor(cursor)) return false;
    fCursorPlaneShown = false;
    return true;
}

void NativeGopDisplay::cursorRefusal(PianoDpuCursorResult result)
{
    const auto index = unsigned(result);
    if (index && index < unsigned(PianoDpuCursorResult::count))
        __atomic_add_fetch(&fPlaneRefusals[index], 1u, __ATOMIC_RELAXED);
}

uint32_t NativeGopDisplay::callDirect(PianoDpuDirectRequest &request)
{
    request.flip.size = sizeof request;
    request.flip.version = kPianoDpuDirectVersion;
    if (!findFlipService() ||
        fDpu->callPlatformFunction(fDpuFlipSymbol, false, &request, reinterpret_cast<void *>(kPianoDpuFlipDirect),
                                   nullptr, nullptr) != kIOReturnSuccess)
        return kPianoDpuFlipOff;
    return request.flip.result;
}

bool NativeGopDisplay::restoreDirect()
{
    if (!fDirectNeedsShadow)
        return true;
    // Present the last complete shadow image. A reset, a seed check or a
    // retained IOSurface gives no authority to reread the old producer.
    PianoDpuDirectRequest request{};
    if (callDirect(request) != kPianoDpuFlipShown)
        return false;
    fDirectNeedsShadow = false;
    __atomic_store_n(&fDirectMayFetch, false, __ATOMIC_RELEASE);
    for (auto &entry : fSurfaceMaps) {
        if (entry.surface && reinterpret_cast<OSObject *>(entry.surface) == fDirectSurface)
            dropSurfaceMap(entry);
    }
    OSSafeReleaseNULL(fDirectSurface);
    OSSafeReleaseNULL(fDirectLease);
    fDirectBacking = nullptr;
    fDirectAwaitingBase = true;
    fPanel = {};  // a subsequent partial copy needs a fresh shadow composition
    return true;
}

uint32_t NativeGopDisplay::callScaler(pianodpu::overlay::BaseSize size, uint32_t stride, uintptr_t kind)
{
    PianoDpuFlipRequest request{};
    request.size = sizeof request;
    request.version = kPianoDpuScaleVersion;
    request.result = kPianoDpuFlipOff;
    request.width = size.width;
    request.height = size.height;
    request.rowBytes = stride;
    if (!findFlipService())
        return kPianoDpuFlipOff;
    const auto status = fDpu->callPlatformFunction(fDpuFlipSymbol, false, &request, reinterpret_cast<void *>(kind), nullptr, nullptr);
    if (status == kIOReturnOffline)
        markScaleTerminal();
    if (status == kIOReturnUnsupported)
        return kPianoDpuFlipOff;
    return request.result;
}

IOReturn NativeGopDisplay::scaleRecovery(PianoDpuScaleRecovery op)
{
    IOService *dpu = dpuService(true);
    return dpu ? dpu->callPlatformFunction(kPianoDpuScaleRecoveryFunction, false,
                                            reinterpret_cast<void *>(uintptr_t(op)), fScaleEvent, nullptr, nullptr)
               : kIOReturnUnsupported;
}

bool NativeGopDisplay::watchPresentation()
{
    if (!fJobDone)
        return false;
    if (!fScaleEvent) {
        fScaleEvent = IOInterruptEventSource::interruptEventSource(this, scalerEvent);
        if (!fScaleEvent || getWorkLoop()->addEventSource(fScaleEvent) != kIOReturnSuccess) {
            OSSafeReleaseNULL(fScaleEvent);
            return false;
        }
    }
    if (!fScaleWatching)
        fScaleWatching = scaleRecovery(PianoDpuScaleRecovery::attach) == kIOReturnSuccess;
    return fScaleWatching;
}

void NativeGopDisplay::scalerEvent(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    const auto status = display->scaleRecovery(PianoDpuScaleRecovery::status);
    if (status == kIOReturnOffline)
        display->markScaleTerminal();
    else if (status == kIOReturnNotReady && display->presentationOnline())
        display->queueRefresh(display->fPipe.nativeRecoveryJob(), true);
}

void NativeGopDisplay::markScaleTerminal()
{
    __atomic_store_n(&fScaleTerminal, true, __ATOMIC_RELEASE);
    if (fJobDone)
        fJobDone->interruptOccurred(nullptr, nullptr, 0);
}

void NativeGopDisplay::finishScaleQuarantine()
{
    if (fScaleOfflineAnnounced)
        return;
    if (presentationOnline()) {
        __atomic_store_n(&fPresentation, uint8_t(gopmodes::Presentation::quarantined), __ATOMIC_RELEASE);
        fVBLDue = 0;
        fVBL->cancelTimeout();
        if (fVblankArmed)
            vblankArm(false);
        if (fModeGateAttached)
            fModeGate->commandWakeup(&fPanelPower, false);
        publishDisplayPower(false);
        if (fBacklightCallout)
            backlightCallout(false);
    }
    IOLockLock(fCopyLock);
    const Job pending = fSlot.job;
    fSlot = {};
    const bool busy = fBusy.serial != 0;
    if (!busy)
        fWaitSerial = 0;
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
    releaseJob(pending);
    if (busy)
        return;  // the worker posts another event after it stops reading the swap's surfaces

    finishWaitingSwap(false);
    while (auto *swap = at<IOMFBSwapIORequest *>(this, kSwapQueueFirst)) {
        dropSwap_gated(swap, false);
        ++fDropped;
    }
    fScaleOfflineAnnounced = true;
    hotPlug_notify(0);
    GOPLOG("presentation offline after unconfirmed DPU scanout\n");
}

bool NativeGopDisplay::restoreScaled()
{
    if (!fScaledPixels)
        return true;
    PianoDpuFlipRequest request{};
    if (!dpuFlip(nullptr, &request))
        return false;
    __atomic_store_n(&fScaledPixels, false, __ATOMIC_RELEASE);
    return true;
}

NativeGopDisplay::ScaledResult NativeGopDisplay::runScaledJob(const Job &job)
{
    const pianodpu::overlay::BaseSize size{job.scaledWidth, job.scaledHeight};
    if (!size.scaled()) return ScaledResult::fallback;
    const auto fallback = [&](const char *reason) {
        if (!fScalerRefusalLogged) {
            fScalerRefusalLogged = true;
            GOPLOG("RGB scaler presentation refused (%s); using legacy presentation\n", reason);
        }
        return ScaledResult::fallback;
    };
    if (!restoreDirect()) return ScaledResult::retry;
    const uint32_t stride = pianodpu::overlay::scaledStride(size);
    const uint32_t prepared = callScaler(size, stride, kPianoDpuScalePrepare);
    if (prepared == kPianoDpuFlipPaused || prepared == kPianoDpuFlipIndeterminate)
        return ScaledResult::retry;
    if (prepared == kPianoDpuFlipPlan)
        return ScaledResult::fallback;  // PianoDpu already records its first validation failure.
    if (prepared != kPianoDpuFlipShown)
        return fallback(pianoDpuFlipResultName(prepared));

    const size_t bytes = size_t(stride) * size.height;
    auto *map = fScanoutMap;
    if (bytes > map->getLength()) {
        if (!fScaledMap) {
            auto *memory = IOMemoryDescriptor::withPhysicalAddress(fVideoPhys, pianodpu::kSplashBytes, kIODirectionInOut);
            if (memory) {
                fScaledMap = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
                memory->release();
            }
        }
        map = fScaledMap;
    }
    if (!map || bytes > map->getLength() || !map->getVirtualAddress())
        return fallback("splash mapping");

    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay overlay;
    overlayOf(cursor, job.x1, job.y1, &overlay);
    const auto bounds = gopcompose::panelRect(size.width, size.height);
    const auto onSource = gopcompose::overlayOnPanel(overlay, size.width, size.height);
    const ScaledCopy copy{size, stride, reinterpret_cast<uint8_t *>(map->getVirtualAddress())};
    const auto plan = gopcompose::fullCopyPlan(bounds);
    bool complete = false;
    if (compose(plan, job, base, cursor, overlay, onSource, &complete, &copy) || !complete)
        return fallback("source copy");
    const uint32_t shown = callScaler(size, stride, kPianoDpuScalePresent);
    if (shown == kPianoDpuFlipPaused || shown == kPianoDpuFlipIndeterminate)
        return ScaledResult::retry;
    if (shown != kPianoDpuFlipShown)
        return fallback(pianoDpuFlipResultName(shown));
    fPanel = {}; // a later panel-sized copy must establish its own damage history
    if (!onSource.empty()) {
        fCursorX = overlay.x;
        fCursorY = overlay.y;
    }
    __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    return ScaledResult::shown;
}

// Wait for the worker to park, including any direct-to-shadow handoff.
// The worker never needs a family swap completion to answer this request.
bool NativeGopDisplay::pausePresentation(bool keepParkedOnFailure)
{
    if (!fCopyLock)
        return false;
    IOLockLock(fCopyLock);
    fDirectBarrier = true;
    fDirectBarrierDone = false;
    fCapture.invalidate();
    IOLockWakeup(fCopyLock, &fSlot, true);
    uint64_t deadline;
    clock_interval_to_deadline(fGpuFenceWaitMs + 2000, kMillisecondScale, &deadline);
    while (!fDirectBarrierDone && !fCopyStop) {
        if (IOLockSleepDeadline(fCopyLock, &fDirectBarrierDone, deadline, THREAD_UNINT) == THREAD_TIMED_OUT)
            break;
    }
    const bool ready = !fCopyStop && fDirectBarrierDone && fDirectBarrierOK;
    IOLockUnlock(fCopyLock);
    if (!ready && !keepParkedOnFailure)
        resumePresentation();
    return ready;
}

void NativeGopDisplay::resumePresentation()
{
    IOLockLock(fCopyLock);
    fDirectBarrier = false;
    IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
}

// On the work loop: the job a waiting swap needs is done (its read of the surfaces the swap takes off the screen is over; in flip mode
// the swap's own frame is on the panel): complete the swap, then take the next queued one.
void NativeGopDisplay::jobDoneAction(OSObject *owner, IOInterruptEventSource *, int)
{
    auto *display = static_cast<NativeGopDisplay *>(owner);
    if (__atomic_load_n(&display->fScaleTerminal, __ATOMIC_ACQUIRE)) {
        display->finishScaleQuarantine();
        return;
    }
    if (!display->presentationOnline())
        return;
    IOMFBSwapIORequest *swap = display->fWaitingSwap;
    IOLockLock(display->fCopyLock);
    const bool wake = display->fPanelPower.wakeComplete;
    display->fPanelPower.wakeComplete = false;
    const bool done = swap && display->fDoneSerial >= display->fWaitSerial;
    const uint64_t latched = display->fPhysical ? display->fDpLatchedGeneration : 0;
    uint64_t absoluteLatch = 0;
    const uint64_t latchTime = done && display->fFrameInfoMode
        ? display->fFrameInfoJob.take(display->fWaitSerial, display->fRelbufInfo ? &absoluteLatch : nullptr) : 0;
    if (done && !display->fPhysical)
        display->fWaitSerial = 0;
    IOLockUnlock(display->fCopyLock);
    if (wake) {
        display->darkIdleLit();   // piano-dark-idle: the drivers back at their lit state before the backlight
        display->publishDisplayPower(true);
        if (display->fModeGateAttached)
            display->fModeGate->commandWakeup(&display->fPanelPower, false);
        if (display->fBacklightCallout)
            display->backlightCallout(true);
        if (!done)
            display->swap_begin_gated();
    }
    // An expired client may have already queued DMA into the splash. After
    // it acknowledges retirement, rebuild the splash from the current layers.
    if (gopgpu::needsRepair(display->fScanoutMap, false)) {
        IOLockLock(display->fCopyLock);
        display->fPanelNeedsFull = true;
        IOLockUnlock(display->fCopyLock);
        Job repair;
        if (!done && display->fPipe.forcedRefreshJob(&repair) &&
            gopgpu::needsRepair(display->fScanoutMap, true)) {
            repair.gpuRepair = true;
            display->queueRefresh(repair);
        }
    }
    if (!done)
        return;
    if (display->fPhysical) {
        bool shown = false;
        if (latched && latched == display->dpGeneration()) {
            pianodpd::Request request;
            const auto status = display->queryDpHead(request);
            if (status == kIOReturnBusy)
                return;
            shown = status == kIOReturnSuccess && request.head.generation == latched;
        }
        IOLockLock(display->fCopyLock);
        display->fWaitSerial = 0;
        IOLockUnlock(display->fCopyLock);
        display->finishWaitingSwap(shown);
        return;
    }
    display->fWaitingSwap = nullptr;
    uint64_t waited = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - display->fDeferStart, &waited);
    display->fDeferred++;
    display->fDeferNs += waited;
    if (waited > display->fDeferMaxNs)
        display->fDeferMaxNs = waited;
    display->fPipe.swapDone(__atomic_load_n(&display->fLastFlipped, __ATOMIC_ACQUIRE));
    if (at<IOMFBSwapIORequest *>(display, kCurrentSwap) == swap) {
        if (display->fFrameInfoMode) {
            uint64_t period = 0, micro = 0;
            nanoseconds_to_absolutetime(goprefresh::periodNs(display->fRefreshHz), &period);
            nanoseconds_to_absolutetime(1000, &micro);
            const int32_t phaseUs = __atomic_load_n(&display->fFrameInfoPhaseUs, __ATOMIC_ACQUIRE);
            const int64_t phase = int64_t(phaseUs) * int64_t(micro ? micro : 1);
            const bool send = __atomic_load_n(&display->fFrameInfoSend, __ATOMIC_ACQUIRE) != 0;
            if (!send && latchTime)
                ++display->fFrameInfoStats.held;
            display->fFrameInfoPending = {at<uint32_t>(swap, kSwapID), gopframeinfo::reported(send, latchTime, period, phase), absoluteLatch};
        }
        display->completeDisplaySwap_gated(swap);
    }
    display->swap_begin_gated();
    if (display->fJobDone && gopgpu::needsRepair(display->fScanoutMap, false))
        display->fJobDone->interruptOccurred(nullptr, nullptr, 0);
}

void NativeGopDisplay::retainJob(const Job &job)
{
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->retain();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->retain();
}

void NativeGopDisplay::releaseJob(const Job &job)
{
    if (job.base)
        reinterpret_cast<const OSObject *>(job.base)->release();
    if (job.overlay)
        reinterpret_cast<const OSObject *>(job.overlay)->release();
}

// A refresh job (the work loop): dropped when a swap's job waits (that one draws a newer state anyway).
void NativeGopDisplay::queueRefresh(Job job, bool nativeRecovery)
{
    if (fDirectEnabled) {
        job.scanoutActive = fDirectSlots;
        job.scanoutFamilyReady = (fDirectSlots & ~fDirectReadySlots) == 0;
        if (nativeRecovery)
            for (unsigned i = 0; i < 2; ++i)
                job.scanout[i] = fDirectSources[i];
    }
    retainJob(job);
    Job displaced;
    IOLockLock(fCopyLock);
    if (nativeRecovery) {
        if (fNativeRecovery != NativeRecovery::idle) {
            IOLockUnlock(fCopyLock);
            releaseJob(job);
            return;
        }
        fNativeRecovery = NativeRecovery::pending;
    }
    const gopcompose::Offer result = gopcompose::offer(fSlot, job, &displaced);
    if (result == gopcompose::Offer::Taken)
        fCopyRequestTime = mach_absolute_time();
    if (nativeRecovery || result != gopcompose::Offer::Dropped)
        IOLockWakeup(fCopyLock, &fSlot, true);
    IOLockUnlock(fCopyLock);
    if (result == gopcompose::Offer::Dropped)
        releaseJob(job);
    else if (result == gopcompose::Offer::Merged)
        releaseJob(displaced);
}

static void fourcc(uint32_t format, char code[5])
{
    for (unsigned i = 0; i < 4; i++) {
        const char c = static_cast<char>(format >> (24 - 8 * i));
        code[i] = c >= 32 && c < 127 ? c : '?';
    }
    code[4] = 0;
}

// Each new combination of layers and each new kind of layer (its index, size and format, or off), once a boot (the first kLayerKinds).
void NativeGopDisplay::noteLayers(const gopcompose::SwapLayers &swap, uint32_t swapID)
{
    if (!(fMasksSeen >> swap.mask & 1)) {
        fMasksSeen |= 1u << swap.mask;
        GOPLOG("swap layers %#x first seen (swap %u)\n", swap.mask, swapID);
    }
    for (unsigned layer = 0; layer < kSwapLayerCount; layer++) {
        if (!(swap.mask >> layer & 1))
            continue;
        IOSurface *surface = static_cast<IOSurface *>(const_cast<void *>(swap.surface[layer]));
        LayerKind kind = {layer, 0, 0, 0, !surface};
        if (surface) {
            kind.width = static_cast<uint32_t>(ioSurfaceWidth(surface));
            kind.height = static_cast<uint32_t>(ioSurfaceHeight(surface));
            kind.format = ioSurfacePixelFormat(surface);
        }
        bool seen = false;
        for (unsigned i = 0; i < fKindCount && i < kLayerKinds && !seen; i++)
            seen = fKinds[i].layer == kind.layer && fKinds[i].off == kind.off && fKinds[i].width == kind.width &&
                   fKinds[i].height == kind.height && fKinds[i].format == kind.format;
        if (seen)
            continue;
        if (fKindCount >= kLayerKinds) {
            if (fKindCount++ == kLayerKinds)
                GOPLOG("more than %u kinds of layers: the others are not logged\n", kLayerKinds);
            continue;
        }
        fKinds[fKindCount++] = kind;
        char code[5];
        fourcc(kind.format, code);
        if (kind.off)
            GOPLOG("layer %u off (swap %u)%s\n", layer, swapID,
                   layer == 0 ? ": no frame, the panel shows black (the cursor still drawn)" : layer == 1 ? ": the cursor hidden" : "");
        else if (layer == 0)
            GOPLOG("layer 0: %ux%u '%s' (swap %u): the frame, composed at (0, 0)\n", kind.width, kind.height, code, swapID);
        else if (layer == 1)
            GOPLOG("layer 1: %ux%u '%s' at (%d, %d) (swap %u): the cursor, %s\n", kind.width, kind.height, code, swap.x1, swap.y1, swapID,
                   !fCursorMode ? "not drawn (native-gop-display-cursor=0)"
                   : kind.format != gopcompose::kFormatBGRA ? "not drawn (only 'BGRA' is blended)"
                                                            : "blended over the frame at that origin (premultiplied alpha)");
        else
            GOPLOG("layer %u: %ux%u '%s' (swap %u): not composed (no position is known for layers 2 and 3)\n", layer, kind.width,
                   kind.height, code, swapID);
    }
}

// Layer 1's geometry for a job (the copy thread): its glyph rectangle (IOSurface's origin and extents; the whole surface with
// native-gop-display-cursor=2 or when the words are not consistent) with the surface's pixel (0, 0) at the layer's origin. False: not
// drawn (none, the cursor off, not 'BGRA').
bool NativeGopDisplay::overlayOf(IOSurface *surface, int32_t x, int32_t y, gopcompose::Overlay *o)
{
    *o = gopcompose::Overlay();
    if (!surface || !fCursorMode)
        return false;
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    if (ioSurfacePixelFormat(surface) != gopcompose::kFormatBGRA || !width || !height || width > 16384 || height > 16384)
        return false;
    IOSurfaceOriginAndExtents extents = {};
    if (fCursorMode == 1)
        extents = ioSurfaceOriginAndExtents(surface);
    o->visible = true;
    o->x = x;
    o->y = y;
    o->glyph = gopcompose::glyphRect(uint32_t(width), uint32_t(height), fCursorMode == 1 ? extents.words : nullptr);
    gopcompose::hotSpot(extents.words, &o->hotX, &o->hotY);
    if ((width != fGlyphW || height != fGlyphH || !(o->glyph == fGlyphLogged)) && fCursorLogs < 8) {   // the first few shapes
        fCursorLogs++;
        fGlyphW = uint32_t(width);
        fGlyphH = uint32_t(height);
        fGlyphLogged = o->glyph;
        GOPLOG("cursor: surface %llux%llu, glyph %d,%d %dx%d, hot spot (%d, %d) (origin-and-extents words %u %u %u %u %u %u); its "
               "pixel (0, 0) at (%d, %d) on the panel\n", width, height, o->glyph.x, o->glyph.y, o->glyph.w, o->glyph.h, o->hotX, o->hotY,
               extents.words[0], extents.words[1], extents.words[2], extents.words[3], extents.words[4], extents.words[5], x, y);
    }
    return true;
}

bool NativeGopDisplay::runNativeRecovery(const Job &job, bool retired)
{
    if (!retired || (job.refresh && fNeedFenced && !gpuRetired(fNeedFence)))
        return false;
    if (fDirectEnabled && (!directSourcesCurrent(job) || !directProducerReady(job)))
        return false;

    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay overlay;
    overlayOf(cursor, job.x1, job.y1, &overlay);
    const uint32_t width = uint32_t(fVideo.v_width), height = uint32_t(fVideo.v_height);
    const auto onPanel = gopcompose::overlayOnPanel(overlay, width, height);
    const auto plan = gopcompose::fullCopyPlan(gopcompose::panelRect(width, height));
    bool complete = false;
    if (compose(plan, job, base, cursor, overlay, onPanel, &complete, nullptr, true) || !complete)
        return false;

    const auto status = scaleRecovery(PianoDpuScaleRecovery::complete);
    if (status == kIOReturnOffline)
        markScaleTerminal();
    if (status != kIOReturnSuccess)
        return false;
    fPanel = {};
    if (!job.refresh) {
        fNeedFenced = job.fenced;
        fNeedFence = job.fence;
    }
    __atomic_store_n(&fScaledPixels, false, __ATOMIC_RELEASE);
    __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    return true;
}

bool NativeGopDisplay::runCursorJob(const Job &job, IOSurface *base, IOSurface *glyph, const gopcompose::Overlay &o,
                                    const Rect &onPanel, bool covered, bool &flipped)
{
    using Work = gopcompose::CursorWork;
    using Result = PianoDpuCursorResult;
    const bool wanted = fCursorMode && (glyph || job.overlayChanged || fCursorPlaneShown);
    const Work work = gopcompose::cursorWork(cursorPlaneEnabled(), fPanel, job, wanted);
    if (work == Work::legacy) return false;
    if (__atomic_load_n(&fCursorDisplayOff, __ATOMIC_ACQUIRE)) {
        cursorRefusal(Result::paused);
        return false;
    }
    if (work == Work::shadow || fScaledPixels) {
        cursorRefusal(fScaledPixels ? Result::scaled : Result::shadow);
        return false;
    }
    PianoDpuCursorRequest cursor{};
    cursor.flipFrame = work == Work::frame;
    cursor.producerComplete = covered;
    cursor.imageChanged = job.overlayChanged;
    IOMemoryDescriptor *glyphMemory = nullptr;
    if (glyph) {
        const uint32_t planes = ioSurfacePlaneCount(glyph);
        const uint32_t format = ioSurfacePixelFormat(glyph);
        glyphMemory = ioSurfaceMemory(glyph);
        if (glyphMemory) glyphMemory->retain();
        cursor.glyph.surface = glyph;
        cursor.glyph.memory = glyphMemory;
        cursor.glyph.planes = planes;
        const bool onePlane = planes == 1 && ioSurfacePlaneOffset(glyph, 0) == ioSurfaceBaseOffset(glyph) &&
                              ioSurfacePlaneBytesPerRow(glyph, 0) == ioSurfaceBytesPerRow(glyph);
        cursor.glyph.format = (planes == 0 || onePlane) && ioSurfaceLinear(glyph, planes) ? format : 0;
        cursor.glyph.offset = ioSurfaceBaseOffset(glyph);
        cursor.glyph.rowBytes = ioSurfaceBytesPerRow(glyph);
        cursor.glyph.width = ioSurfaceWidth(glyph);
        cursor.glyph.height = ioSurfaceHeight(glyph);
        cursor.glyphX = o.glyph.x;
        cursor.glyphY = o.glyph.y;
        cursor.glyphW = o.glyph.w;
        cursor.glyphH = o.glyph.h;
        cursor.x = o.x;
        cursor.y = o.y;
        cursor.glyphSeed = ioSurfaceUnlockSeed(glyph);
    }
    bool normalized = false;
    auto *frameMemory = cursor.flipFrame ? fillFlip(base, cursor.frame, normalized) : nullptr;
    IOLockLock(gCursorPlaneLock);
    const bool enabled = cursorPlaneEnabled();
    const bool shown = enabled && callCursor(cursor);
    IOLockUnlock(gCursorPlaneLock);
    OSSafeReleaseNULL(frameMemory);
    OSSafeReleaseNULL(glyphMemory);
    if (!shown) {
        if (enabled) cursorRefusal(cursor.result);
        if (cursor.usingBoot && fPanel.flipped)
            fPanel = {}; // a hardware revert can expose an older splash even on a cursor-only hide
        return false;
    }
    if (cursor.flushed) __atomic_add_fetch(&fPlaneSwaps, 1u, __ATOMIC_RELAXED);
    if (cursor.moved) __atomic_add_fetch(&fPlaneMoves, 1u, __ATOMIC_RELAXED);
    if (cursor.newSurface) __atomic_add_fetch(&fPlaneSurfaceChanges, 1u, __ATOMIC_RELAXED);
    if (cursor.newSeed) __atomic_add_fetch(&fPlaneSeedChanges, 1u, __ATOMIC_RELAXED);
    if (!onPanel.empty()) __atomic_store_n(&fPlaneCacheMode, cursor.cacheMode, __ATOMIC_RELAXED);
    fCursorPlaneShown = !onPanel.empty();
    flipped = cursor.flipFrame;
    if (flipped) {
        if (fRelbufInfo && !job.refresh && cursor.frame.latchUs)
            fRelbufInfoLatch = mach_absolute_time();
        gopcompose::Plan plan;
        plan.tryFlip = true;
        gopcompose::commitJob(fPanel, plan, true, {});
        if (normalized) ++fLosslessFlips;
    }
    return true;
}

gopgpu::Frame NativeGopDisplay::gpuCopySource(IOSurface *base)
{
    const uint64_t width = ioSurfaceWidth(base), height = ioSurfaceHeight(base);
    if (width != fVideo.v_width || height != fVideo.v_height)
        return {};
    const uint32_t format = ioSurfacePixelFormat(base), planes = ioSurfacePlaneCount(base);
    const bool lossless = format == gopcompose::kFormatBGRALossless;
    if ((lossless ? planes != 1 : planes > 1) || !ioSurfaceLinear(base, planes))
        return {};
    uint32_t wire;
    if (format == gopcompose::kFormatBGRA || lossless)
        wire = NGP_BGRX8888;
    else if (format == gopcompose::kFormatRGhA)
        wire = NGP_RGBA16F_ENCODED; // GOP's CPU path quantizes the stored code without a transfer function.
    else
        return {};
    const uint64_t stride = lossless ? ioSurfacePlaneBytesPerRow(base, 0) : ioSurfaceBytesPerRow(base);
    const uint64_t offset = lossless ? ioSurfacePlaneOffset(base, 0) : ioSurfaceBaseOffset(base);
    const uint64_t pixel = gopcompose::bytesPerPixel(format);
    if (stride > UINT32_MAX || (stride % pixel) ||
        (planes && (ioSurfacePlaneWidth(base, 0) != width || ioSurfacePlaneHeight(base, 0) != height ||
                    ioSurfacePlaneBytesPerElement(base, 0) != pixel || ioSurfacePlaneBytesPerRow(base, 0) != stride ||
                    ioSurfacePlaneOffset(base, 0) != offset)) ||
        (!planes && ioSurfaceBytesPerElement(base) != pixel))
        return {};
    auto *memory = ioSurfaceMemory(base);
    const uint64_t bytes = memory ? gopgpu::mappedBytes(memory->getLength(), offset, stride, width * pixel, height, PAGE_MASK) : 0;
    if (!bytes)
        return {};
    return {reinterpret_cast<OSObject *>(base), memory, offset, bytes, stride, uint32_t(width), uint32_t(height), wire};
}

// The copy worker waits for the producer before choosing direct flip or
// composing into the boot framebuffer. Only the worker sleeps for COMPLETE.
bool NativeGopDisplay::runJob(const Job &job, bool retired, bool covered, bool *flipped, bool *shown)
{
    *flipped = false;
    if (job.kind == Job::kFull && !job.refresh)
        fFrameCovered = covered;
    if (!job.refresh) {   // the newest swap job's fence: what the panel's state needs
        fNeedFenced = job.fenced;
        fNeedFence = job.fence;
    }
    const bool panelFinished = !fNeedFenced || (job.refresh ? gpuRetired(fNeedFence) : retired);
    switch (gopcompose::verdict(job, retired, job.gpuRepair ? gopcompose::kRefreshAlways : fRefreshPolicy,
                                fFrameCovered, panelFinished)) {
    case gopcompose::Verdict::NotNeeded:
        fRefreshSkipped++;   // the GPU had finished the frame before its copy read it; the last refresh still runs
        return true;
    case gopcompose::Verdict::Unfinished:   // the previous composition stays on the panel; the ticks retry (swap_begin_gated)
        if (!job.refresh) {
            if (!clearCursorPlane()) return false;
            fPanel.current = false;   // the next job composes the whole panel
            fUnfinishedJobs++;
            if (fPanel.flipped) {     // flip mode: the swap completes, so the surface the DPU scans must not stay on the panel
                PianoDpuFlipRequest request;
                dpuFlip(nullptr, &request);
                fPanel.flipped = false;
                fPanel.cursor = Rect();
                GOPLOG("flip mode: the boot framebuffer (an older frame) is back until the GPU finishes the frame\n");
            }
            static unsigned undrawn;
            if (++undrawn <= 8 || undrawn % 100 == 0)
                GOPLOG("the GPU had not finished %s after %u ms (fence %u): not copied, the previous frame stays; retried at the next "
                       "ticks (%u so far)\n", job.kind == Job::kFull ? "a frame" : "the frame under a cursor move", fGpuFenceWaitMs,
                       job.fence, undrawn);
        }
        __atomic_store_n(&fUnfinished, true, __ATOMIC_RELEASE);
        return true;
    case gopcompose::Verdict::Draw:
        break;
    }
    if (job.scaledWidth || job.scaledHeight) {
        if (cursorPlaneEnabled() && fCursorMode && !job.refresh && (job.overlay || job.overlayChanged || fCursorPlaneShown))
            cursorRefusal(PianoDpuCursorResult::scaled);
        if (!clearCursorPlane()) return false;
    }
    const auto scaled = runScaledJob(job);
    if (scaled != ScaledResult::fallback) {
        if (shown) *shown = scaled == ScaledResult::shown;
        return scaled == ScaledResult::shown;
    }
    IOSurface *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    IOSurface *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    gopcompose::Overlay o;
    overlayOf(cursor, job.x1, job.y1, &o);
    const uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    Rect onPanel = gopcompose::overlayOnPanel(o, width, height);
    const Rect whole = gopcompose::panelRect(width, height);
    const bool frameCovered = job.refresh ? fFrameCovered : covered;
    const auto flipAccount = [&] {
        ++fFlips;
        if (fFrameInfoMode && !job.refresh)
            fFrameInfoFlipTime = fFrameInfoMode == gopframeinfo::kAbsolute ? mach_absolute_time() : mach_continuous_time();
    };
    if (!job.scaledWidth && !job.scaledHeight && runCursorJob(job, base, cursor, o, onPanel, frameCovered, *flipped)) {
        if (*flipped) flipAccount();
        if (shown) *shown = *flipped;
        if (!onPanel.empty()) {
            fCursorX = o.x;
            fCursorY = o.y;
        }
        if (*flipped) __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
        return true;
    }
    if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE)) return false;
    if (job.refresh && fCursorPlaneShown && cursorPlaneEnabled()) {
        // A refresh of the splash background must not paint a second cursor.
        onPanel = {};
        cursor = nullptr;
    } else if (!clearCursorPlane()) {
        return false;
    }
    // Damage (§5c): only for a frame the GPU's fence covered (a refresh: the frame on screen was), never once an audit failed, and not
    // when the periodic whole composition is due.
    const uint64_t jobStart = mach_absolute_time();
    bool fullDue = false;
    if (fDamageFullS && fLastFullCompose) {
        uint64_t period = 0;
        nanoseconds_to_absolutetime(uint64_t(fDamageFullS) * 1000000000ull, &period);
        fullDue = jobStart - fLastFullCompose >= period;
    }
    gopcompose::Plan plan = gopcompose::planJob(fPanel, job, onPanel, whole,
                                                gopcompose::damageAllowed(fDamageMode && !fDamageAuditOff, frameCovered, fullDue));
    if (fScaledPixels) {
        // Replace the packed pixels before presenting the inherited geometry.
        plan = gopcompose::fullCopyPlan(whole);
    }
    PianoDpuFlipRequest request;
    if (plan.tryFlip && dpuFlip(base, &request, frameCovered)) {
        *flipped = true;
        // PianoDpuFlip returns at the latch: this is the latch as the worker saw it (a new surface only, on the 120 Hz contract).
        flipAccount();
        // DpuFlip.h leaves latchUs zero for a reshow. A sub-microsecond wait also takes the release-time fallback.
        if (fRelbufInfo && !job.refresh && request.latchUs)
            fRelbufInfoLatch = mach_absolute_time();
    }
    if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE))
        return false;
    if (fDamageMode && !*flipped && job.kind == Job::kFull && !job.refresh) {   // why a frame was composed whole, or that none of it was
        if (plan.full)
            ++*(job.frameAll ? &fWholeNoRegion : !frameCovered ? &fWholeUncovered : fullDue ? &fWholePeriodic : &fWholeOther);
        else if (plan.damage && !plan.count)
            fDamageNothing++;
    }
    bool copied = false;
    bool *frameCopied = shown ? &copied : nullptr;
    if (!*flipped && plan.count) {
        auto copy = gopgpu::Result::inactive;
        if (!job.refresh && job.kind == Job::kFull && __atomic_load_n(&fGpuPresenterActive, __ATOMIC_ACQUIRE)) {
            const bool thumb = fThumbPeriod && (!fThumbNext || jobStart >= fThumbNext);
            const bool wholeFrame = plan.full && !fScaledPixels && !thumb && frameCovered &&
                                    (onPanel.empty() || ensureBuffers());
            copy = gopgpu::present(fScanoutMap, wholeFrame && base ? gpuCopySource(base) : gopgpu::Frame{});
        }
        if (copy == gopgpu::Result::stopped || !presentationOnline() ||
            __atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE))
            return false;
        if (copy == gopgpu::Result::gpu) {
            copied = true;
            __asm__ volatile("dsb sy" ::: "memory");
            if (!onPanel.empty()) {
                // The GPU replaced every base pixel, including the old
                // glyph. Blend the new glyph with the same clipped CPU path.
                gopcompose::Plan glyph;
                gopcompose::addRect(glyph, onPanel);
                if (compose(glyph, job, base, cursor, o, onPanel))
                    return false;
            }
        } else {
            if (compose(plan, job, base, cursor, o, onPanel, nullptr, nullptr, false, frameCopied)) {
                if (!job.refresh)
                    return false; // the required row buffers could not be allocated
                fRefreshAborts++;
                gopcompose::abortedJob(fPanel, plan, onPanel);
                return true;
            }
            gopgpu::countFallback(fScanoutMap, copy);
        }
    }
    if (fAuditFailedNow) {   // the region left out a pixel that changed: damage off, the whole panel now
        fAuditFailedNow = false;
        fDamageAuditOff = true;
        GOPLOG("damage: a frame's dirty region %d,%d %dx%d left out a change: panel (%d, %d) showed #%08x, the frame has #%08x (%u of "
               "%u points differ); damage copies off for this boot, the whole panel composed now (the cursor %d,%d %dx%d)\n",
               plan.frameRect.x, plan.frameRect.y, plan.frameRect.w, plan.frameRect.h, fAuditX, fAuditY, fAuditShown, fAuditWanted,
               fAuditBad, fAuditCount, onPanel.x, onPanel.y, onPanel.w, onPanel.h);
        plan = gopcompose::planJob(fPanel, job, onPanel, whole, false);
        copied = false;
        if (compose(plan, job, base, cursor, o, onPanel, nullptr, nullptr, false, frameCopied))
            return false;
    }
    if (!*flipped && plan.full && plan.count)
        fLastFullCompose = jobStart;
    if (!*flipped && plan.count) {
        if (!restoreScaled())
            return false;
        // The copy never shows half done: the boot framebuffer goes back on the panel only now.
        if (plan.bootBack && !dpuFlip(nullptr, &request))
            copied = false;
        if (job.flip && (plan.full || plan.damage) && !job.refresh) {
            fFlipCopies++;
            if (plan.cursorForced && !fCursorForced++)
                GOPLOG("flip mode: software cursor fallback composed a frame into the boot framebuffer\n");
        }
    }
    if (!onPanel.empty()) {
        fCursorX = o.x;
        fCursorY = o.y;
    }
    if (*flipped || (plan.count && plan.full))   // the panel shows the whole current state again
        __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
    gopcompose::commitJob(fPanel, plan, *flipped, onPanel);
    if (shown) *shown = *flipped || copied;
    return true;
}

bool NativeGopDisplay::directProducerReady(const Job &job)
{
    if (!job.scanoutFamilyReady)
        return false;
    if (!job.scanoutActive)
        return true;
    pianodisplay::Fence now;
    if (!readDirectFence(now))
        return false;
    for (unsigned i = 0; i < 2; ++i)
        if ((job.scanoutActive & (1u << i)) && !now.covers(job.scanout[i].producer))
            return false;
    return true;
}

bool NativeGopDisplay::directSourcesCurrent(const Job &job)
{
    const void *surfaces[] = {job.base, job.overlay};
    for (unsigned i = 0; i < 2; ++i) {
        const auto *surface = static_cast<const IOSurface *>(surfaces[i]);
        if (surface && (ioSurfaceMemory(surface) != job.scanout[i].memory || ioSurfaceUnlockSeed(surface) != job.scanout[i].seed))
            return false;
    }
    return true;
}

bool NativeGopDisplay::runDirectJob(const Job &job, bool retired, bool covered, bool &flipped, bool *shown)
{
    using namespace gopdirect;
    const uint64_t closed = __atomic_load_n(&fDirectClosedThrough, __ATOMIC_ACQUIRE);
    if (closed && job.serial <= closed)
        return restoreDirect();
    const auto legacy = [&] {
        const bool finished = runJob(job, retired, covered, &flipped, shown);
        return finished || (!job.scaledWidth && !fScaledPixels);
    };
    if (job.refresh)
        return fDirectNeedsShadow || fDirectAwaitingBase || (closed && fDirectLastAttempt <= closed) || legacy();
    if (fDirectAwaitingBase && !(job.scanoutChanged & 1u))
        return true;

    auto *base = static_cast<IOSurface *>(const_cast<void *>(job.base));
    auto *cursor = static_cast<IOSurface *>(const_cast<void *>(job.overlay));
    const bool unsupported = !supportedShadow(job.scanoutActive, cursor != nullptr);
    bool ready = directProducerReady(job);
    bool stale = !directSourcesCurrent(job);
    auto *memory = base ? ioSurfaceMemory(base) : nullptr;
    const bool sameBacking = fDirectSurface && base &&
        (reinterpret_cast<OSObject *>(base) == fDirectSurface || memory == fDirectBacking);
    if (sameBacking && (job.scanoutChanged & 1u) && !restoreDirect())
        return false;
    if (fDirectNeedsShadow && !unsupported && !stale && ready) {
        const auto scaled = runScaledJob(job);
        if (scaled != ScaledResult::fallback) {
            if (shown) *shown = scaled == ScaledResult::shown;
            return scaled == ScaledResult::shown;
        }
    }

    if (job.serial != fDirectLastAttempt) {
        fDirectLastAttempt = job.serial;
        Reason refusal = unsupported ? Reason::slotMove : job.scanoutActive & 2u ? Reason::cursor : Reason::roles;
        if (!fScaledPixels && base && job.scanoutActive == 1 && (job.scanoutChanged & 1u) && job.scanoutFullscreen) {
            Layer layer;
            Surface &s = layer.surface;
            const auto width = ioSurfaceWidth(base), height = ioSurfaceHeight(base);
            s.width = width == kPanelWidth ? kPanelWidth : 0;
            s.height = height == kPanelHeight ? kPanelHeight : 0;
            s.fourcc = ioSurfacePixelFormat(base);
            s.planes = ioSurfacePlaneCount(base);
            if (s.planes == 1) {
                s.rowBytes = ioSurfacePlaneBytesPerRow(base, 0);
                s.offset = ioSurfacePlaneOffset(base, 0);
                s.bytesPerElement = ioSurfacePlaneBytesPerElement(base, 0) == 4 ? 4 : 0;
                const bool topMatches = s.rowBytes == ioSurfaceBytesPerRow(base) && s.offset == ioSurfaceBaseOffset(base);
                if (ioSurfacePlaneWidth(base, 0) == width && ioSurfacePlaneHeight(base, 0) == height &&
                    (s.fourcc == gopcompose::kFormatBGRALossless || topMatches) && ioSurfaceLinear(base, 1))
                    s.layout = Layout::linear;
            } else if (!s.planes) {
                s.rowBytes = ioSurfaceBytesPerRow(base);
                s.offset = ioSurfaceBaseOffset(base);
                s.bytesPerElement = ioSurfaceBytesPerElement(base) == 4 ? 4 : 0;
                if (ioSurfaceLinear(base, 0))
                    s.layout = Layout::linear;
            }
            s.allocation = memory ? memory->getLength() : 0;
            s.fence = ready ? Fence::retired : job.fenced ? Fence::pending : Fence::missing;
            if (stale)
                refusal = Reason::seedChanged;
            else if (!ready)
                refusal = s.fence == Fence::pending ? Reason::pendingFence : Reason::missingFence;
            else if (s.layout != Layout::linear)
                refusal = Reason::format;
            else if (fDpuSwaps || fVideoPhys != pianodpu::kSplash || fVideo.v_rowBytes != pianodpu::kSplashStride ||
                     fVideo.v_width != kPanelWidth || fVideo.v_height != kPanelHeight)
                refusal = Reason::hardware;
            else {
                PianoDpuDirectRequest request{};
                request.flip.size = sizeof request;
                request.flip.version = kPianoDpuDirectVersion;
                request.flip.surface = base;
                request.flip.memory = memory;
                request.flip.offset = s.offset;
                request.flip.rowBytes = s.rowBytes;
                request.flip.width = s.width;
                request.flip.height = s.height;
                request.flip.format = gopcompose::kFormatBGRA;
                request.flip.planes = s.planes;
                request.activeSlots = job.scanoutActive;
                request.changedSlots = job.scanoutChanged;
                request.seed = job.scanout[0].seed;
                request.producer = job.scanout[0].producer;
                IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
                // The producer's retained lease covers this backing, seed and fence.
                layer.src = layer.dst = {0, 0, kPanelWidth, kPanelHeight};
                layer.color = Color::matchingSdr;
                layer.identityTransform = true;
                const auto outcome = leasedHandoff(job.scanoutActive, job.scanoutChanged, layer,
                    [&] {
                        const bool acquired = gpu && gpu->callPlatformFunction("native-adreno-display-lease", false, &request,
                            nullptr, nullptr, nullptr) == kIOReturnSuccess && request.lease;
                        if (acquired && !ioSurfaceLinear(base, s.planes))
                            s.layout = Layout::unknown;
                        return acquired;
                    }, [&] {
                        __atomic_store_n(&fDirectMayFetch, true, __ATOMIC_RELEASE);
                        return callDirect(request);
                    });
                refusal = outcome.refusal;
                const auto result = outcome.result;
                if (request.lease) {
                    auto *lease = static_cast<OSObject *>(request.lease);
                    if (result == kPianoDpuFlipShown) {
                        auto *object = reinterpret_cast<OSObject *>(base);
                        object->retain();
                        OSSafeReleaseNULL(fDirectSurface);
                        fDirectSurface = object;
                        fDirectBacking = memory;
                        OSSafeReleaseNULL(fDirectLease);
                        fDirectLease = lease;
                        fDirectNeedsShadow = true;
                        fDirectAwaitingBase = false;
                        fPanel = {};
                        fPanel.flipped = true;
                        __atomic_add_fetch(&fDirectHits, 1, __ATOMIC_RELAXED);
                        ++fFlips;
                        flipped = true;
                        if (shown) *shown = true;
                        return true;
                    }
                    lease->release();
                    fDirectNeedsShadow |= outcome.needsShadow();
                    if (!fDirectNeedsShadow)
                        __atomic_store_n(&fDirectMayFetch, false, __ATOMIC_RELEASE);
                    if (refusal == Reason::none && result < kPianoDpuFlipResults)
                        __atomic_add_fetch(&fDirectDpuRefused[result], 1, __ATOMIC_RELAXED);
                }
                if (result == kPianoDpuFlipFence || result == kPianoDpuFlipStale)
                    stale = true;  // The checked revision changed after it left this worker.
                if (refusal == Reason::lease && !directProducerReady(job))
                    stale = true;
            }
        }
        if (refusal != Reason::none)
            __atomic_add_fetch(&fDirectRefused[unsigned(refusal)], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&fDirectFallbacks, 1, __ATOMIC_RELAXED);
    }

    // Outside a direct handoff the normal flip, hardware cursor and copy
    // paths own the frame. A live direct window has to retire through shadow.
    if (!fDirectNeedsShadow && !unsupported && !stale) {
        fDirectAwaitingBase = false;
        return legacy();
    }
    if (cursorPlaneEnabled() && fCursorMode && (job.overlay || job.overlayChanged))
        cursorRefusal(PianoDpuCursorResult::direct);
    // An unsupported slot, stale backing or failed producer can only keep a
    // known image. Never read the previous direct allocation as a recovery source.
    if (unsupported || stale || !ready)
        return restoreDirect();
    gopcompose::Overlay overlay;
    if (cursor && !overlayOf(cursor, job.x1, job.y1, &overlay))
        return restoreDirect();
    const auto width = uint32_t(fVideo.v_width), height = uint32_t(fVideo.v_height);
    const auto whole = gopcompose::panelRect(width, height);
    const auto onPanel = gopcompose::overlayOnPanel(overlay, width, height);
    Job shadow = job;
    shadow.flip = false;
    if (fScaledPixels || fDirectNeedsShadow || !fPanel.current)
        shadow.kind = Job::kFull;
    auto panel = fPanel;
    panel.flipped = false;
    const auto plan = gopcompose::planJob(panel, shadow, onPanel, whole);
    return settleShadow([&] {
        if (fDirectShadowSerial == job.serial)
            return ShadowResult::complete;
        if (!plan.count)
            return ShadowResult::unsupported;
        bool complete;
        if (compose(plan, shadow, base, cursor, overlay, onPanel, &complete))
            return ShadowResult::aborted;
        if (!complete)
            return ShadowResult::unsupported;
        __asm__ volatile("dsb sy" ::: "memory");
        fDirectShadowSerial = job.serial;
        return ShadowResult::complete;
    }, [&] {
        return restoreDirect() && (fDirectShadowSerial != job.serial || restoreScaled());
    }, [&] {
        fDirectAwaitingBase = false;
        gopcompose::commitJob(fPanel, plan, false, onPanel);
        __atomic_store_n(&fUnfinished, false, __ATOMIC_RELEASE);
        if (shown) *shown = fDirectShadowSerial == job.serial;
    });
}

// The newest fence the GPU handed out (the swap path only: it also looks PianoA830's service up, once a second until found).
bool NativeGopDisplay::gpuFence(uint32_t *fence, pianodisplay::Fence *direct)
{
    if (!fGpuFences || !fGpuFenceSymbol)
        return false;
    if (!fGpu) {
        const uint64_t now = mach_absolute_time();
        if (now < fGpuLookupNext)
            return false;
        uint64_t second = 0;
        nanoseconds_to_absolutetime(1000000000ull, &second);
        fGpuLookupNext = now + second;
        OSDictionary *match = IOService::serviceMatching("PianoA830");
        IOService *gpu = match ? IOService::copyMatchingService(match) : nullptr;
        if (match)
            match->release();
        if (!gpu)
            return false;
        __atomic_store_n(&fGpu, gpu, __ATOMIC_RELEASE);
        GOPLOG("GPU fences from %s: a swap's copy waits for the GPU work handed out before it (at most %u ms)\n",
              gpu->getName(), fGpuFenceWaitMs);
    }
    if (direct) {
        if (!readDirectFence(*direct) || !direct->fresh())
            return false;
        *fence = direct->issued;
        return true;
    }
    uint32_t retired = 0;
    return fGpu->callPlatformFunction(fGpuFenceSymbol, false, fence, &retired, nullptr, nullptr) == kIOReturnSuccess;
}

bool NativeGopDisplay::readDirectFence(pianodisplay::Fence &fence)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    return gpu && gpu->callPlatformFunction("native-adreno-display-fence", false, &fence,
                                            nullptr, nullptr, nullptr) == kIOReturnSuccess;
}

// The copy thread: until the GPU retired fence (32-bit sequence numbers), at most fGpuFenceWaitMs (the hang guard). True when the GPU
// retired it; *answered false when the GPU does not answer (no fence to go by: the job is drawn as without fences).
bool NativeGopDisplay::waitGpuFence(uint32_t fence, bool *answered)
{
    *answered = false;
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    if (!gpu)
        return false;
    const uint64_t start = mach_absolute_time();
    const uint32_t mode = __atomic_load_n(&fGpuFencePollMode, __ATOMIC_ACQUIRE);
    const bool deadline = mode == gopfence::Deadline;
    const uint64_t budget = fGpuFenceWaitMs * 1000000ull;
    using pianodisplay::FenceWake;
    FenceWake wake = FenceWake::Ready;
    bool watch = !fExternal && __atomic_load_n(&gGpuFenceWatch, __ATOMIC_ACQUIRE) != 0;
    FencePollTiming sample;
    // gpu-gap A (machdep.piano_gpu_fence_event=1 on the GPU): once per wait, whether PianoA830 serves the event wait; a GPU
    // that does not answer (the switch off, an older kext) leaves today's poll slices.
    const bool event = fGpuFenceEventSymbol &&
        gpu->callPlatformFunction(fGpuFenceEventSymbol, false, nullptr, nullptr, nullptr, nullptr) == kIOReturnSuccess;
    const auto elapsed = [start] {
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - start, &ns);
        return ns;
    };
    const auto readFence = [&](uint32_t *retired) {
        uint32_t submitted = 0;
        return gpu->callPlatformFunction(fGpuFenceSymbol, false, &submitted, retired, nullptr, nullptr) == kIOReturnSuccess;
    };
    const auto sleepPoll = [&](uint32_t delayNs) {
        const uint64_t before = elapsed();
        if (before >= budget)
            return;
        uint64_t slice = gopfence::kPollNs;
        if (budget - before < slice)
            slice = budget - before;
        wake = FenceWake::Ready;
        const auto noteSleep = [&](uint64_t requested) {
            if (mode != gopfence::Unavailable) {
                const uint64_t slept = elapsed() - before;
                sample.sleeps++;
                sample.sleepNs += slept;
                sample.lateSleeps += slept > 2 * requested;
            }
        };
        if (watch) {
            // Arm for the target fence. Recheck the watermark within 1 ms if the IRQ is missed.
            const IOReturn slept = gpu->callPlatformFunction("native-adreno-display-fence-watch", false, &fence, &slice, &wake, nullptr);
            if (slept == kIOReturnSuccess || slept == kIOReturnTimeout) {
                noteSleep(slice);
                if (slept == kIOReturnTimeout)
                    wake = FenceWake::Slice;
                auto *counter = slept == kIOReturnSuccess ? &gGpuWatchWakes : &gGpuWatchTimeouts;
                __atomic_fetch_add(counter, 1, __ATOMIC_RELAXED);
                return;
            }
            watch = false;
        }
        if (event) {
            // Use the shared completion event when the targeted watch is unavailable.
            const IOReturn slept = gpu->callPlatformFunction(fGpuFenceEventSymbol, false, &fence, &slice, &wake, nullptr);
            if (slept == kIOReturnSuccess || slept == kIOReturnTimeout) {
                noteSleep(slice);
                if (slept == kIOReturnTimeout)
                    wake = FenceWake::Slice;
                return;
            }
        }
        if (deadline) {
            // The interval uses a 1 ns scale. Only the display worker waits on this channel.
            if (assert_wait_timeout_with_leeway(reinterpret_cast<event_t>(&fGpuFencePollMode), THREAD_UNINT,
                    TIMEOUT_URGENCY_SYS_CRITICAL | TIMEOUT_URGENCY_LEEWAY, delayNs, 0, 1) == THREAD_WAITING)
                thread_block(THREAD_CONTINUE_NULL);
        } else {
            IOSleep(1);
        }
        wake = FenceWake::Slice;
        noteSleep(gopfence::kPollNs);
    };
    const auto result = gopfence::wait(fence, budget, deadline, readFence, elapsed, sleepPoll);
    const uint64_t waited = elapsed();
    if (result.retired) {
        if (wake == FenceWake::Event)
            fGpuEventWakes++;
        else if (wake == FenceWake::Slice)
            fGpuSliceWakes++;
    }
    if (mode != gopfence::Unavailable) {
        IOLockLock(fCopyLock);
        auto &sum = fFencePollTiming[deadline ? 1 : 0];
        sum.waits++;
        sum.sleeps += sample.sleeps;
        sum.sleepNs += sample.sleepNs;
        sum.lateSleeps += sample.lateSleeps;
        IOLockUnlock(fCopyLock);
    }
    *answered = result.answered;
    if (result.timedOut)
        fGpuTimeouts++;
    fGpuWaits++;
    fGpuWaitNs += waited;
    if (waited > fGpuWaitMaxNs)
        fGpuWaitMaxNs = waited;
    if (fLateBoostRegistered)
        lateBoost(gpu, waited, result.retired);
    return result.retired;
}

// The display worker, after a fence wait (GopLateBoost.h): a late frame asks the GPU governor for a floor. Unsupported (PianoA830
// without piano-gpu-boost=1) ends the asking for the boot; Offline (machdep.piano_gpu_boost=0) is counted and asked again later.
void NativeGopDisplay::lateBoost(IOService *gpu, uint64_t waitedNs, bool retired)
{
    const uint32_t mhz = fLateBoostUnsupported ? 0 : __atomic_load_n(&fLateBoostMhz, __ATOMIC_ACQUIRE);
    uint64_t now = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &now);
    if (!goplateboost::decide(fLateBoost, mhz, waitedNs, retired, now))
        return;
    const IOReturn result = gpu->callPlatformFunction(fGpuBoostSymbol, false, reinterpret_cast<void *>(static_cast<uintptr_t>(mhz)),
        reinterpret_cast<void *>(static_cast<uintptr_t>(goplateboost::kHoldMs)), nullptr, nullptr);
    if (result == kIOReturnSuccess) {
        if (++fLateBoostSent <= 3)
            GOPLOG("late boost: request %llu: %u MHz for %u ms after a fence wait of %llu us\n", fLateBoostSent, mhz,
                   goplateboost::kHoldMs, waitedNs / 1000);
    } else if (result == kIOReturnUnsupported) {
        fLateBoostUnsupported = true;
        fLateBoost.lastRequestNs = 0;
        GOPLOG("late boost: PianoA830 answers unsupported (it runs without piano-gpu-boost=1): off for this boot\n");
    } else if (result == kIOReturnOffline) {
        fLateBoostRefused++;
        fLateBoost.lastRequestNs = 0;   // nothing is in force: the next late wait enters again
    } else {
        fLateBoostFailed++;
        fLateBoost.lastRequestNs = 0;
    }
}

// The copy thread, without waiting: whether the GPU retired fence (true when it does not answer).
bool NativeGopDisplay::gpuRetired(uint32_t fence)
{
    IOService *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
    uint32_t submitted = 0, retired = 0;
    if (!gpu || gpu->callPlatformFunction(fGpuFenceSymbol, false, &submitted, &retired, nullptr, nullptr) != kIOReturnSuccess)
        return true;
    return static_cast<int32_t>(retired - fence) >= 0;
}

void NativeGopDisplay::copyThreadMain(void *owner, wait_result_t)
{
    static_cast<NativeGopDisplay *>(owner)->copyLoop();
    thread_terminate(current_thread());
}

// The copy thread: takes the waiting job (busy with it under the lock, so a swap that takes its surfaces off the screen waits), waits
// for its GPU fence, draws it, and when a swap waits for it tells the work loop.
void NativeGopDisplay::copyLoop()
{
    Job retryJob;
    IOLockLock(fCopyLock);
    while (!fCopyStop) {
        if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE)) {
            if (retryJob.serial) {
                gopcompose::finishJob(fBusy, &fDoneSerial, 0);
                IOLockUnlock(fCopyLock);
                releaseJob(retryJob);
                retryJob = {};
                fJobDone->interruptOccurred(nullptr, nullptr, 0);
                IOLockLock(fCopyLock);
            }
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        if (!presentationOnline()) {
            IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
            continue;
        }
        if (fDirectBarrier) {
            if (fDirectBarrierDone) {
                IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
                continue;
            }
            if (fShotEnabled)
                fCapture.beginWrite();
            IOLockUnlock(fCopyLock);
            const bool ready = restoreDirect();
            IOLockLock(fCopyLock);
            if (fShotEnabled)
                fCapture.finishWrite();
            fDirectBarrierOK = ready;
            fDirectBarrierDone = true;
            IOLockWakeup(fCopyLock, &fDirectBarrierDone, false);
            continue;
        }
        bool on;
        if (fPanelPower.begin(on)) {
            const uint32_t system = fPanelSystem, api = fPanelAPI;
            IOLockUnlock(fCopyLock);
            if (!fDirectEnabled || fDpuPanel)
                setPanelPower(on, system, api);
            IOLockLock(fCopyLock);
            fPanelPower.finish(on);
            if (fPanelPower.wakeComplete) {
                IOLockUnlock(fCopyLock);
                fJobDone->interruptOccurred(nullptr, nullptr, 0);
                IOLockLock(fCopyLock);
            }
            continue;
        }
        Job job;
        if (!fPanelPower.canPresent() || (!retryJob.serial && !gopcompose::takeJob(fSlot, fBusy, &job))) {
            if (!fDirectLease) {
                IOLockSleep(fCopyLock, &fSlot, THREAD_UNINT);
                continue;
            }
            // A writer, producer exit, or reset may arrive without a swap.
            // Release only after the worker confirms the return to shadow.
            uint64_t deadline;
            clock_interval_to_deadline(16, kMillisecondScale, &deadline);
            if (IOLockSleepDeadline(fCopyLock, &fSlot, deadline, THREAD_UNINT) == THREAD_TIMED_OUT &&
                !fCopyStop && !fDirectBarrier) {
                IOLockUnlock(fCopyLock);
                auto *gpu = __atomic_load_n(&fGpu, __ATOMIC_ACQUIRE);
                const bool current = fDirectLastAttempt > __atomic_load_n(&fDirectClosedThrough, __ATOMIC_ACQUIRE) &&
                    gpu && gpu->callPlatformFunction("native-adreno-display-lease-current", false, fDirectLease,
                                                                      nullptr, nullptr, nullptr) == kIOReturnSuccess;
                IOLockLock(fCopyLock);
                if (!current && !fCopyStop && !fDirectBarrier) {
                    if (fShotEnabled)
                        fCapture.beginWrite();
                    IOLockUnlock(fCopyLock);
                    restoreDirect();
                    IOLockLock(fCopyLock);
                    if (fShotEnabled)
                        fCapture.finishWrite();
                }
            }
            continue;
        }
        if (retryJob.serial) {
            job = retryJob;
            retryJob = {};
        }
        uint64_t waited = 0;
        absolutetime_to_nanoseconds(mach_absolute_time() - fCopyRequestTime, &waited);
        IOLockUnlock(fCopyLock);
        if (waited > 20000000) {
            fWakeLate++;
            if (waited > fWakeMaxNs)
                fWakeMaxNs = waited;
        }
        if (fCopyAB) {   // native-gop-display-copy-ab: the read mode the work loop asked for, from this job on
            const uint32_t wanted = __atomic_load_n(&fCopyModeWanted, __ATOMIC_ACQUIRE);
            if (wanted != fCopyMode) {
                releaseSurfaceMaps();
                fCopyMode = wanted;
                fAbSwitches++;
            }
        }
        bool answered = false;   // a GPU that does not answer has no fence to go by: drawn as without fences
        const bool retired = !job.fenced || waitGpuFence(job.fence, &answered) || !answered;
        if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) || !presentationOnline()) {
            retryJob = job;
            IOLockLock(fCopyLock);
            continue;
        }
        const bool covered = job.fenced && answered && retired;
        bool flipped = false;
        IOLockLock(fCopyLock);
        if (fPanelNeedsFull) {
            fPanel.current = false;
            fPanel.sinceFull = {};
            fPanelNeedsFull = false;
        }
        if (fShotEnabled)
            fCapture.beginWrite();
        const bool recoverNative = fNativeRecovery == NativeRecovery::pending;
        const uint64_t drawAt = fWakeFrameSync && job.kind == Job::kFull && job.base && !job.refresh ? mach_absolute_time() : 0;
        IOLockUnlock(fCopyLock);
        bool settled = true;
        bool shown = false;
        fFrameInfoFlipTime = 0;
        if (fRelbufInfo)
            fRelbufInfoLatch = 0;
        if (recoverNative) {
            settled = runNativeRecovery(job, retired);
            shown = settled;
        } else if (fPhysical)
            flipped = runDpJob(job, job.fenced ? answered && retired : job.scanoutFamilyReady);
        else if (fDirectEnabled)
            settled = runDirectJob(job, retired, covered, flipped, drawAt ? &shown : nullptr);
        else {
            const bool finished = runJob(job, retired, covered, &flipped, drawAt ? &shown : nullptr);
            settled = finished || (!job.scaledWidth && !fScaledPixels);
        }
        IOLockLock(fCopyLock);
        if (fShotEnabled)
            fCapture.finishWrite();
        if (fCopyStop) {
            retryJob = job;
            break;
        }
        if (recoverNative && settled)
            fNativeRecovery = NativeRecovery::complete;
        if (__atomic_load_n(&fScaleTerminal, __ATOMIC_ACQUIRE) || !presentationOnline()) {
            retryJob = job;
            continue;
        }
        if (!settled) {
            if (recoverNative && fSlot.busy) {
                // The newer job can complete the native copy and covers the
                // outstanding serial once it finishes.
                fBusy = {};
                IOLockUnlock(fCopyLock);
                releaseJob(job);
                IOLockLock(fCopyLock);
                continue;
            }
            // Keep the job and its family serial for another attempt unless stopping.
            retryJob = job;
            if (fCopyStop)
                break;
            uint64_t retry;
            clock_interval_to_deadline(16, kMillisecondScale, &retry);
            if (!fDirectBarrier)
                IOLockSleepDeadline(fCopyLock, &fSlot, retry, THREAD_UNINT);
            continue;
        }
        // The panel-power worker can finish a draw before the work loop runs its power-on notification.
        if (drawAt && shown && ((fDpuPanel || fDirectEnabled) ? fPanelPower.canPresent()
                              : !__atomic_load_n(&fCursorDisplayOff, __ATOMIC_ACQUIRE))) {
            __asm__ volatile("dsb sy" ::: "memory");
            __atomic_store_n(&fWakeFrameAt, drawAt, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&fLastFlipped, flipped, __ATOMIC_RELEASE);
        uint64_t done = 0;
        const bool signal = gopcompose::finishJob(fBusy, &done, fWaitSerial);
        fDoneSerial = done;
        if (fFrameInfoMode && signal)
            fFrameInfoJob = {done, flipped ? fFrameInfoFlipTime : 0, flipped && fRelbufInfo ? fRelbufInfoLatch : 0};
        if (fPhysical)
            fDpLatchedGeneration = flipped ? job.displayGeneration : 0;
        IOLockUnlock(fCopyLock);
        releaseJob(job);
        if (signal && fJobDone)
            fJobDone->interruptOccurred(nullptr, nullptr, 0);
        IOLockLock(fCopyLock);
    }
    IOLockUnlock(fCopyLock);
    clearCursorPlane();
    if (fDirectEnabled) {
        restoreDirect();
        // PianoDpu still holds the wired backing if scanout is indeterminate.
        OSSafeReleaseNULL(fDirectSurface);
        OSSafeReleaseNULL(fDirectLease);
        if (fDirectShadowPixels) {
            IOFreeData(fDirectShadowPixels, fVideo.v_rowBytes * fVideo.v_height);
            fDirectShadowPixels = nullptr;
        }
    }
    releaseJob(retryJob);
    if (presentationOnline() && (fPanelNeedsWake || fPanelTouch))
        setPanelPower(true, 0, 0);
    OSSafeReleaseNULL(fPanelTouch);
    IOLockLock(fCopyLock);
    fCopyThreadDone = true;
    IOLockWakeup(fCopyLock, &fCopyThreadDone, false);
    IOLockUnlock(fCopyLock);
}

// The kernel address of a surface's memory, mapped once for the next jobs. *cached: the mapping is cacheable (copy mode bit 1).
const uint8_t *NativeGopDisplay::surfaceBytes(IOSurface *surface, IOMemoryDescriptor *memory, bool *cached)
{
    SurfaceMap *slot = &fSurfaceMaps[0];
    for (SurfaceMap &entry : fSurfaceMaps) {
        if (entry.surface == surface && entry.map->getMemoryDescriptor() == memory) {
            entry.used = ++fSurfaceMapClock;
            *cached = (entry.map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
            return reinterpret_cast<const uint8_t *>(entry.map->getVirtualAddress());
        }
        if (entry.used < slot->used)
            slot = &entry;
    }
    if (slot->surface)
        dropSurfaceMap(*slot);
    // The memory's own direction, read-only only when that is refused (PianoDpuFlipClient.h, pianoPrepareSurface): another holder
    // that prepared it read-only first (PianoDpu's window before 2026-11-15) makes XNU refuse a prepare that may write.
    const PianoPrepared how = pianoPrepareSurface(
        [memory](bool readOnly) { return memory->prepare(readOnly ? kIODirectionOut : kIODirectionNone) == kIOReturnSuccess; });
    if (how == pianoPrepareNone) {
        fMapFailures++;
        return nullptr;
    }
    if (how == pianoPrepareReadOnly && fReadOnlyPrepares++ < 4)
        GOPLOG("a %llux%llu surface's memory is prepared read-only by another holder: read through a read-only prepare (%llu so far)\n",
              ioSurfaceWidth(surface), ioSurfaceHeight(surface), fReadOnlyPrepares);
    IOMemoryMap *map = nullptr;
    if (fCopyMode & kCopyCachedRead) {   // native-gop-display-copy bit 1: cacheable, invalidated before each read (compose)
        map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (!map && !fCachedMapRefused) {
            fCachedMapRefused = true;
            GOPLOG("a cacheable mapping of a %llux%llu surface was refused: it is read uncached\n", ioSurfaceWidth(surface),
                  ioSurfaceHeight(surface));
        }
    }
    if (!map)
        map = memory->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapReadOnly);
    if (!map) {
        memory->complete();
        fMapFailures++;
        return nullptr;
    }
    reinterpret_cast<OSObject *>(surface)->retain();
    *slot = {surface, map, ++fSurfaceMapClock};
    *cached = (map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
    return reinterpret_cast<const uint8_t *>(map->getVirtualAddress());
}

// Copy mode bit 1: before a cacheable read of memory others write (the GPU through the SMMU, not snooping the CPU's caches), every
// cache line of the range is cleaned and invalidated to the point of coherency by VA (DC CIVAC: a read-permission operation, so a
// read-only mapping takes it; this kernel is not built IO-coherent, so IOKit's incoherent-IO flush would be a set/way flush of the
// whole cache above its bulk size). Lines this alias never dirtied are only dropped; the next loads fetch what memory holds. It runs
// after the job's fence wait, over exactly the rows (or row spans) the job reads; one barrier after the last range.
static void invalidateForRead(const uint8_t *start, uint64_t length, bool barrier = true)
{
    uint64_t ctr;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t line = 4ull << ((ctr >> 16) & 15);   // DminLine: the smallest data cache line
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t p = reinterpret_cast<uintptr_t>(start) & ~(line - 1); p < end; p += line)
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
    if (barrier)
        __asm__ volatile("dsb sy" ::: "memory");
}

struct GopShotRead {
    NativeGopDisplay *display;
    struct sysctl_req *req;
    uint64_t epoch;
    uint8_t *chunk;
    size_t pixelBytes = 0;
};

int NativeGopDisplay::shotCheckLocked(uint64_t epoch) const
{
    const int state = fCapture.check(epoch, presentationOnline() && fPanelPower.canPresent(),
                                     __atomic_load_n(&fScaledPixels, __ATOMIC_ACQUIRE));
    return state ? state : fDirectBarrier ? EBUSY : 0;
}

int NativeGopDisplay::shotRead(void *context, const OSObject *surface, IOMemoryMap *map, uint64_t offset, uint32_t stride)
{
    auto *read = static_cast<GopShotRead *>(context);
    auto *display = read->display;
    uint32_t format = GOP_SHOT_BGRA8;
    if (surface) {
        format = ioSurfacePixelFormat(reinterpret_cast<const IOSurface *>(surface));
        if (format != GOP_SHOT_BGRA8 && format != GOP_SHOT_BGA)
            return ENOTSUP;
    } else {
        if (display->fVideo.v_width != GOP_SHOT_WIDTH || display->fVideo.v_height != GOP_SHOT_HEIGHT ||
            display->fVideo.v_rowBytes > UINT16_MAX)
            return ENXIO;
        map = display->fScanoutMap;   // stop() drains the OID before releasing this mapping
        stride = static_cast<uint32_t>(display->fVideo.v_rowBytes);
    }
    const uint64_t address = map ? map->getVirtualAddress() : 0;
    const int bounds = gop_shot_bounds(address != 0, map ? map->getLength() : 0, offset, stride);
    if (bounds)
        return bounds;
    const auto *bytes = reinterpret_cast<const uint8_t *>(address) + offset;
    const bool cached = surface && (map->getMapOptions() & kIOMapCacheMask) == kIOMapCopybackCache;
    const GopShotHeader header{GOP_SHOT_VERSION, GOP_SHOT_WIDTH, GOP_SHOT_HEIGHT, format,
                               surface ? GOP_SHOT_FLIP : GOP_SHOT_BOOT};
    int error = SYSCTL_OUT(read->req, &header, sizeof header);
    while (!error) {
        uint64_t at = 0;
        const size_t count = gop_shot_chunk(read->pixelBytes, stride, &at);
        if (!count)
            break;
        // A reader never waits for a presentation. The lock covers one
        // kernel copy so the worker can flip or write GOP between chunks.
        // User faults and copyout happen after unlocking.
        if (!IOLockTryLock(display->fCopyLock))
            return EBUSY;
        error = display->shotCheckLocked(read->epoch);
        if (!error) {
            if (cached)
                invalidateForRead(bytes + at, count);
            memcpy(read->chunk, bytes + at, count);
        }
        IOLockUnlock(display->fCopyLock);
        if (!error) {
            error = SYSCTL_OUT(read->req, read->chunk, count);
            if (!error)
                read->pixelBytes += count;
        }
    }
    return error;
}

int NativeGopDisplay::shotSysctl(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
    auto *display = static_cast<NativeGopDisplay *>(arg);
    const int access = gop_shot_access(display->fShotEnabled, kauth_cred_issuser(kauth_cred_get()), req->newptr != 0);
    if (access)
        return access;
    if (!req->oldptr)
        return SYSCTL_OUT(req, nullptr, GOP_SHOT_BYTES);
    if (req->oldlen < GOP_SHOT_BYTES)
        return ENOMEM;
    const auto nowUs = [] {
        uint64_t ns;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        return ns / 1000;
    };
    const bool diagnose = display->fShotDiagnostics;
    const uint64_t startUs = diagnose ? nowUs() : 0;
    uint64_t epoch = 0;
    PianoDpuScanoutDiagnostics dpuDiagnostics;
    size_t pixelBytes = 0;
    const auto busy = [&](gopshot::BusyReason reason, uint64_t endEpoch) {
        if (diagnose) {
            const uint64_t endUs = nowUs();
            const auto wide = [](uint64_t value) { return static_cast<unsigned long long>(value); };
            const auto &before = dpuDiagnostics.before;
            const auto &after = dpuDiagnostics.after;
            IOLog("NativeGopDisplay: gop-shot EBUSY reason=%s count=%llu start-us=%llu end-us=%llu epoch=%llu/%llu bytes=%zu "
                  "before=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu "
                  "after=%u target=%s/%08x/%u state=%u flips=%llu reshows=%llu to-boot=%llu\n",
                  gopshot::busyReasonName(reason), wide(display->fShotBusy.record(reason)), wide(startUs), wide(endUs),
                  wide(epoch), wide(endEpoch), pixelBytes,
                  unsigned(before.available), before.surface ? "surface" : "boot", before.base, before.stride, before.state,
                  wide(before.flips), wide(before.reshows), wide(before.toBoot),
                  unsigned(after.available), after.surface ? "surface" : "boot", after.base, after.stride, after.state,
                  wide(after.flips), wide(after.reshows), wide(after.toBoot));
        }
        return EBUSY;
    };
    if (!IOLockTryLock(display->fCopyLock))
        return busy(gopshot::BusyReason::copyLock, epoch);
    epoch = display->fCapture.epoch;
    const int ready = display->shotCheckLocked(epoch);
    IOLockUnlock(display->fCopyLock);
    if (ready)
        return ready == EBUSY ? busy(gopshot::BusyReason::oddEpoch, epoch) : ready;
    auto *chunk = static_cast<uint8_t *>(IOMallocData(GOP_SHOT_CHUNK_BYTES));
    if (!chunk)
        return ENOMEM;
    GopShotRead read{display, req, epoch, chunk};
    PianoDpuScanoutRequest request{shotRead, &read, 0};
    OSDictionary *match = IOService::serviceMatching(kPianoDpuServiceClass);
    IOService *dpu = match ? IOService::copyMatchingService(match) : nullptr;
    OSSafeReleaseNULL(match);
    const IOReturn result = dpu ? dpu->callPlatformFunction(kPianoDpuScanoutFunction, false, &request,
                                                          diagnose ? &dpuDiagnostics : nullptr, nullptr, nullptr)
                                : kIOReturnNotFound;
    OSSafeReleaseNULL(dpu);
    if (result == kIOReturnNotFound)
        request.error = shotRead(&read, nullptr, nullptr, 0, 0);
    IOFreeData(chunk, GOP_SHOT_CHUNK_BYTES);
    pixelBytes = read.pixelBytes;
    if (result == kIOReturnBusy)
        return busy(gopshot::dpuBusyReason(dpuDiagnostics.busy), epoch);
    if (result != kIOReturnSuccess && result != kIOReturnNotFound)
        return ENXIO;
    if (request.error && request.error != EBUSY)
        return request.error;
    if (!IOLockTryLock(display->fCopyLock))
        return busy(gopshot::BusyReason::copyLock, epoch);
    const int stable = display->shotCheckLocked(epoch);
    const uint64_t endEpoch = display->fCapture.epoch;
    IOLockUnlock(display->fCopyLock);
    if (stable == ENXIO || stable == ENOTSUP)
        return stable;
    if (stable || request.error)
        return busy(gopshot::BusyReason::finalEpoch, endEpoch);
    return 0;
}

void NativeGopDisplay::registerShot()
{
    bzero(&fShotOid, sizeof fShotOid);
    fShotOid.oid_parent = &sysctl__machdep_children;
    fShotOid.oid_number = OID_AUTO;
    fShotOid.oid_kind = int(CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    fShotOid.oid_arg1 = this;
    fShotOid.oid_name = "native_gop_display_shot";
    fShotOid.oid_handler = shotSysctl;
    fShotOid.oid_fmt = "S,GopShotHeader";
    fShotOid.oid_descr = "Root-only native panel scanout debugging";
    fShotOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&fShotOid);
    fShotRegistered = true;
}

int NativeGopDisplay::directStats(struct sysctl_oid *, void *arg, int, struct sysctl_req *req)
{
    if (req->newptr)
        return EPERM;
    auto *display = static_cast<NativeGopDisplay *>(arg);
    char report[2048];
    unsigned used = 0;
    const auto append = [&](const char *prefix, const char *name, const uint64_t *counter) {
        const uint64_t value = __atomic_load_n(counter, __ATOMIC_RELAXED);
        const int size = snprintf(report + used, sizeof report - used, "%s%s%s=%llu", used ? " " : "", prefix, name,
                                  static_cast<unsigned long long>(value));
        if (size > 0 && unsigned(size) < sizeof report - used)
            used += unsigned(size);
    };
    append("", "hits", &display->fDirectHits);
    append("", "fallbacks", &display->fDirectFallbacks);
    const char *const names[] = {
        "none", "disabled", "layers", "roles", "z-order", "detach", "geometry", "color", "format", "bounds",
        "missing-fence", "pending-fence", "visibility", "hardware", "in-flight", "serial", "cursor", "slot-move", "seed", "lease"
    };
    static_assert(sizeof names / sizeof names[0] == unsigned(gopdirect::Reason::count));
    for (unsigned i = 1; i < sizeof names / sizeof names[0]; ++i)
        append("", names[i], &display->fDirectRefused[i]);
    for (unsigned i = 1; i < kPianoDpuFlipResults; ++i)
        append("dpu-", pianoDpuFlipResultName(i), &display->fDirectDpuRefused[i]);
    return SYSCTL_OUT(req, report, used + 1);
}

void NativeGopDisplay::registerDirectStats()
{
    fDirectOid.oid_parent = &sysctl__machdep_children;
    fDirectOid.oid_number = OID_AUTO;
    fDirectOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    fDirectOid.oid_arg1 = this;
    fDirectOid.oid_name = "piano_dpu_direct_scanout";
    fDirectOid.oid_handler = directStats;
    fDirectOid.oid_fmt = "A";
    fDirectOid.oid_descr = "NativeGopDisplay direct scanout outcomes";
    fDirectOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&fDirectOid);
}

// The rows [y0, y1) and columns [x0, x1) of a source (its own coordinates, clipped to it) that a composition reads.
static void invalidateRows(const gopcompose::RowSource &source, int64_t x0, int64_t x1, int64_t y0, int64_t y1)
{
    x0 = gopcompose::max64(x0, 0);
    y0 = gopcompose::max64(y0, 0);
    x1 = gopcompose::min64(x1, source.width);
    y1 = gopcompose::min64(y1, source.height);
    if (x1 <= x0 || y1 <= y0)
        return;
    const unsigned pixelBytes = gopcompose::bytesPerPixel(source.format);
    if (x0 == 0 && uint64_t(x1) == source.width) {   // whole rows: one range
        invalidateForRead(source.bytes + uint64_t(y0) * source.rowBytes,
                          uint64_t(y1 - y0 - 1) * source.rowBytes + uint64_t(x1) * pixelBytes, false);
        return;
    }
    for (int64_t y = y0; y < y1; y++)
        invalidateForRead(source.bytes + uint64_t(y) * source.rowBytes + uint64_t(x0) * pixelBytes, uint64_t(x1 - x0) * pixelBytes, false);
}

void NativeGopDisplay::stopCopies()
{
    if (!fCopyLock)
        return;
    IOLockLock(fCopyLock);
    fCopyStop = true;
    IOLockWakeup(fCopyLock, &fSlot, true);
    while (!fCopyThreadDone)
        IOLockSleep(fCopyLock, &fCopyThreadDone, THREAD_UNINT);
    const bool left = fSlot.busy;
    const Job job = fSlot.job;
    fSlot = gopcompose::Slot();
    IOLockUnlock(fCopyLock);
    if (left)
        releaseJob(job);
    IOLockFree(fCopyLock);
    fCopyLock = nullptr;
}

// A kept map let go: its memory's prepare() completed (the map's descriptor is the one prepared), the map and the surface released.
void NativeGopDisplay::dropSurfaceMap(SurfaceMap &entry)
{
    if (IOMemoryDescriptor *memory = entry.map->getMemoryDescriptor())
        memory->complete();
    entry.map->release();
    reinterpret_cast<OSObject *>(entry.surface)->release();
    entry = {};
}

void NativeGopDisplay::releaseSurfaceMaps()
{
    for (SurfaceMap &entry : fSurfaceMaps)
        if (entry.surface)
            dropSurfaceMap(entry);
}

// The row buffers (the panel's width) and the conversion tables, once.
bool NativeGopDisplay::ensureBuffers()
{
    if (fLine)
        return true;
    fRowBytes = (fPhysical ? 3840u : fVideo.v_width) * 8;
    fRow = static_cast<uint8_t *>(IOMalloc(fRowBytes));
    fOverlayRow = static_cast<uint32_t *>(IOMalloc(fRowBytes / 2));
    fTables = static_cast<gopcompose::Tables *>(IOMalloc(sizeof(gopcompose::Tables)));
    uint32_t *line = static_cast<uint32_t *>(IOMalloc(fRowBytes / 2));
    if (!fRow || !fOverlayRow || !fTables || !line) {
        if (fRow)
            IOFree(fRow, fRowBytes);
        if (fOverlayRow)
            IOFree(fOverlayRow, fRowBytes / 2);
        if (fTables)
            IOFree(fTables, sizeof(gopcompose::Tables));
        if (line)
            IOFree(line, fRowBytes / 2);
        fRow = nullptr;
        fOverlayRow = nullptr;
        fTables = nullptr;
        GOPLOG("no memory for the row buffers\n");
        return false;
    }
    fTables->init();
    fLine = line;
    return true;
}

// A surface opened for one job: mapped (kept for the next jobs), prepared, its rows checked against its memory. base: layer 0 ('BGRA',
// 'RGhA', or 'b3a8''s colour plane), else layer 1 ('BGRA').
bool NativeGopDisplay::openSource(IOSurface *surface, gopcompose::RowSource *source, Mapped *mapped, bool base)
{
    const uint64_t width = ioSurfaceWidth(surface), height = ioSurfaceHeight(surface);
    uint64_t rowBytes = ioSurfaceBytesPerRow(surface), offset = ioSurfaceBaseOffset(surface);
    const uint32_t format = ioSurfacePixelFormat(surface);
    IOMemoryDescriptor *memory = ioSurfaceMemory(surface);
    if (base && format != fSurfaceFormat) {
        GOPLOG("surface %llux%llu row %llu offset %llu format %#x memory %p\n", width, height, rowBytes, offset, format, memory);
        for (uint32_t plane = 0, planes = ioSurfacePlaneCount(surface); plane < planes; plane++)
            GOPLOG(" plane %u: %llux%llu offset %llu row %llu element %llu\n", plane, ioSurfacePlaneWidth(surface, plane),
                  ioSurfacePlaneHeight(surface, plane), ioSurfacePlaneOffset(surface, plane), ioSurfacePlaneBytesPerRow(surface, plane),
                  ioSurfacePlaneBytesPerElement(surface, plane));
        fSurfaceFormat = format;
    }
    // '&BGA' (gopcompose::kFormatBGRALossless) is read as BGRA from its one plane, for a frame and for the cursor.
    const bool lossless = format == gopcompose::kFormatBGRALossless;
    const uint32_t readFormat = lossless ? gopcompose::kFormatBGRA : format;
    bool usable = lossless || (base ? gopcompose::baseFormat(format) : format == gopcompose::kFormatBGRA);
    const uint32_t planes = ioSurfacePlaneCount(surface);
    if (usable && fDirectEnabled)
        usable = ioSurfaceLinear(surface, planes) && (lossless ? planes == 1 : planes <= (format == gopcompose::kFormatB3A8 ? 2u : 1u));
    if (usable && (format == gopcompose::kFormatB3A8 || lossless)) {   // the colour plane ('b3a8': alpha is not shown)
        usable = planes && ioSurfacePlaneBytesPerElement(surface, 0) == 4 &&
                 (!fDirectEnabled || (ioSurfacePlaneWidth(surface, 0) == width && ioSurfacePlaneHeight(surface, 0) == height));
        if (usable) {
            offset = ioSurfacePlaneOffset(surface, 0);
            rowBytes = ioSurfacePlaneBytesPerRow(surface, 0);
        }
    }
    const uint64_t pixelBytes = gopcompose::bytesPerPixel(readFormat);
    if (usable && fDirectEnabled && !lossless && format != gopcompose::kFormatB3A8) {
        usable = ioSurfaceBytesPerElement(surface) == pixelBytes;
        if (usable && planes == 1)
            usable = offset == ioSurfacePlaneOffset(surface, 0) && rowBytes == ioSurfacePlaneBytesPerRow(surface, 0) &&
                     width == ioSurfacePlaneWidth(surface, 0) && height == ioSurfacePlaneHeight(surface, 0) &&
                     ioSurfacePlaneBytesPerElement(surface, 0) == pixelBytes;
    }
    if (!memory || !usable || !width || !height || width > 16384 || height > 16384 ||
        !gopcompose::surfaceRowsFit(memory->getLength(), offset, rowBytes, width * pixelBytes, height)) {
        static unsigned refused;
        if (refused++ < 8)
            GOPLOG("%s surface %llux%llu format %#x row %llu offset %llu (memory %llu bytes) is not read\n", base ? "a frame" : "a cursor",
                  width, height, format, rowBytes, offset, memory ? static_cast<uint64_t>(memory->getLength()) : 0ull);
        return false;
    }
    bool cached = false;
    const uint8_t *bytes = surfaceBytes(surface, memory, &cached);   // mapped and prepared once, kept for the next jobs
    if (!bytes) {
        GOPLOG("cannot map a %llux%llu surface\n", width, height);
        return false;
    }
    *source = {bytes + offset, rowBytes, static_cast<uint32_t>(width), static_cast<uint32_t>(height), readFormat};
    *mapped = {memory, cached};
    return true;
}

struct NativeGopDisplay::BandWork {
    NativeGopDisplay *owner;
    const gopcopy::Schedule &schedule;
    const gopcompose::RowSource *base;
    const gopcompose::RowSource *cursor;
    const gopcompose::Overlay &overlay;
    const Rect &onPanel;
    const Job &job;
    uint8_t *destination;
    size_t lineBytes;
    size_t stride;
    bool writeCombined;
    IOLock *doneLock;
    uint32_t *pending;
};

struct NativeGopDisplay::BandWorker {
    const BandWork *work;
    uint8_t *workspace = nullptr;
    uint64_t readNs = 0, convertNs = 0, writeNs = 0;
    unsigned index;
    bool aborted = false;
};

// Each worker owns its workspace and writes disjoint spans of the destination.
void NativeGopDisplay::composeBands(BandWorker &worker)
{
    const BandWork &work = *worker.work;
    const size_t lineBytes = work.lineBytes;
    auto *workspace = worker.workspace;
    auto *line = workspace ? reinterpret_cast<uint32_t *>(workspace) : fLine;
    auto *scratch = workspace ? workspace + lineBytes : fRow;
    auto *overlayScratch = workspace ? reinterpret_cast<uint32_t *>(workspace + 3 * lineBytes) : fOverlayRow;
    worker.aborted = !work.schedule.copyWorker(worker.index, [&](const Rect &rect) {
        uint64_t mark = mach_absolute_time();
        const int32_t right = static_cast<int32_t>(rect.right());
        for (int32_t y = rect.y; y < rect.bottom(); ++y) {
            if (work.job.refresh && __atomic_load_n(&fAbortSerial, __ATOMIC_ACQUIRE) == work.job.serial)
                return false;
            const uint32_t count = gopcompose::readBaseSpan(line, scratch, y, rect.x, right, work.base);
            uint64_t now = mach_absolute_time(), ns = 0;
            absolutetime_to_nanoseconds(now - mark, &ns);
            worker.readNs += ns;
            mark = now;
            gopcompose::convertBaseSpan(line, scratch, rect.x, right, count, work.base, *fTables);
            if (work.cursor)
                gopcompose::blendOverlayRow(line, overlayScratch, y, rect.x, right, work.cursor, work.overlay, work.onPanel);
            now = mach_absolute_time();
            absolutetime_to_nanoseconds(now - mark, &ns);
            worker.convertNs += ns;
            mark = now;
            memcpy(work.destination + uint64_t(y) * work.stride + uint64_t(rect.x) * 4,
                   line + rect.x, static_cast<size_t>(rect.w) * 4);
            now = mach_absolute_time();
            absolutetime_to_nanoseconds(now - mark, &ns);
            worker.writeNs += ns;
            mark = now;
        }
        return true;
    });
    // Drain this CPU's scanout stores before joining or switching the DPU
    // back to the boot framebuffer. Staged shadow rows are ordinary RAM.
    if (work.writeCombined)
        __asm__ volatile("dsb sy" ::: "memory");
}

void NativeGopDisplay::copyBandThreadMain(void *arg, wait_result_t)
{
    auto &worker = *static_cast<BandWorker *>(arg);
    const BandWork &work = *worker.work;
    work.owner->composeBands(worker);
    IOFree(worker.workspace, 4 * work.lineBytes);
    IOLockLock(work.doneLock);
    if (--*work.pending == 0)
        IOLockWakeup(work.doneLock, work.pending, true);
    // The caller may release the job and this stack-backed work after unlock.
    IOLockUnlock(work.doneLock);
    thread_terminate(current_thread());
}

// A plan's rectangles into the boot framebuffer (the copy thread): per row, layer 0's part read in one run and converted (black where
// it has no pixel), layer 1's glyph blended over it, the row written at once (the framebuffer is write-combined). A plan for the whole
// panel is a frame: its time, statistics and thumbnail are the periodic line's; a cursor plan redraws the cursor's old and new
// rectangles only (the cursor line's time). Returns true if allocation fails or a refresh stops at a swap's request (fAbortSerial).
bool NativeGopDisplay::compose(const gopcompose::Plan &plan, const Job &job, IOSurface *base, IOSurface *cursor,
                               const gopcompose::Overlay &o, const Rect &onPanel, bool *complete, const ScaledCopy *scaled,
                               bool recovering, bool *frameCopied)
{
    if (complete)
        *complete = false;
    if (!fScanout || !plan.count)
        return false;
    if (!ensureBuffers())
        return true;
    const bool full = plan.full, refresh = job.refresh;
    uint64_t partialLaps = 0;
    uint64_t &prepareNs = full ? fPrepareNs : partialLaps, &readNs = full ? fReadNs : partialLaps;
    uint64_t &convertNs = full ? fConvertNs : partialLaps, &writeNs = full ? fWriteNs : partialLaps;
    const uint64_t abReadBefore = readNs;   // copy-ab: this copy's own read time
    const uint64_t began = mach_absolute_time();
    uint64_t mark = began, now;
    auto lap = [&](uint64_t &total) {
        now = mach_absolute_time();
        uint64_t ns;
        absolutetime_to_nanoseconds(now - mark, &ns);
        total += ns;
        mark = now;
    };
    const bool first = full && !refresh && base && !fCopies && fSurfaceFormat == 0;
    gopcompose::RowSource baseRows, cursorRows;
    Mapped baseMap = {}, cursorMap = {};
    const bool haveBase = base && openSource(base, &baseRows, &baseMap, true);
    const bool haveCursor = cursor && o.visible && !onPanel.empty() && openSource(cursor, &cursorRows, &cursorMap, false);
    if (complete && ((base && !haveBase) || (cursor && !onPanel.empty() && !haveCursor)))
        return false;
    if (scaled && (!haveBase || baseRows.width != scaled->size.width || baseRows.height != scaled->size.height))
        return false;
    const bool staged = complete && (fDirectEnabled || (!scaled && !recovering));
    if (staged && !scaled && !fDirectShadowPixels) {
        fDirectShadowPixels = static_cast<uint8_t *>(IOMallocData(fVideo.v_rowBytes * fVideo.v_height));
        if (!fDirectShadowPixels)
            return true;
    }
    const size_t stride = scaled ? scaled->stride : fVideo.v_rowBytes;
    const uint64_t width = scaled ? scaled->size.width : fVideo.v_width;
    const uint64_t height = scaled ? scaled->size.height : fVideo.v_height;
    uint8_t *target = scaled ? scaled->pixels : fScanout;
    if (scaled && staged && fScaledStageBytes < stride * height) {
        const size_t bytes = stride * height;
        auto *fresh = static_cast<uint8_t *>(IOMallocData(bytes));
        if (!fresh)
            return true;
        if (fScaledStage)
            IOFreeData(fScaledStage, fScaledStageBytes);
        fScaledStage = fresh;
        fScaledStageBytes = bytes;
    }
    uint8_t *destination = staged ? (scaled ? fScaledStage : fDirectShadowPixels) : target;
    lap(prepareNs);
    if (baseMap.cached || cursorMap.cached) {   // native-gop-display-copy bit 1: the rows about to be read, from memory
        for (unsigned i = 0; i < plan.count; i++) {
            const Rect &r = plan.rect[i];
            if (haveBase && baseMap.cached)
                invalidateRows(baseRows, r.x, r.right(), r.y, r.bottom());
            const Rect c = gopcompose::intersect(r, onPanel);
            if (haveCursor && cursorMap.cached && !c.empty())
                invalidateRows(cursorRows, int64_t(c.x) - o.x, c.right() - o.x, int64_t(c.y) - o.y, c.bottom() - o.y);
        }
        __asm__ volatile("dsb sy" ::: "memory");
        lap(fInvalidateNs);
        fInvalidates++;
    }
    // Each new frame's statistics, and the thumbnail when one is due: the first new frame, then once every fThumbPeriod s, on a new
    // frame or on the refresh swap_begin_gated asked for. Both come from every kSampleStep-th pixel of every kSampleStep-th row as
    // written to the panel (after conversion and the cursor), so they describe what the panel shows. The sampling time is counted as
    // conversion.
    FrameStats stats = {};
    bool thumb = full && fThumbPeriod && (fThumbNext ? mach_absolute_time() >= fThumbNext : !refresh);
    if (thumb && !fThumbLuma) {
        fThumbLuma = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        fThumbCount = static_cast<uint32_t *>(IOMalloc(kThumbCols * kThumbRows * sizeof(uint32_t)));
        if (!fThumbLuma || !fThumbCount) {
            if (fThumbLuma)
                IOFree(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
            if (fThumbCount)
                IOFree(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
            fThumbLuma = fThumbCount = nullptr;
            fThumbPeriod = 0;
            GOPLOG("no memory for the thumbnail; thumbnails off\n");
            thumb = false;
        }
    }
    if (thumb) {
        bzero(fThumbLuma, kThumbCols * kThumbRows * sizeof(uint32_t));
        bzero(fThumbCount, kThumbCols * kThumbRows * sizeof(uint32_t));
    }
    const bool sample = full && (!refresh || thumb);
    bool aborted = false;
    const size_t workspaceBytes = size_t(width) * 16;
    auto *wideWorkspace = size_t(width) * 8 > fRowBytes ? static_cast<uint8_t *>(IOMalloc(workspaceBytes)) : nullptr;
    if (size_t(width) * 8 > fRowBytes && !wideWorkspace)
        return true;
    const auto schedule = gopcopy::schedule(plan, __atomic_load_n(&gCopyThreads, __ATOMIC_ACQUIRE));
    IOLock *bandLock = schedule.workers > 1 ? IOLockAlloc() : nullptr;
    uint32_t pending = 0;
    const BandWork work{this, schedule, haveBase ? &baseRows : nullptr, haveCursor ? &cursorRows : nullptr,
                        o, onPanel, job, destination, size_t(width) * 4, stride, !staged, bandLock, &pending};
    BandWorker workers[gopcopy::kMaxWorkers] = {};
    for (unsigned i = 0; i < schedule.workers; ++i)
        workers[i] = {.work = &work, .index = i};
    if (scaled && !staged)
        __atomic_store_n(&fScaledPixels, true, __ATOMIC_RELEASE);
    schedule.runWorkers([&](unsigned i) {
        if (!bandLock)
            return false;
        workers[i].workspace = static_cast<uint8_t *>(IOMalloc(workspaceBytes));
        if (!workers[i].workspace)
            return false;
        thread_t thread = nullptr;
        IOLockLock(bandLock);
        ++pending;
        const bool started = kernel_thread_start(copyBandThreadMain, &workers[i], &thread) == KERN_SUCCESS;
        if (!started)
            --pending;
        IOLockUnlock(bandLock);
        if (started) {
            thread_deallocate(thread);
        } else {
            IOFree(workers[i].workspace, workspaceBytes);
            workers[i].workspace = nullptr;
        }
        return started;
    }, [&](unsigned i) {
        workers[i].workspace = wideWorkspace;
        composeBands(workers[i]);
    }, [&] {
        if (bandLock) {
            IOLockLock(bandLock);
            while (pending)
                IOLockSleep(bandLock, &pending, THREAD_UNINT);
            IOLockUnlock(bandLock);
            IOLockFree(bandLock);
        }
    });
    if (wideWorkspace)
        IOFree(wideWorkspace, workspaceBytes);
    for (unsigned i = 0; i < schedule.workers; ++i) {
        const auto &worker = workers[i];
        readNs += worker.readNs;
        convertNs += worker.convertNs;
        writeNs += worker.writeNs;
        aborted |= worker.aborted;
    }
    if (staged && !aborted) {
        // A source can go stale while its bands are being read. Keep the
        // prior shadow untouched until the staged pixels pass both checks.
        if (!gopdirect::publishShadow(plan, target, destination, stride, [&] {
                if (!directSourcesCurrent(job) || !directProducerReady(job))
                    return false;
                if (scaled)
                    __atomic_store_n(&fScaledPixels, true, __ATOMIC_RELEASE);
                return true;
            }))
            return false;
        if (scaled || recovering)
            __asm__ volatile("dsb sy" ::: "memory");
        lap(writeNs);
    }
    if (sample && !aborted) {
        // The workers have now written every row.  Read the completed panel rows so the
        // statistic describes exactly what the framebuffer contains, independent of the
        // row partition and without concurrent writes to fThumbLuma/fThumbCount.
        __asm__ volatile("dsb sy" ::: "memory");
        for (uint64_t y = 0; y < height; y += kSampleStep) {
            const uint32_t *row = reinterpret_cast<const uint32_t *>(target + y * stride);
            sampleRow(row, nullptr, 4, y, width, height, stats, thumb);
        }
    }
    if (plan.damage && !refresh && !aborted && haveBase)   // a frame from its region: what it left out must still be on the panel
        auditDamage(plan, baseRows, baseMap.cached, onPanel);
    if (aborted)   // no statistics, no thumbnail (it is taken again)
        return true;
    if (frameCopied) *frameCopied = haveBase;
    if (complete)
        *complete = true;
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time() - began, &ns);
    if (plan.damage) {   // a frame (or its refresh) from its damage: the damage line's figures
        if (refresh) {
            fDamageRefreshes++;
            return false;
        }
        fDamageCopies++;
        fDamageNs += ns;
        if (ns > fDamageMaxNs)
            fDamageMaxNs = ns;
        fDamagePixels += uint64_t(gopcompose::planArea(plan));
        return false;
    }
    if (!full) {
        fCursorJobs++;
        fCursorNs += ns;
        if (ns > fCursorMaxNs)
            fCursorMaxNs = ns;
        return false;
    }
    fCopies++;
    fCopyNs += ns;
    if (ns > fCopyMaxNs)
        fCopyMaxNs = ns;
    if (fCopyAB && haveBase) {
        const unsigned m = baseMap.cached ? 1 : 0;
        fAbReads[m]++;
        fAbReadNs[m] += readNs - abReadBefore;
        fAbCopyNs[m] += ns;
    }
    const uint32_t format = haveBase ? baseRows.format : 0;
    if (first && haveBase)
        GOPLOG("first copy %llux%llu format %#x into the framebuffer in %llu us\n", width, height, format, ns / 1000);
    if (thumb) {
        logThumbnail(stats, width, height, format, refresh);
        uint64_t period;
        nanoseconds_to_absolutetime(static_cast<uint64_t>(fThumbPeriod) * 1000000000ULL, &period);
        fThumbNext = mach_absolute_time() + period;
        fThumbRequested = false;
        if (fThumbLimit && ++fThumbsTaken >= fThumbLimit) {
            fThumbPeriod = 0;
            GOPLOG("%u thumbnails taken, no more this boot (native-gop-display-thumbs)\n", fThumbsTaken);
        }
    }
    if (refresh)
        return false;
    const uint64_t samples = stats.samples ? stats.samples : 1;
    fLastLitPerMille = stats.lit * 1000 / samples;
    fLastMean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
    fLastCenter = stats.centre;
    if (!fFirstLitLogged && stats.samples && fLastLitPerMille >= 500) {   // the login window (or a desktop) reached the panel
        fFirstLitLogged = true;
        uint64_t nowNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        const uint64_t nowMs = nowNs / 1000000ull;
        GOPLOG("first lit frame: frame %llu, %llu.%llu%% non-black, mean #%06llx, at %llu ms (%llu ms after the first frame)\n", fFrames,
              fLastLitPerMille / 10, fLastLitPerMille % 10, fLastMean, nowMs,
              fFirstFrameMs && nowMs >= fFirstFrameMs ? nowMs - fFirstFrameMs : 0);
    }
    if (haveBase && format != gopcompose::kFormatBGRA && (fFrames <= 8 || fFrames % 50 == 0))
        GOPLOG("frame %llu: %llu of %llu sampled pixels non-black, %llu nonzero in the source, centre #%06x\n", fFrames,
              stats.lit, stats.samples, stats.raw, stats.centre);
    return false;
}

// After a frame composed from its damage (the copy thread, its surface still prepared): kAuditPoints panel pixels outside the plan's
// rectangles and the cursor's old and new ones (GopCompose.h auditPoints) must show what the new frame has there, since its dirty
// region said nothing changed there. Each point's base pixel is read and converted as compose() does and compared with the boot
// framebuffer (one uncached load each way: some 20 us for the lot; copy mode bit 1 invalidates the pixel's line first). A difference
// sets fAuditFailedNow (runJob turns damage off).
void NativeGopDisplay::auditDamage(const gopcompose::Plan &plan, const gopcompose::RowSource &base, bool cached, const Rect &cursorNow)
{
    Rect exclude[5];
    unsigned excluded = 0;
    for (unsigned i = 0; i < plan.count && i < 3; i++)
        exclude[excluded++] = plan.rect[i];
    exclude[excluded++] = fPanel.cursor;   // not committed yet: where the cursor was drawn before this job
    exclude[excluded++] = cursorNow;
    const gopcompose::AuditPoints points = gopcompose::auditPoints(fAuditState, uint32_t(fVideo.v_width), uint32_t(fVideo.v_height),
                                                                  exclude, excluded);
    unsigned bad = 0;
    for (unsigned i = 0; i < points.count; i++) {
        const int32_t x = points.x[i], y = points.y[i];
        if (cached && uint32_t(x) < base.width && uint32_t(y) < base.height)   // copy mode bit 1: this pixel from memory, as the rows were
            invalidateForRead(base.bytes + uint64_t(y) * base.rowBytes + uint64_t(x) * gopcompose::bytesPerPixel(base.format),
                              gopcompose::bytesPerPixel(base.format));
        const uint32_t count = gopcompose::readBaseSpan(fLine, fRow, y, x, x + 1, &base);
        gopcompose::convertBaseSpan(fLine, fRow, x, x + 1, count, &base, *fTables);
        const uint32_t wanted = fLine[x];
        const uint32_t shown = reinterpret_cast<const volatile uint32_t *>(fScanout + uint64_t(y) * fVideo.v_rowBytes)[x];
        if (shown != wanted && !bad++) {
            fAuditX = x;
            fAuditY = y;
            fAuditShown = shown;
            fAuditWanted = wanted;
        }
    }
    fAuditSamples += points.count;
    fAuditMismatches += bad;
    if (bad) {
        fAuditFailedNow = true;
        fAuditBad = bad;
        fAuditCount = points.count;
    }
}

// One sampled row (every kSampleStep-th pixel of LINE, 0xAARRGGBB as written to the panel) into STATS, and into the thumbnail's cells.
// SOURCE, when given, is the row before conversion (PIXELBYTES a pixel), for the count of nonzero source pixels; else LINE's own.
void NativeGopDisplay::sampleRow(const uint32_t *line, const uint8_t *source, unsigned pixelBytes, uint64_t y, uint64_t width,
                                 uint64_t height, FrameStats &stats, bool thumb)
{
    const uint64_t centreY = height / 2 / kSampleStep * kSampleStep, centreX = width / 2 / kSampleStep * kSampleStep;
    const uint64_t cellRow = y * kThumbRows / height;
    for (uint64_t x = 0; x < width; x += kSampleStep) {
        const uint32_t pixel = line[x];
        const uint32_t red = pixel >> 16 & 255, green = pixel >> 8 & 255, blue = pixel & 255;
        stats.samples++;
        stats.red += red;
        stats.green += green;
        stats.blue += blue;
        const uint32_t brightest = red > green ? (red > blue ? red : blue) : (green > blue ? green : blue);
        stats.lit += brightest > 8;   // "non-black": any channel above 8 of 255
        if (source)
            stats.raw += pixelBytes == 8 ? *reinterpret_cast<const uint64_t *>(source + x * 8) != 0
                                         : *reinterpret_cast<const uint32_t *>(source + x * 4) != 0;
        else
            stats.raw += (pixel & 0xffffff) != 0;
        if (y == centreY && x == centreX)
            stats.centre = pixel & 0xffffff;
        if (thumb) {
            const uint64_t cell = cellRow * kThumbCols + x * kThumbCols / width;
            fThumbLuma[cell] += (54 * red + 183 * green + 19 * blue) >> 8;   // Rec. 709 luma weights, sum 256
            fThumbCount[cell]++;
        }
    }
}

// The thumbnail: a header with what the frame is, then kThumbRows lines of kThumbCols characters, each cell's mean luma (0..255) as
// one of " .:-=+*#%@" (dark to bright), as composed: the cursor is in it (since 2026-11-12).
void NativeGopDisplay::logThumbnail(const FrameStats &stats, uint64_t width, uint64_t height, uint32_t format, bool refresh)
{
    static const char kRamp[] = " .:-=+*#%@";
    const uint64_t samples = stats.samples ? stats.samples : 1, perMille = stats.lit * 1000 / samples;
    const uint64_t mean = (stats.red / samples) << 16 | (stats.green / samples) << 8 | stats.blue / samples;
    const char code[5] = {static_cast<char>(format >> 24), static_cast<char>(format >> 16), static_cast<char>(format >> 8),
                          static_cast<char>(format), 0};
    GOPLOG("thumb frame %llu%s: %llux%llu '%s', %llu.%llu%% non-black, mean #%06llx, centre #%06x, %ux%u cells of "
          "%llux%llu px, ramp \" .:-=+*#%%@\"\n", fFrames, refresh ? " (screen unchanged)" : "", width, height, code, perMille / 10,
          perMille % 10, mean, stats.centre, kThumbCols, kThumbRows, width / kThumbCols, height / kThumbRows);
    char text[kThumbCols + 1];
    for (unsigned row = 0; row < kThumbRows; row++) {
        for (unsigned column = 0; column < kThumbCols; column++) {
            const unsigned cell = row * kThumbCols + column;
            const uint32_t luma = fThumbCount[cell] ? fThumbLuma[cell] / fThumbCount[cell] : 0;
            text[column] = kRamp[luma * 10 / 256];
        }
        text[kThumbCols] = 0;
        GOPLOG("thumb %02u |%s|\n", row, text);
    }
}

static bool appendNumber(OSDictionary *dictionary, const char *key, uint64_t value, unsigned bits = 32)
{
    OSNumber *number = OSNumber::withNumber(value, bits);
    bool done = number && dictionary->setObject(key, number);
    OSSafeReleaseNULL(number);
    return done;
}

static bool appendString(OSDictionary *dictionary, const char *key, const char *value)
{
    OSString *string = OSString::withCString(value);
    bool done = string && dictionary->setObject(key, string);
    OSSafeReleaseNULL(string);
    return done;
}

static bool appendDictionary(OSDictionary *dictionary, const char *key, OSDictionary *value)
{
    bool done = value && dictionary->setObject(key, value);
    OSSafeReleaseNULL(value);
    return done;
}

static OSDictionary *point(uint32_t x, uint32_t y)
{
    OSDictionary *dictionary = OSDictionary::withCapacity(3);
    if (dictionary && !(appendNumber(dictionary, "X", x) && appendNumber(dictionary, "Y", y)))
        OSSafeReleaseNULL(dictionary);
    return dictionary;
}

// IOAVTiming describes the full uncompressed raster. DpuModes.h describes each compressed DSI link.
static bool appendTiming(OSArray *timings, OSArray *colors, uint32_t id, uint32_t width, uint32_t height, unsigned hz,
                         const pianodpu::Mode *mode, const pianodp::DpExternalTiming *dp = nullptr)
{
    const uint32_t hsync = mode ? pianodpu::kHsync : 32, hbp = mode ? pianodpu::kHbp : 80, hfp = mode ? mode->hfp : 48;
    const uint32_t vsync = mode ? pianodpu::kVsync : 6, vbp = mode ? pianodpu::kVbp : 14, vfp = mode ? mode->vfp : 3;
    const uint32_t htotal = width + hsync + hbp + hfp, vtotal = height + vsync + vbp + vfp;
    uint8_t data[80] = {};
    at<uint32_t>(data, 4) = htotal;
    at<uint32_t>(data, 8) = width;
    at<uint32_t>(data, 12) = hsync;
    at<uint32_t>(data, 16) = hbp;
    at<uint32_t>(data, 20) = hfp;
    at<uint32_t>(data, 28) = 1;
    at<uint32_t>(data, 36) = vtotal;
    at<uint32_t>(data, 40) = height;
    at<uint32_t>(data, 44) = vsync;
    at<uint32_t>(data, 48) = vbp;
    at<uint32_t>(data, 52) = vfp;
    at<uint32_t>(data, 56) = hz << 16;
    at<uint32_t>(data, 68) = htotal * vtotal * hz;
    if (dp) {
        at<uint32_t>(data, 4) = dp->horizontal.total;
        at<uint32_t>(data, 12) = dp->horizontal.syncWidth;
        at<uint32_t>(data, 16) = dp->horizontal.backPorch;
        at<uint32_t>(data, 20) = dp->horizontal.frontPorch;
        at<uint32_t>(data, 36) = dp->vertical.total;
        at<uint32_t>(data, 44) = dp->vertical.syncWidth;
        at<uint32_t>(data, 48) = dp->vertical.backPorch;
        at<uint32_t>(data, 52) = dp->vertical.frontPorch;
        at<uint32_t>(data, 56) = dp->refresh16_16;
        at<uint32_t>(data, 68) = dp->pixelHz;
    }
    OSObject *timing = ioavTimingWithData(data, 2, 4);
    if (!timing)
        return false;
    at<uint64_t>(timing, kElementID) = id;
    at<uint32_t>(timing, kElementScore) = gopmodes::kTimingID;
    ioavTimingSetColorElements(timing, colors);
    const bool ok = timings->setObject(timing);
    timing->release();
    return ok;
}

IOReturn NativeGopDisplay::setPianoDpuMode(unsigned hz, unsigned &verifiedHz, pianodpu::modes::ModeCall *call)
{
    IOService *dpu = dpuService(true);
    if (!dpu)
        return kIOReturnNotReady;
    void *rate = reinterpret_cast<void *>(uintptr_t(hz));
    if (fDpuModeSymbol)
        return dpu->callPlatformFunction(fDpuModeSymbol, false, rate, &verifiedHz, call, nullptr);
    return dpu->callPlatformFunction("PianoDpuMode", false, rate, &verifiedHz, call, nullptr);
}

static uint64_t refreshAbsoluteTime(uint64_t ns)
{
    uint64_t ticks = 0;
    nanoseconds_to_absolutetime(ns, &ticks);
    return ticks;
}

bool NativeGopDisplay::prepareRefreshPair()
{
    static const char *const keys[goprefresh::kWords] = {
        "displayMinRefreshInterval", "displayMinRefreshIntervalMachTime",
        "displayMaxRefreshInterval", "displayMaxRefreshIntervalMachTime",
        "displayRefreshStep", "displayRefreshStepMachTime",
    };
    if (hardwarePair()) {
        fDpuModeSymbol = OSSymbol::withCString("PianoDpuMode");
        fDpuQuarantineSymbol = OSSymbol::withCString(pianodpu::modes::kModeQuarantine);
        if (!fDpuModeSymbol || !fDpuQuarantineSymbol)
            return false;
    }
    fModeIDKey = OSSymbol::withCString("DPTimingModeId");
    fModeRefreshKey = OSSymbol::withCString("IOMFBDisplayRefresh");
    if (!fModeIDKey || !fModeRefreshKey)
        return false;

    for (unsigned i = 0; i < gopmodes::count(true); ++i) {
        const auto timing = gopmodes::kPair[i];
        fModeIDs[i] = OSNumber::withNumber(timing.id, 32);
        fModeRefresh[i] = OSDictionary::withCapacity(goprefresh::kWords);
        uint64_t words[goprefresh::kWords];
        if (!fModeIDs[i] || !fModeRefresh[i] ||
            !goprefresh::fixedAttributes(timing.hz, refreshAbsoluteTime, words) || !words[goprefresh::kMinAbs])
            return false;
        for (unsigned j = 0; j < goprefresh::kWords; ++j)
            if (!appendNumber(fModeRefresh[i], keys[j], words[j], 64))
                return false;
        fModeRefresh[i]->setOptions(OSCollection::kImmutable, OSCollection::kImmutable);
    }
    return setProperty(fModeRefreshKey, fModeRefresh[0]);
}

// All timings share one 8-bit SDR sRGB color element.
bool NativeGopDisplay::createDisplayAttributes()
{
    if (fDpuModeHz) {
        using namespace pianodpu::modes;
        IOReturn status = kIOReturnUnsupported;
        unsigned verifiedHz = 0;
        ModeCall call;
        if (fVideo.v_width == pianodpu::kPanelWidth && fVideo.v_height == pianodpu::kPanelHeight) {
            // The survey and flip ladder run on separate threads. Verify scanout before the family registers us.
            for (unsigned attempt = 0; attempt < 80; ++attempt) {
                status = setPianoDpuMode(fDpuModeHz, verifiedHz, fPairRequested && !fBuiltin ? &call : nullptr);
                if (status != kIOReturnNotReady)
                    break;
                IOSleep(50);
            }
        }
        if (status == kIOReturnOffline) {
            GOPLOG("M3: scanout recovery could not be verified\n");
            return false;
        }
        if ((status == kIOReturnSuccess || status == kIOReturnAborted) && modeByHz(verifiedHz)) {
            const bool fallback = status == kIOReturnAborted || verifiedHz != fDpuModeHz;
            countInitial(fallback ? gInitialMode.fallback : gInitialMode.verified);
            fRefreshHz = fDpuModeHz = verifiedHz;
            fRefreshContract = true;
            fDynamicRefresh = gopmodes::readyPair(fPairRequested, status == kIOReturnSuccess && (fBuiltin || call.dynamicReady), verifiedHz);
            if (fallback) GOPLOG("M3 initial mode decision=fallback active timing %u Hz\n", verifiedHz);
        } else {
            // No transaction owns the panel. The PE framebuffer still scans out.
            // Publish its physical pixels with the fixed 60 Hz software presentation contract.
            countInitial(gInitialMode.firmware);
            GOPLOG("M3 initial %u Hz decision=firmware fallback=60 Hz status=%#x\n", fDpuModeHz, status);
            fRefreshHz = kBootModeHz;
            fDpuModeHz = 0;
            fFirmwareMode = true;
            fRefreshContract = fDynamicRefresh = false;
            fFlipMode = fDirectEnabled = fScalerEnabled = false;
        }
        if (fRefreshHz != kInheritedModeHz) fFrameInfoMode = gopframeinfo::kOff;
    }
    if (fPairRequested && !fDynamicRefresh)
        GOPLOG("M3 dynamic refresh preflight refused, keeping the fixed profile\n");
    // native-gop-display-120: IOMFBDisplayRefresh first (start_hardware runs before the family registers us; WindowServer reads it once,
    // in AppleDisplay::update_display_limits), so a refusal can still fall back to the old 60 Hz contract before any timing is published.
    if (fDynamicRefresh) {
        if (!prepareRefreshPair()) {
            GOPLOG("M3 dynamic refresh property preflight failed\n");
            return false;
        }
    } else if (fRefreshContract) {
        uint64_t words[goprefresh::kWords] = {};
        get_timing_attributes_gated(reinterpret_cast<IOMFB::RefreshTimingAttributes *>(words), false);
        const bool published = iomfbSetDisplayRefreshProperties(this);
        GOPLOG("refresh contract: %u Hz: timing element %u<<16, IOMFBDisplayRefresh %s (min = max interval %#llx 32.32 s = %llu ns, %llu "
               "mach ticks; step 0), VBL tick on absolute deadlines\n", fRefreshHz, fRefreshHz, published ? "published" : "NOT published",
               static_cast<unsigned long long>(words[goprefresh::kMinFixed]),
               static_cast<unsigned long long>(goprefresh::periodNs(fRefreshHz)), static_cast<unsigned long long>(words[goprefresh::kMinAbs]));
        if (!published) {   // never a half-told rate: the old contract whole (60 Hz timing, the family's slot, the relative tick)
            if (fDpuModeHz)
                return false;
            fRefreshContract = false;
            fRefreshHz = 60;
            GOPLOG("refresh contract refused: back to 60 Hz\n");
        }
    }
    uint32_t width = static_cast<uint32_t>(fVideo.v_width), height = static_cast<uint32_t>(fVideo.v_height);
    bool done = false;
    OSDictionary *attributes = OSDictionary::withCapacity(16), *product = OSDictionary::withCapacity(8);
    OSDictionary *chromaticity = OSDictionary::withCapacity(3), *whitePoint = point(20493, 21561);
    OSDictionary *transport = OSDictionary::withCapacity(2), *sourceLimits = OSDictionary::withCapacity(5);
    OSDictionary *scalingLimits = OSDictionary::withCapacity(2), *numLayers = OSDictionary::withCapacity(1);
    OSArray *colors = OSArray::withCapacity(1), *timings = OSArray::withCapacity(gopmodes::count(fDynamicRefresh));
    OSArray *timingColors = OSArray::withCapacity(1);
    OSObject *color = ioavColorWithCapabilities(2, 8, 0, 0, 0, 16, false, nullptr, nullptr, nullptr, nullptr);
    do {
        if (!attributes || !product || !chromaticity || !whitePoint || !transport || !sourceLimits || !scalingLimits || !numLayers || !colors ||
            !timings || !timingColors || !color)
            break;
        at<uint64_t>(color, kElementID) = kColorID;
        at<uint32_t>(color, kElementScore) = kColorID;
        if (!colors->setObject(color) || !timingColors->setObject(color))
            break;
        for (unsigned i = 0; i < gopmodes::count(fDynamicRefresh); ++i) {
            const auto timing = gopmodes::timing(fDynamicRefresh, fRefreshHz, i);
            const auto *mode = fDpuModeHz ? pianodpu::modes::modeByHz(timing.hz) : nullptr;
            const auto *dp = fPhysical ? (fDpMode.generation ? &fDpMode.mode : &pianodp::kTest1080p60) : nullptr;
            const uint32_t id = dp ? pianodp::kFirstExternalTimingId : timing.id;
            if (!appendTiming(timings, timingColors, id, width, height, timing.hz, mode, dp))
                break;
        }
        if (timings->getCount() != gopmodes::count(fDynamicRefresh))
            break;
        // The serial number is the size: WindowServer keeps the chosen mode per display identity. LegacyManufacturerID is the EDID
        // vendor code of the three letters ("XMI": 24 << 10 | 13 << 5 | 9 = 0x61a9), what a panel's EDID gives IOMFB and what
        // CGDisplayVendorNumber returns (0 without it).
        if (fPhysical) {
            const auto &sink = fDpMode.sink;
            const char manufacturer[] = {char('@' + ((sink.manufacturer >> 10) & 31)),
                                         char('@' + ((sink.manufacturer >> 5) & 31)),
                                         char('@' + (sink.manufacturer & 31)), 0};
            if (fDpMode.generation &&
                !(appendString(product, "ManufacturerID", manufacturer) &&
                  appendNumber(product, "LegacyManufacturerID", sink.manufacturer) &&
                  appendNumber(product, "ProductID", sink.product) && appendNumber(product, "SerialNumber", sink.serial) &&
                  appendString(product, "ProductName", *sink.name.text ? sink.name.text : manufacturer) &&
                  appendNumber(product, "WeekOfManufacture", sink.week) && appendNumber(product, "YearOfManufacture", sink.year)))
                break;
        } else if (!(appendString(product, "ManufacturerID", "XMI") && appendNumber(product, "LegacyManufacturerID", 0x61a9) &&
                     appendNumber(product, "ProductID", fExternal ? pianodp::kFakeProductId : 0x8750) &&
                     appendNumber(product, "SerialNumber", width << 16 | height) &&
                     appendString(product, "ProductName", fExternal ? pianodp::kFakeProductName : "Xiaomi Pad 8 Pro") &&
                     appendNumber(product, "WeekOfManufacture", 1) && appendNumber(product, "YearOfManufacture", 2025))) {
            break;
        }
        if (!(appendDictionary(chromaticity, "Red", point(41943, 21627)) && appendDictionary(chromaticity, "Green", point(19661, 39322)) &&
              appendDictionary(chromaticity, "Blue", point(9830, 3932))))
            break;
        if (!appendNumber(whitePoint, "Gamma", 144179))   // 2.2
            break;
        if (!(attributes->setObject("SupportsPQEOTF", kOSBooleanFalse) && attributes->setObject("ProductAttributes", product) &&
              attributes->setObject("Chromaticity", chromaticity) && attributes->setObject("DefaultColorSpaceIsSRGB", kOSBooleanFalse) &&
              attributes->setObject("DefaultWhitePoint", whitePoint) && attributes->setObject("SupportsStandby", kOSBooleanTrue) &&
              appendNumber(attributes, "ContinuousFrequencySupport", 3) &&
              appendNumber(attributes, "MaxHorizontalImageSize", (fWidthMM + 5) / 10) &&
              appendNumber(attributes, "MaxVerticalImageSize", (fHeightMM + 5) / 10) &&
              appendNumber(attributes, "NativeFormatHorizontalPixels", width) && appendNumber(attributes, "NativeFormatVerticalPixels", height) &&
              appendNumber(attributes, "PreciseAspectRatio", (static_cast<uint64_t>(width) << 16) / height)))
            break;
        if (!(appendString(transport, "Upstream", "Other") && appendString(transport, "Downstream", "Other")))
            break;
        if (!(appendNumber(sourceLimits, "MaxSrcBufferWidth", 16384) && appendNumber(sourceLimits, "MaxSrcBufferHeight", 16384) &&
              appendNumber(sourceLimits, "MaxSrcRectWidth", 8192) && appendNumber(sourceLimits, "MaxSrcRectTotal", 0) &&
              appendNumber(sourceLimits, "IOMFBMaxCompressedSizeInBytes", 0)))
            break;
        if (!(appendNumber(scalingLimits, "RGBLayer_MinScaleFraction", 4) && appendNumber(scalingLimits, "RGBLayer_MaxScale", 4)))
            break;
        // QuartzCore 27.3 reads MaxNumLayers only as "> 1" (supports detaching); without it the cursor never gets its own swap
        // layer and WindowServer redraws the desktop for every pointer move (REA r5 row 23). The built-in flip path with the
        // DMA4 cursor publishes 2 (the slots are mapped back to desktop/cursor roles, GopLayerRoles.h); every other display
        // keeps one composed plane. start_hardware runs before the family registers us; failing this contract must fail start.
        fMaxLayers = NATIVE_GOP_IOMFB_ABI == 2 && !fExternal && fFlipMode && fCursorMode && cursorPlaneEnabled() ? 2 : 1;
        if (!appendNumber(numLayers, "MaxNumLayers", fMaxLayers, 32) || !setProperty("IOMFBNumLayers", numLayers))
            break;
        // QuartzCore 27.3 update_display_limits reads these exact booleans: YUVSupport controls capability bit 3 and the two
        // UnSupported keys control bits 4/5 inverted; detachable_layer_impl rejects a format whose capability is absent. Our
        // compositor and DPU cursor path present RGB only, so keep 420v/packed video in CA's single composed base instead of
        // accepting a detached swap we would silently drop. This is required with MaxNumLayers=2, not a claim of YUV support.
        if (!setProperty("IOMFBYUVSupportKey", false) || !setProperty("IOMFBYUV420UnSupported", true) ||
            !setProperty("IOMFBYUVPackedUnSupported", true))
            break;
        if (fPhysical) {
            const auto &sink = fDpMode.sink;
            char uuid[37];
            snprintf(uuid, sizeof(uuid), "4E474F50-4450-%04X-%04X-%012llX", unsigned(sink.manufacturer),
                     unsigned(sink.product), static_cast<unsigned long long>(sink.serial));
            if (!setProperty("IOMFBUUID", uuid))
                break;
        } else {
            setProperty("IOMFBUUID", fExternal ? pianodp::kFakeUuid : "4E474F50-4449-5350-0000-000000008750");
        }
        // External, display index 0: the attributes macOS 27's WindowServer accepted on the VM-era display (UPSTREAM). D6's display:
        // external too, "primary" as piano-dp-fake-primary says (default 0, the panel's value; what WindowServer makes of it is D6's
        // question). native-gop-display-builtin=1: the panel built-in instead (fBuiltin).
        const bool presentationPublished = setProperty("external", !fBuiltin);
        if (fDynamicRefresh && !presentationPublished)
            break;
        setProperty("primary", fExternal ? static_cast<unsigned long long>(fFake.primary) : 0ULL, 32);
        done = setProperty("DisplayAttributes", attributes) && setProperty("Transport", transport) &&
            setProperty("ColorElements", colors) && setProperty("TimingElements", timings) &&
            setProperty("IOMFBMaxSrcPixels", sourceLimits) && setProperty("IOMFBScalingLimits", scalingLimits);
    } while (false);
    OSSafeReleaseNULL(attributes);
    OSSafeReleaseNULL(product);
    OSSafeReleaseNULL(chromaticity);
    OSSafeReleaseNULL(whitePoint);
    OSSafeReleaseNULL(transport);
    OSSafeReleaseNULL(sourceLimits);
    OSSafeReleaseNULL(scalingLimits);
    OSSafeReleaseNULL(numLayers);
    OSSafeReleaseNULL(colors);
    OSSafeReleaseNULL(timings);
    OSSafeReleaseNULL(timingColors);
    OSSafeReleaseNULL(color);
    if (!done || publishInitialMode() != kIOReturnSuccess) {
        GOPLOG("createDisplayAttributes failed (%s)\n", done ? "set_digital_out_mode" : "an element or a property");
        return false;
    }
    GOPLOG("layer policy: IOMFBNumLayers MaxNumLayers=%u (32-bit); %s; gpuoom-plane1\n", fMaxLayers,
           fMaxLayers > 1 ? "desktop layer 0, cursor layer 1 (slots role-mapped)" : "single composed plane");
    return true;
}

// The layer limit again (start_hardware lost the flip path after createDisplayAttributes): still before registration.
bool NativeGopDisplay::publishLayerLimit(unsigned count)
{
    OSDictionary *numLayers = OSDictionary::withCapacity(1);
    const bool done = numLayers && appendNumber(numLayers, "MaxNumLayers", count, 32) && setProperty("IOMFBNumLayers", numLayers);
    OSSafeReleaseNULL(numLayers);
    if (!done) {
        GOPLOG("layer policy: could not publish MaxNumLayers=%u\n", count);
        return false;
    }
    fMaxLayers = uint8_t(count);
    GOPLOG("layer policy: IOMFBNumLayers MaxNumLayers=%u (32-bit); single composed plane (no flip path)\n", count);
    return true;
}

// IOMobileFramebufferLegacy::get_timing_attributes_gated (27.3 slot 423): the refresh interval range. The family's own (kept with the
// contract off) fills 1/60 s whatever the mode and returns 1, which its callers (setDisplayRefreshProperties, dropDummySwaps_gated)
// test as true. Our version fills the active presentation period as both minimum and maximum and returns the same 1.
IOReturn NativeGopDisplay::get_timing_attributes_gated(IOMFB::RefreshTimingAttributes *attributes, bool fixed) const
{
    if (fPhysical) {
        auto *words = reinterpret_cast<uint64_t *>(attributes);
        if (!words)
            return 0;
        const uint32_t refresh = fDpMode.generation ? fDpMode.mode.refresh16_16 : 60u << 16;
        words[goprefresh::kMinFixed] = words[goprefresh::kMaxFixed] = (1ull << 48) / refresh;
        words[goprefresh::kMinAbs] = words[goprefresh::kMaxAbs] = refreshAbsoluteTime((1000000000ull << 16) / refresh);
        words[goprefresh::kStepFixed] = words[goprefresh::kStepAbs] = 0;
        return 1;
    }
    if (!fRefreshContract)
        return IOMobileFramebufferLegacy::get_timing_attributes_gated(attributes, fixed);
    if (presentationState() == gopmodes::Presentation::quarantined)
        return 0;
    uint64_t *words = reinterpret_cast<uint64_t *>(attributes);
    const uint32_t hz = __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED);
    if (!words || !goprefresh::fixedAttributes(hz, refreshAbsoluteTime, words))
        return 0;
    if (++fTimingAttributeCalls <= 3)
        GOPLOG("get_timing_attributes_gated(fixed %d): %u Hz, min = max %#llx\n", fixed, hz,
               static_cast<unsigned long long>(words[goprefresh::kMinFixed]));
    return 1;
}

IOReturn NativeGopDisplay::publishInitialMode()
{
    at<uint32_t>(this, kDisplayWidth) = static_cast<uint32_t>(fVideo.v_width);
    at<uint32_t>(this, kDisplayHeight) = static_cast<uint32_t>(fVideo.v_height);
    setProperty("DisplayWidth", fVideo.v_width, 32);
    setProperty("DisplayHeight", fVideo.v_height, 32);
    const bool modePublished = fDynamicRefresh ? setProperty(fModeIDKey, fModeIDs[0]) :
        setProperty("DPTimingModeId", fPhysical ? pianodp::kFirstExternalTimingId : kTimingID, 32);
    if (!modePublished && (fDpuModeHz || fPhysical))
        return kIOReturnNoResources;
    if (fDpuNightShift)
        nightShiftCall("PianoDpuNightShiftModeSet");
    return kIOReturnSuccess;
}

// Selector 0x17 calls the provider directly. Use the family's work loop so
// submissions, completions, power, stop and timer callbacks share the commit.
IOReturn NativeGopDisplay::set_digital_out_mode(unsigned int colorID, unsigned int timingID)
{
    if (fPhysical) {
        return colorID == kColorID && timingID == pianodp::kFirstExternalTimingId ?
            kIOReturnSuccess : kIOReturnBadArgument;
    }
    const auto selection = gopmodes::select(fDynamicRefresh, 0, colorID, timingID);
    if (selection.action == gopmodes::Action::badColor)
        return kIOReturnBadArgument;
    if (selection.action == gopmodes::Action::badTiming)
        return fDpuModeHz ? kIOReturnUnsupported : kIOReturnBadArgument;
    if (!fDynamicRefresh)
        return publishInitialMode();
    if (!fModeGate || !presentationOnline())
        return kIOReturnOffline;
    IOReturn selected = kIOReturnOffline;
    const IOReturn entered = fModeGate->runAction([](OSObject *owner, void *index, void *reply, void *, void *) {
        auto *display = static_cast<NativeGopDisplay *>(owner);
        *static_cast<IOReturn *>(reply) = gopmodes::serialize(display->fModeActive, display->fModeClosing, IOReturn(kIOReturnOffline),
            [display] { display->fModeGate->commandSleep(&display->fModeActive, THREAD_UNINT); },
            [display] { display->fModeGate->commandWakeup(&display->fModeActive, false); },
            [display, index] { return display->setDynamicMode(unsigned(uintptr_t(index))); });
        return IOReturn(kIOReturnSuccess);
    }, reinterpret_cast<void *>(uintptr_t(selection.index)), &selected);
    return entered == kIOReturnSuccess ? selected : kIOReturnOffline;
}

IOReturn NativeGopDisplay::setDynamicMode(unsigned index)
{
    if (fBuiltin) {
        // The published IDs only change pacing. The family gate also covers
        // saved selections before panel wake and mode changes with a swap in flight.
        if (fModeClosing || isInactive() || !presentationOnline())
            return kIOReturnOffline;
        if (gopmodes::kPair[index].hz != fRefreshHz)
            commitDynamicMode(index);
        return kIOReturnSuccess;
    }

    uint64_t deadline;
    clock_interval_to_deadline(pianodpu::modes::kModeWaitMs, kMillisecondScale, &deadline);
    while (!fModeClosing && !isInactive() && presentationOnline()) {
        // Before the first power notification, the verified boot scanout is
        // ready for saved-mode selection. Later, wait out any real power edge.
        IOLockLock(fCopyLock);
        const bool ready = fPanelPower.canPresent() && (!fPowerPublished || fPowerPublishedOn);
        IOLockUnlock(fCopyLock);
        if (ready)
            break;
        if (fModeGate->commandSleep(&fPanelPower, deadline, THREAD_UNINT) == THREAD_TIMED_OUT) {
            return fModeClosing || isInactive() || !presentationOnline() ? kIOReturnOffline : kIOReturnNotReady;
        }
    }
    if (fModeClosing || isInactive() || !presentationOnline())
        return kIOReturnOffline;

    // Drain the worker without asking it to run a family completion. Keep it
    // parked from the first timing store until the result has been published.
    if (!pausePresentation(true)) {
        disconnectMode(gopmodes::Presentation::quarantined);
        return kIOReturnOffline;
    }
    const unsigned previousHz = __atomic_load_n(&fRefreshHz, __ATOMIC_RELAXED);
    const IOReturn result = gopmodes::switchMode(index, previousHz, IOReturn(kIOReturnSuccess), IOReturn(kIOReturnAborted),
        IOReturn(kIOReturnOffline), IOReturn(kIOReturnNotReady), [this, previousHz](unsigned hz, unsigned &verified) {
            pianodpu::modes::ModeCall call{.runtime = true, .previousHz = previousHz};
            return setPianoDpuMode(hz, verified, &call);
        }, [this](unsigned selected) { commitDynamicMode(selected); },
        [this](gopmodes::Presentation state) { disconnectMode(state); });
    if (result == kIOReturnSuccess || result == kIOReturnNotReady)
        resumePresentation();
    return result;
}

void NativeGopDisplay::closeModes()
{
    if (!fModeGateAttached)
        return;
    fModeClosing = true;
    fModeGate->commandWakeup(&fModeActive, false);
    fModeGate->commandWakeup(&fPanelPower, false);
}

void NativeGopDisplay::disconnectMode(gopmodes::Presentation state)
{
    __atomic_store_n(&fPresentation, uint8_t(state), __ATOMIC_RELEASE);
    fVBLDue = 0;
    fVBL->cancelTimeout();
    if (state == gopmodes::Presentation::quarantined) {
        if (IOService *dpu = dpuService(true)) {
            const IOReturn status = dpu->callPlatformFunction(fDpuQuarantineSymbol, false, nullptr, nullptr, nullptr, nullptr);
            if (status != kIOReturnSuccess)
                GOPLOG("M3: PianoDpu quarantine was not acknowledged (%#x)\n", status);
        }
        removeProperty(fModeIDKey);
        removeProperty(fModeRefreshKey);
    }
    publishDisplayPower(false);
    if (fBacklightCallout)
        backlightCallout(false);
    // The external caller can rediscover topology after this notification.
    // The failed request still returns its true status and stays disconnected.
    hotPlug_notify(0);
    GOPLOG("M3: disconnected after %s\n", state == gopmodes::Presentation::quarantined ? "unverified scanout" : "verified rollback");
}

void NativeGopDisplay::commitDynamicMode(unsigned index)
{
    // Both keys were installed before registration. OSDictionary replaces
    // existing values without growing its table. The registry lock covers
    // both replacements and the work-loop gate covers the timer and slot 423.
    const unsigned hz = gopmodes::kPair[index].hz;
    runPropertyAction([](OSObject *owner, void *value, void *, void *, void *) {
        auto *display = static_cast<NativeGopDisplay *>(owner);
        const unsigned selected = unsigned(uintptr_t(value));
        auto *properties = display->getPropertyTable();
        properties->setObject(display->fModeIDKey, display->fModeIDs[selected]);
        properties->setObject(display->fModeRefreshKey, display->fModeRefresh[selected]);
        __atomic_store_n(&display->fRefreshHz, gopmodes::kPair[selected].hz, __ATOMIC_RELAXED);
        return IOReturn(kIOReturnSuccess);
    }, this, reinterpret_cast<void *>(uintptr_t(index)));
    if (fBuiltin) {
        fPresentationPace = {};
        if (softwarePaced() && fVblankArmed)
            vblankArm(false);
    }
    fVBL->cancelTimeout();
    fVBLDue = gopmodes::modeDeadline(fVBLDue, mach_absolute_time(), refreshAbsoluteTime(goprefresh::periodNs(hz)));
    if (fVBLDue)
        fVBL->wakeAtTime(fVBLDue);
}

// AppleParavirtDisplay: dots per inch from the physical width (IOMobileFramebufferLegacy's reads "dot-pitch" of the AppleARMIODevice,
// which this provider is not), in integer arithmetic.
IOReturn NativeGopDisplay::get_dot_pitch(unsigned int *pitch)
{
    *pitch = fPhysical ? __atomic_load_n(&fDpPitch, __ATOMIC_RELAXED) :
        static_cast<unsigned int>((fVideo.v_width * 2546 + fWidthMM * 50) / (fWidthMM * 100));
    return kIOReturnSuccess;
}

// AppleParavirtDisplay's hooks with nothing to do on a CPU-copied scanout: the swap and its layers need no mapping, there is no
// gamma or color hardware (the family's defaults are unsupported, AppleParavirtDisplay accepts them).
IOReturn NativeGopDisplay::verify_swap(IOMFBSwapIORequest *)   // AppleParavirtDisplay returns 1 (IOMobileFramebufferLegacy: 0)
{
    if (!fSubmitted++)
        GOPLOG("first swap submitted\n");
    return 1;
}
IOReturn NativeGopDisplay::swap_layer_map(IOMFBSwapIORequest *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_map(IOMFB::AP::DisplayedData *, unsigned int, IOSurface *) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::surface_layer_unmap(IOMFB::AP::DisplayedData *, unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::set_display_device(unsigned int) {return kIOReturnSuccess;}
IOReturn NativeGopDisplay::get_gamma_table(IOMFBGammaTable *) {return kIOReturnUnsupported;}

// piano-dpu-pcc: the gamma table's first 16 words logged when it changes (its layout is what B1d-0 is for) and the table handed to
// PianoDpu; with piano-dpu-pcc=2 PianoDpu reads 771 words (3 x 257, the 0xc0c-byte layout DpuPcc.h assumes) and fits a diagonal.
// Without the argument this is the stub it was (success, nothing done).
IOReturn NativeGopDisplay::set_gamma_table(IOMFBGammaTable *table)
{
    if (!fDpuPcc || !table)
        return kIOReturnSuccess;
    const uint32_t *w = reinterpret_cast<const uint32_t *>(table);
    const unsigned words = fDpuPcc >= 2 ? kGammaWords : 16;
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < words; i++)
        hash = (hash ^ w[i]) * 16777619u;
    fGammaCalls++;
    if (fGammaChanges && hash == fGammaHash)
        return kIOReturnSuccess;
    fGammaHash = hash;
    if (++fGammaChanges <= 8 || fGammaChanges % 100 == 0)
        GOPLOG("set_gamma_table #%u (call %u): %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x %08x%s\n",
              fGammaChanges, fGammaCalls, w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7], w[8], w[9], w[10], w[11], w[12], w[13], w[14],
              w[15], fDpuPcc >= 2 ? " (771 words handed over)" : "");
    IOService *dpu = dpuService(true);
    if (dpu)
        dpu->callPlatformFunction("PianoDpuGammaTable", false, const_cast<uint32_t *>(w), reinterpret_cast<void *>(uintptr_t(fDpuPcc >= 2 ? kGammaWords : 0)),
                                  nullptr, nullptr);
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::set_color_remap_mode(DisplayColorRemapMode mode)
{
    fColorRemapMode = mode;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::get_color_remap_mode(DisplayColorRemapMode *mode) const
{
    *mode = fColorRemapMode;
    return kIOReturnSuccess;
}
// piano-dpu-pcc: each new matrix of a function logged as its nine 64-bit words (taken to be S31.32, DpuPcc.h; B1d-0 checks that) and
// handed to PianoDpu's PCC; the same matrix again (it may come with every swap) is only counted. Without the argument this is the
// stub it was.
IOReturn NativeGopDisplay::swap_set_color_matrix(IOMFBColorFixedMatrix *matrix, IOMFBColorMatrixFunction function, unsigned int arg)
{
    if (!fDpuPcc || !matrix)
        return kIOReturnSuccess;
    uint64_t raw[9];
    memcpy(raw, matrix, sizeof(raw));
    const uint32_t f = static_cast<uint32_t>(function), slot = f % kColorFunctions;
    fColorCalls++;
    if ((fColorSeen >> slot & 1) && fColorFunction[slot] == f && !memcmp(fColorLast[slot], raw, sizeof(raw)))
        return kIOReturnSuccess;
    fColorSeen |= 1u << slot;
    fColorFunction[slot] = f;
    memcpy(fColorLast[slot], raw, sizeof(raw));
    if (++fColorChanges <= 16 || fColorChanges % 100 == 0)
        GOPLOG("swap_set_color_matrix #%u (call %u): function %u arg %#x: %016llx %016llx %016llx | %016llx %016llx %016llx | "
              "%016llx %016llx %016llx\n", fColorChanges, fColorCalls, f, arg, raw[0], raw[1], raw[2], raw[3], raw[4], raw[5], raw[6], raw[7],
              raw[8]);
    IOService *dpu = dpuService(true);
    if (dpu)
        dpu->callPlatformFunction("PianoDpuColorMatrix", false, raw, reinterpret_cast<void *>(uintptr_t(f)), reinterpret_cast<void *>(uintptr_t(arg)),
                                  nullptr);
    return kIOReturnSuccess;
}

// ColorSync's ICC block transport (GopColorBlock.h; the REA of 2026-12-02): until now every call inherited the Legacy stub
// (0xE00002C7, kIOReturnUnsupported) and a System Settings profile never reached the panel. With piano-dpu-pcc the two known
// blocks are decoded and handed to the PCC callouts the family already has: 0x33's matrix to PianoDpuColorMatrix (in its own
// function slot, so a swap-path slot is never overwritten and Night Shift's location-9 set_matrix path stays untouched - and
// fDpuNightShift forces fDpuPcc 0, so the two cannot both feed the PCC), 0x34's TRC curve to PianoDpuGammaTable as the
// 771-word table set_gamma_table hands over (only piano-dpu-pcc=2 fits it; a real tone curve is refused there - the DPU's
// gamma block is not built). Off, malformed lengths or scalars, an undecodable payload and an unknown block command answer
// as the stub did (Unsupported) or kIOReturnBadArgument, with no out-of-bounds access: the lengths are exact.
IOReturn NativeGopDisplay::set_block(task *, unsigned int first, unsigned int second, unsigned long long const *,
                                     unsigned int scalarCount, unsigned char const *payload, unsigned long payloadLen)
{
    const gopblock::Gate g = gopblock::gate(fDpuPcc, first, second, scalarCount, payloadLen, payload != nullptr);
    if (g.badArgument)
        return kIOReturnBadArgument;
    if (!g.ok)
        return kIOReturnUnsupported;   // piano-dpu-pcc=0, or a block command the framework does not send
    if (g.slot == 0) {
        const gopblock::MatrixDecode m = gopblock::decodeMatrix(payload, unsigned(payloadLen));
        if (!m.ok) {
            GOPLOG("set_block %#x: refused: %s\n", g.id, m.why);
            return kIOReturnBadArgument;
        }
        uint32_t hash = 2166136261u;
        for (unsigned i = 0; i < gopblock::kMatrixPayloadLen; ++i)
            hash = (hash ^ payload[i]) * 16777619u;
        IOLockLock(fCopyLock);
        if (!fBlocks)
            fBlocks = static_cast<BlockState *>(IOMalloc(sizeof(BlockState)));
        if (!fBlocks) {
            IOLockUnlock(fCopyLock);
            return kIOReturnUnsupported;   // no memory to remember the block: the stub's answer
        }
        BlockState &b = *fBlocks;
        ++b.calls;
        const bool changed = !b.set[0] || hash != b.hash[0];
        const uint32_t calls = b.calls;
        uint8_t raw[gopblock::kMatrixPayloadLen];
        memcpy(raw, payload, sizeof(raw));
        if (changed) {
            b.hash[0] = hash;
            memcpy(b.raw[0], raw, sizeof(raw));
            b.set[0] = true;
            ++b.changes[0];
        }
        const uint32_t changes = b.changes[0];
        IOLockUnlock(fCopyLock);
        IOService *dpu = dpuService(true);
        if (!dpu)
            return kIOReturnNotReady;
        const IOReturn result = dpu->callPlatformFunction("PianoDpuColorMatrix", false, const_cast<uint64_t *>(m.words),
                                                          reinterpret_cast<void *>(uintptr_t(gopblock::kMatrixSlot)), nullptr, nullptr);
        if (changed && (changes <= 8 || changes % 100 == 0))
            GOPLOG("set_block %#x #%u (call %u): %u scalars, 4x4 s15.16 -> 3x3 S31.32 %016llx %016llx %016llx | %016llx %016llx %016llx | "
                   "%016llx %016llx %016llx (%lld %lld %lld | %lld %lld %lld | %lld %lld %lld thousandths), column 4 words non-zero %u; "
                   "PianoDpuColorMatrix slot %u -> %#x\n", g.id, changes, calls, gopblock::kMatrixScalars, m.words[0], m.words[1], m.words[2],
                   m.words[3], m.words[4], m.words[5], m.words[6], m.words[7], m.words[8], gopcolor::s3132ToMilli(m.words[0]),
                   gopcolor::s3132ToMilli(m.words[1]), gopcolor::s3132ToMilli(m.words[2]), gopcolor::s3132ToMilli(m.words[3]),
                   gopcolor::s3132ToMilli(m.words[4]), gopcolor::s3132ToMilli(m.words[5]), gopcolor::s3132ToMilli(m.words[6]),
                   gopcolor::s3132ToMilli(m.words[7]), gopcolor::s3132ToMilli(m.words[8]), m.offsets, gopblock::kMatrixSlot, result);
        return result;
    }
    const gopblock::CurveDecode c = gopblock::decodeCurve(payload, unsigned(payloadLen));
    if (!c.ok) {
        GOPLOG("set_block %#x: refused: %s\n", g.id, c.why);
        return kIOReturnBadArgument;
    }
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < gopblock::kCurvePayloadLen; ++i)
        hash = (hash ^ payload[i]) * 16777619u;
    IOLockLock(fCopyLock);
    if (!fBlocks)
        fBlocks = static_cast<BlockState *>(IOMalloc(sizeof(BlockState)));
    if (!fBlocks) {
        IOLockUnlock(fCopyLock);
        return kIOReturnUnsupported;   // no memory to remember the block: the stub's answer
    }
    BlockState &b = *fBlocks;
    ++b.calls;
    const bool changed = !b.set[1] || hash != b.hash[1];
    const uint32_t calls = b.calls;
    if (changed) {
        b.hash[1] = hash;
        memcpy(b.raw[1], payload, gopblock::kCurvePayloadLen);
        b.set[1] = true;
        ++b.changes[1];
    }
    const uint32_t changes = b.changes[1];
    IOLockUnlock(fCopyLock);
    IOService *dpu = dpuService(true);
    if (!dpu)
        return kIOReturnNotReady;
    // Exactly set_gamma_table's hand-over: 771 words only when piano-dpu-pcc=2 fits them (PianoDpuGammaTable refuses a
    // curve that is not three scaled-copy ramps, and logs-only answers Unsupported at piano-dpu-pcc=1).
    const unsigned words = fDpuPcc >= 2 ? gopblock::kGammaWords : 0;
    const IOReturn result = dpu->callPlatformFunction("PianoDpuGammaTable", false, const_cast<uint32_t *>(c.gamma),
                                                      reinterpret_cast<void *>(uintptr_t(words)), nullptr, nullptr);
    if (changed && (changes <= 8 || changes % 100 == 0))
        GOPLOG("set_block %#x #%u (call %u): %u scalars, sub-type %u, 163 s15.16 samples -> %u gamma words%s; "
               "PianoDpuGammaTable -> %#x\n", g.id, changes, calls, gopblock::kCurveScalars, c.type, words,
               c.clamped ? " (negatives clamped)" : "", result);
    return result;
}

// The readback of the last accepted block (get_block, slot 333) and its size (get_block_size, slot 339): the same gate, the
// sizes are the transport's fixed ones. Nothing accepted yet answers Unsupported, exactly what the inherited stub answered.
IOReturn NativeGopDisplay::get_block(task *, unsigned int first, unsigned int second, unsigned long long const *,
                                     unsigned int scalarCount, unsigned char *payload, unsigned long payloadLen) const
{
    const gopblock::Gate g = gopblock::gate(fDpuPcc, first, second, scalarCount, payloadLen, payload != nullptr);
    if (g.badArgument)
        return kIOReturnBadArgument;
    if (!g.ok)
        return kIOReturnUnsupported;
    IOLockLock(fCopyLock);
    const bool set = fBlocks && fBlocks->set[g.slot];
    if (set)
        memcpy(payload, fBlocks->raw[g.slot], g.size);
    IOLockUnlock(fCopyLock);
    return set ? kIOReturnSuccess : kIOReturnUnsupported;
}
IOReturn NativeGopDisplay::get_block_size(task *, unsigned int id, unsigned int *size)
{
    const gopblock::Gate g = gopblock::gate(fDpuPcc, id, id, 0, 0, size != nullptr, false);
    if (g.badArgument)
        return kIOReturnBadArgument;
    if (!g.ok)
        return kIOReturnUnsupported;
    *size = g.size;
    return kIOReturnSuccess;
}

IOReturn NativeGopDisplay::nightShiftCall(const char *name, void *value)
{
    IOService *dpu = dpuService(true);
    return dpu ? dpu->callPlatformFunction(name, false, value, nullptr, nullptr, nullptr) : kIOReturnNotReady;
}

// Each callback is forwarded when M4 is enabled. Deduplication here rate-limits the observer only.
IOReturn NativeGopDisplay::set_matrix(unsigned int location, unsigned long long const (*matrix)[3][3])
{
    if (!fColorLog)
        return kIOReturnUnsupported;
    if (!matrix)
        return fDpuNightShift ? kIOReturnBadArgument : kIOReturnUnsupported;
    uint64_t m[9];
    for (unsigned r = 0; r < 3; ++r)
        for (unsigned c = 0; c < 3; ++c)
            m[3 * r + c] = (*matrix)[r][c];
    const uint32_t hash = gopcolor::matrixHash(location, m);
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fMatrixCalls;
    const bool changed = !fMatrixChanges || hash != fMatrixHash;
    if (changed) {
        fMatrixHash = hash;
        ++fMatrixChanges;
    }
    const uint32_t changes = fMatrixChanges;
    IOLockUnlock(fCopyLock);
    const IOReturn result = fDpuNightShift && location == gopcolor::kNightShiftLocation
        ? nightShiftCall("PianoDpuNightShiftMatrix", m) : kIOReturnUnsupported;
    if (changed && gopcolor::logged(changes)) {
        long long k[9];
        for (unsigned i = 0; i < 9; ++i)
            k[i] = static_cast<long long>(gopcolor::s3132ToMilli(m[i]));
        GOPLOG("set_matrix #%u (call %u): location %u, %s [%lld %lld %lld | %lld %lld %lld | %lld %lld %lld] (thousandths, [out][in]); "
               "raw %016llx %016llx %016llx | %016llx %016llx %016llx | %016llx %016llx %016llx; result %#x\n",
               changes, calls, location, gopcolor::shapeName(gopcolor::shape(m)), k[0], k[1], k[2], k[3], k[4], k[5], k[6],
               k[7], k[8], m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7], m[8], result);
    }
    return result;
}
IOReturn NativeGopDisplay::setBrightnessCorrection(unsigned int value)
{
    if (!fColorLog)
        return kIOReturnUnsupported;
    IOLockLock(fCopyLock);
    const uint32_t calls = ++fCorrectionCalls;
    const bool changed = !fCorrectionChanges || value != fCorrectionLast;
    if (changed) {
        fCorrectionLast = value;
        ++fCorrectionChanges;
    }
    const uint32_t changes = fCorrectionChanges, matrixCalls = fMatrixCalls;
    IOLockUnlock(fCopyLock);
    const IOReturn result = fDpuNightShift ? nightShiftCall("PianoDpuNightShiftCorrection", reinterpret_cast<void *>(uintptr_t(value)))
                                           : kIOReturnUnsupported;
    if (changed && gopcolor::logged(changes))
        GOPLOG("setBrightnessCorrection #%u (call %u): %#x (%u thousandths, 16.16), matrix calls %u; result %#x\n", changes,
               calls, value, gopcolor::u1616ToMilli(value), matrixCalls, result);
    return result;
}

// The slots IOMobileFramebufferLegacy leaves pure, as AppleParavirtDisplay implements them.
IOReturn NativeGopDisplay::set_notify_tag_mask_gated(IOMFB_NotificationType type, IOMFBNotifyRequest *request, unsigned int mask)
{
    if (type != 3)
        return kIOReturnBadArgument;
    if (fFrameInfoMode) {
        ++fFrameInfoStats.masks;
        if (!gopframeinfo::validMask(mask, fRelbufInfo)) {
            ++fFrameInfoStats.badMasks;
            return kIOReturnBadArgument;
        }
        if (fFrameInfoStats.masks <= 3)
            GOPLOG("frame info: type 3 mask %#x selected\n", mask);
    }
    at<uint32_t>(request, kNotifyMask) = mask;
    return kIOReturnSuccess;
}
IOReturn NativeGopDisplay::supported_frame_info(unsigned int index, unsigned int *count, char (*name)[64], unsigned int *flags)
{
    if (!fFrameInfoMode)
        return kIOReturnUnsupported;
    __atomic_fetch_add(&fFrameInfoStats.queries, uint64_t(1), __ATOMIC_RELAXED);   // selector 74 can run outside the gate
    return gopframeinfo::enumerate(index, count, name ? *name : nullptr, flags, fRelbufInfo) ? kIOReturnSuccess : kIOReturnBadArgument;
}
#if NATIVE_GOP_IOMFB_ABI == 2
bool NativeGopDisplay::finfo_support_io_shared_queue()
{
    // This driver builds OSAsyncReference64 packets. Have the family initialize that transport for the opt-in schema.
    return !fRelbufInfo && IOMobileFramebufferLegacy::finfo_support_io_shared_queue();
}
#endif
IOReturn NativeGopDisplay::factory_portal(void *, task *) {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::executeFactoryConfigurations_gated() {return kIOReturnUnsupported;}
IOReturn NativeGopDisplay::set_frame_info_notification_state_gated(IOMFBNotifyRequest *request, bool enable)
{
    if (fFrameInfoMode && request) {
        at<uint64_t>(request, kNotifyLastTime) = 0;
        if (fRelbufInfo && !enable)
            at<uint32_t>(request, kNotifyMask) = 0;
    }
    return kIOReturnSuccess;
}

// The family calls notify_swap_done_gated synchronously for this swap. Keep its release-buffer context inside that call.
void NativeGopDisplay::completeDisplaySwap_gated(IOMFBSwapIORequest *swap)
{
    if (fRelbufInfo)
        fRelbufInfoSwap = swap;
    swap_complete_gated();
    if (fRelbufInfo) {
        fRelbufInfoSwap = nullptr;
        fFrameInfoPending.absoluteLatch = 0;
    }
}

// Swap info goes to clients via do_swap_info_notify_gated unless notifications are held.
void NativeGopDisplay::flushSwapInfo_gated()
{
    const unsigned flushed = fSwapInfo.flush([this](SwapInfo *info) { iomfbSwapInfoDispatch(this, info); });
    if (flushed && !fExternal) {
        __atomic_add_fetch(&gSwapInfoStats.flushed, flushed, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gSwapInfoStats.dispatched, flushed, __ATOMIC_RELAXED);
    }
}

IOReturn NativeGopDisplay::notify_swap_done_gated(unsigned int swapID, ::SwapInfoBlob *, unsigned int *, unsigned int)
{
    if (!presentationOnline())
        return kIOReturnOffline;
    IOMFBSwapIORequest *swap = at<IOMFBSwapIORequest *>(this, kCurrentSwap);
    uint64_t absoluteLatch = 0;
    const uint64_t presented = fFrameInfoMode ? fFrameInfoPending.take(swapID, fRelbufInfo ? &absoluteLatch : nullptr) : 0;
    if (fRelbufInfo && !swap)
        return kIOReturnUnsupported;
    if (at<uint32_t>(swap, kSwapDropReasons))
        return kIOReturnUnsupported;
#if NATIVE_GOP_IOMFB_ABI == 2
    if (fRelbufInfo && swap == fRelbufInfoSwap && swapID && at<uint32_t>(swap, kSwapID) == swapID) {
        fRelbufInfoSwap = nullptr;
        // QuartzCore may wait for this callback. Use the latch if PianoDpu observed one, or the
        // release time for a copy or reshow. The type-3 presentation timestamp is independent.
        const uint64_t releaseTime = absoluteLatch ? absoluteLatch : mach_absolute_time();
        (void)iomfbRelbufInfoDispatch(this, swapID, releaseTime, releaseTime);
    }
#endif
    if (fFrameInfoMode) {
        if (!presented) {   // not flipped (copied, re-shown, undrawn): no time is made up, the consumer keeps its last reference
            ++fFrameInfoStats.unstamped;
            return kIOReturnNotReady;
        }
        if (!fFrameInfoStats.stamped++)
            GOPLOG("frame info: first swap reported with its latch (swap %u)\n", swapID);
    }
    SwapInfo *info = fSwapInfo.next();
    if (fFrameInfoMode)
        *info = {swapID, {presented, 0, fRelbufInfo ? at<uint64_t>(swap, kSwapInfoA) : 0, 0, 0}};
    else
        *info = {swapID, {at<uint64_t>(this, kSwapInfoTime), 0, at<uint64_t>(swap, kSwapInfoA), at<uint32_t>(swap, kSwapInfoB), 0}};
    if (gopswapinfo::held<NATIVE_GOP_IOMFB_ABI>(this)) {
        const bool dropped = fSwapInfo.hold();
        if (!fExternal) {
            __atomic_add_fetch(&gSwapInfoStats.held, 1, __ATOMIC_RELAXED);
            if (dropped)
                __atomic_add_fetch(&gSwapInfoStats.dropped, 1, __ATOMIC_RELAXED);
        }
        return kIOReturnSuccess;
    }
    flushSwapInfo_gated();
    iomfbSwapInfoDispatch(this, info);
    if (!fExternal)
        __atomic_add_fetch(&gSwapInfoStats.dispatched, 1, __ATOMIC_RELAXED);
    return kIOReturnSuccess;
}

// AppleParavirtDisplay::do_swap_info_notify_gated: the request's async result is the mask, the swap ID and the words it asks for.
IOReturn NativeGopDisplay::do_swap_info_notify_gated(IOMFBNotifyRequest *request, const SwapInfoBlob *blob)
{
    if (!presentationOnline())
        return kIOReturnOffline;
    const SwapInfo *info = reinterpret_cast<const SwapInfo *>(blob);
    uint32_t mask = at<uint32_t>(request, kNotifyMask);
    if (fFrameInfoMode) {
        const auto packet = gopframeinfo::pack(mask, info->swapID, info->words[0], at<uint64_t>(request, kNotifyLastTime),
                                              fRelbufInfo, info->words[2]);
        if (!packet.count) {
            if (mask & gopframeinfo::tags(fRelbufInfo))
                ++fFrameInfoStats.notAdvancing;
            return kIOReturnSuccess;
        }
        at<uint64_t>(request, kNotifyLastTime) = info->words[0];
        io_user_reference_t args[2 + 2 * gopframeinfo::kExtendedCount];
        for (unsigned i = 0; i < packet.count; ++i)
            args[i] = packet.args[i];
        const IOReturn result = userClientSendAsyncResult(&at<io_user_reference_t>(request, kNotifyAsyncReference), kIOReturnSuccess,
                                                          args, packet.count, kIOUserNotifyOptionCanDrop);
        ++fFrameInfoStats.packets;
        if (result != kIOReturnSuccess)
            ++fFrameInfoStats.sendErrors;
        return result;
    }
    io_user_reference_t args[12] = {mask, info->swapID};
    unsigned count = 2;
    for (unsigned word = 0; word < 5; word++) {
        if (!(mask >> word & 1))
            continue;
        uint64_t value = word == 1 ? info->words[0] - at<uint64_t>(request, kNotifyLastTime) : info->words[word];
        unsigned need = mask >> 31 ? 2 : 1;
        if (count + need > 12) {
            IOLog("IOMFB Packer put: ran out of space\n");
            continue;
        }
        if (need == 2) {
            args[count++] = static_cast<uint32_t>(value);
            args[count++] = value >> 32;
        } else {
            args[count++] = value;
        }
    }
    at<uint64_t>(request, kNotifyLastTime) = info->words[0];
    return userClientSendAsyncResult(&at<io_user_reference_t>(request, kNotifyAsyncReference), kIOReturnSuccess, args, count,
                                     kIOUserNotifyOptionCanDrop);
}
IOReturn NativeGopDisplay::notify_crc_ready_gated(unsigned int) {return kIOReturnSuccess;}
bool NativeGopDisplay::are_timings_enabled() const {return false;}

// UniXNU-piano (2026-11-11): the display's nub, here so the native collection needs no other display kext. IOMobileFramebuffer.framework
// counts the DisplayPortCount of the AppleParavirtGPU services (it matches the class name) when an /arm-io node is compatible
// "paravirtualizedgraphics,gpu" (make-piano-adt.py's /arm-io/gop-display). One display port, as the VM-era nub (UPSTREAM); two with
// D6's arguments.
class AppleParavirtGPU : public IOService {
    OSDeclareDefaultStructors(AppleParavirtGPU)
    bool fDpHead = false;
    IOService *fDpDpu = nullptr;
public:
    using IOService::callPlatformFunction;
    bool start(IOService *provider) override;
    void free() override;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
};

OSDefineMetaClassAndStructors(AppleParavirtGPU, IOService)

bool AppleParavirtGPU::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;
    // D6 (piano-dp-fake, DpFake.h): a second display port for NativeGopDisplay's second instance, so WindowServer waits for both.
    const bool fake = fakeFromBootArgs().armed;
    fDpHead = physicalDpFromBootArgs();
    setProperty("DisplayPortCount", fake || fDpHead ? 2ULL : 1ULL, 32);
    registerService();
    IOLog("NativeGopDisplay: AppleParavirtGPU nub on %s, %s\n", provider->getName(),
          fake ? "2 display ports (piano-dp-fake: the second is D6's RAM-backed test display)" :
          fDpHead ? "2 display ports (USB-C DisplayPort)" : "1 display port");
    return true;
}

void AppleParavirtGPU::free()
{
    OSSafeReleaseNULL(fDpDpu);
    IOService::free();
}

// The physical IOMFB polls on its own work loop while both ports are registered.
IOReturn AppleParavirtGPU::callPlatformFunction(const OSSymbol *name, bool wait, void *p1, void *p2, void *p3, void *p4)
{
    using namespace pianodpd;
    if (!fDpHead || !name || !name->isEqualTo(kHeadFunction))
        return IOService::callPlatformFunction(name, wait, p1, p2, p3, p4);

    auto *request = static_cast<Request *>(p1);
    if (!request || !valid(*request) || request->action != pianodpd::Action::query)
        return kIOReturnBadArgument;
    request->head = {};
    request->result = Result::offline;
    auto *dpu = __atomic_load_n(&fDpDpu, __ATOMIC_ACQUIRE);
    if (!dpu) {
        OSDictionary *matching = IOService::serviceMatching(kPianoDpuServiceClass);
        if (matching) {
            auto *found = IOService::copyMatchingService(matching);
            matching->release();
            if (found) {
                if (__atomic_compare_exchange_n(&fDpDpu, &dpu, found, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    dpu = found;
                else
                    found->release();
            }
        }
    }
    if (!dpu)
        return kIOReturnSuccess;
    const IOReturn status = dpu->callPlatformFunction(kScanoutFunction, false, request, nullptr, nullptr, nullptr);
    if (status == kIOReturnUnsupported)
        return kIOReturnSuccess;
    if (status == kIOReturnSuccess && !gopdp::publishable(request->head)) {
        request->head = {};
        request->result = Result::offline;
    }
    return status;
}
