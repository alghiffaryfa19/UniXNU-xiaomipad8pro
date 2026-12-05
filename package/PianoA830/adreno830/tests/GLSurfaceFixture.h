// SPDX-License-Identifier: MIT
// IOKit boundary for running the production surface client alongside the live host Metal core.
#pragma once
#include <cstdarg>
#include <map>

struct OSObject {};
class OSDictionary {};
class IOService { public: int children = 0; };
struct IOExternalMethodDispatch {};
struct IOExternalMethodArguments {
    const uint64_t *scalarInput{};
    unsigned scalarInputCount{};
    const void *structureInput{};
    unsigned structureInputSize{};
    const void *structureInputDescriptor{};
    unsigned scalarOutputCount{}, structureOutputSize{};
    const void *structureOutputDescriptor{}, *structureVariableOutputData{};
    unsigned asyncWakePort{};
};
static const char *surfaceCaller = "glwin2";
static std::map<std::string, unsigned> surfaceLogs;
extern "C" void proc_selfname(char *name, int n) { std::snprintf(name, n, "%s", surfaceCaller); }
static void surfaceLog(const char *fmt, ...) __attribute__((format(printf,1,2)));
static void surfaceLog(const char *fmt, ...)
{
    char line[160];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    ++surfaceLogs[line];
}
#define IOLog surfaceLog
#define OSDeclareDefaultStructors(name) friend struct SurfaceInspector;
#define APPLE_KEXT_OVERRIDE override
static constexpr bool kOSBooleanTrue = true;
static constexpr unsigned kIOUserClientDefaultLockingKey = 1, kIOUserClientDefaultLockingSingleThreadExternalMethodKey = 2;
class IOUserClient {
    IOService *provider_{};
    bool inactive_{}, dead_{};
public:
    enum Failure { None, Init, Property1, Property2, Attach, Start };
    static inline Failure failure{};
    static inline unsigned live{}, stops{};
    IOUserClient() { ++live; }
    virtual ~IOUserClient() { CHECK(!provider_); --live; }
    bool initWithTask(task_t, void *, unsigned type, OSDictionary *) { return type == 0x20 && failure != Init; }
    bool setProperty(unsigned key, bool value) { return value && failure != int(key + 1); }
    bool attach(IOService *p)
    {
        if (failure == Attach) return false;
        provider_ = p;
        ++p->children;
        return true;
    }
    bool start(IOService *p) { CHECK(p == provider_); return failure != Start; }
    void detach(IOService *p) { CHECK(p == provider_); --p->children; provider_ = nullptr; }
    bool isInactive() const { return inactive_; }
    void terminate() { inactive_ = true; ++stops; detach(provider_); }
    void release() { delete this; }
    // XNU dispatches task death to clientClose once. stop/detach complete synchronously in this double.
    IOReturn clientDied() { if (dead_) return kIOReturnNotReady; dead_ = true; return clientClose(); }
    virtual IOReturn clientClose() = 0;
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) = 0;
    virtual IOReturn clientMemoryForType(unsigned, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }
};
uint32_t nativeAdrenoSurfaceEnabled = 1;
#include "../NativeAdrenoSurfaceClient.h"

struct SurfaceInspector {
    static void checkScalarID(IOUserClient *uc)
    {
        auto *surface = static_cast<PianoGLSurfaceClient *>(uc);
        CHECK(surface->id_.sid == 0xf1234567u && surface->id_.mode == 0x4005);
    }
    static void checkUpdated(IOUserClient *uc)
    {
        auto *surface = static_cast<PianoGLSurfaceClient *>(uc);
        CHECK(surface->id_.sid == 257 && surface->id_.mode == 0x4002);
        CHECK(surface->shape_.x == -2 && surface->shape_.y == 3 && !surface->shape_.w && !surface->shape_.h);
    }
};

static void testGLSurface()
{
    using Surface = PianoGLSurfaceClient;
    IOService gpu;
    auto open = [&](IOUserClient **out) { return Surface::open(&gpu, &gpu, nullptr, nullptr, out); };
    for (unsigned enabled : {0u, 1u}) {
        nativeAdrenoSurfaceEnabled = enabled;
        CHECK(Surface::handles(0x20) == bool(enabled));
        for (unsigned other : {0u, 1u, 0x21u, 0x4147u, 0x41470001u, 0x10020u, UINT32_MAX}) CHECK(!Surface::handles(other));
    }

    for (auto fail : {IOUserClient::Init, IOUserClient::Property1, IOUserClient::Property2, IOUserClient::Attach, IOUserClient::Start}) {
        IOUserClient *uc = nullptr;
        IOUserClient::failure = fail;
        CHECK(open(&uc) == kIOReturnNoResources && !uc && !gpu.children && !IOUserClient::live);
    }
    IOUserClient::failure = IOUserClient::None;
    IOUserClient *uc = nullptr;
    CHECK(open(&uc) == kIOReturnSuccess);
    auto method = [&](unsigned sel, IOExternalMethodArguments *args) { return uc->externalMethod(sel, args, nullptr, nullptr, nullptr); };
    uint32_t id[2] = {257, 0x4002};
    struct { uint32_t planes; int16_t x, y, w, h; } bounds = {0, -2, 3, 1600, 1200};
    static_assert(sizeof(bounds) == 12);
    uint64_t scalars[] = {2, 0};
    IOExternalMethodArguments a;
    unsigned invalid = 0;
    auto bad = [&](unsigned sel, IOExternalMethodArguments *args) { CHECK(method(sel, args) == kIOReturnBadArgument); ++invalid; };
    for (unsigned sel : {7u, 9u}) {
        auto size = sel == 7 ? sizeof(id) : sizeof(bounds);
        a = {};
        if (sel == 9) { a.scalarInput = scalars; a.scalarInputCount = 2; }
        a.structureInputSize = unsigned(size);
        bad(sel, nullptr);
        bad(sel, &a);
        // The records may be unaligned. Invalid lengths include a value much larger than this buffer.
        unsigned char bytes[16]{};
        std::memcpy(bytes + 1, sel == 7 ? static_cast<void *>(id) : static_cast<void *>(&bounds), size);
        a.structureInput = bytes + 1;
        for (unsigned n = 0; n <= 16; ++n) {
            if (n == size) continue;
            a.structureInputSize = n;
            bad(sel, &a);
        }
        a.structureInputSize = UINT32_MAX;
        bad(sel, &a);
        a.structureInputSize = unsigned(size);
        a.structureInputDescriptor = bytes; bad(sel, &a); a.structureInputDescriptor = nullptr;
        a.structureOutputDescriptor = bytes; bad(sel, &a); a.structureOutputDescriptor = nullptr;
        a.structureVariableOutputData = bytes; bad(sel, &a); a.structureVariableOutputData = nullptr;
        a.scalarOutputCount = 1; bad(sel, &a); a.scalarOutputCount = 0;
        a.structureOutputSize = 1; bad(sel, &a); a.structureOutputSize = 0;
        a.asyncWakePort = 1; bad(sel, &a); a.asyncWakePort = 0;
        unsigned count = a.scalarInputCount;
        for (unsigned n : {0u, 1u, 2u, 3u, UINT32_MAX}) {
            if (n != count) { a.scalarInputCount = n; bad(sel, &a); }
        }
        a.scalarInputCount = count;
        CHECK(method(sel, &a) == kIOReturnSuccess);
    }
    CHECK(surfaceLogs["PianoA830 GL surface: SetIDMode sid=257 mode=0x4002\n"] == 1);
    CHECK(surfaceLogs["PianoA830 GL surface: SetShape sid=257 bounds=-2,3,1600,1200\n"] == 1);
    a.structureInput = &bounds;
    a.scalarInput = nullptr; bad(9, &a); a.scalarInput = scalars;
    scalars[0] |= 1ull << 32; bad(9, &a); scalars[0] = 2;
    scalars[1] = 1; bad(9, &a); scalars[1] = 0;
    bounds.planes = 1; bad(9, &a); bounds.planes = 0;
    bounds.w = -1; bad(9, &a); bounds.w = 0;
    bounds.h = -1; bad(9, &a); bounds.h = 0;
    a = {}; a.structureInput = id; a.structureInputSize = sizeof(id);
    id[0] = 123; id[1] = 2; bad(7, &a);
    a = {}; a.structureInput = &bounds; a.structureInputSize = sizeof(bounds);
    a.scalarInput = scalars; a.scalarInputCount = 2;
    CHECK(method(9, &a) == kIOReturnSuccess);
    SurfaceInspector::checkUpdated(uc);
    CHECK(!surfaceLogs.count("PianoA830 GL surface: SetShape sid=257 bounds=-2,3,0,0\n"));
    // 27.3 uses scalar selector 7. MIG can supply a non-null address for an empty in-band array.
    uint64_t scalarID[2] = {0xf1234567u, 0x4005};
    a = {}; a.scalarInput = scalarID; a.scalarInputCount = 2;
    CHECK(method(7, &a) == kIOReturnSuccess);
    a.structureInput = id;
    CHECK(method(7, &a) == kIOReturnSuccess);
    for (unsigned size : {1u, 7u, 8u, 9u, 16u, UINT32_MAX}) { a.structureInputSize = size; bad(7, &a); }
    a.structureInputSize = 0;
    a.scalarInput = nullptr; bad(7, &a); a.scalarInput = scalarID;
    for (unsigned n : {0u, 1u, 3u, UINT32_MAX}) { a.scalarInputCount = n; bad(7, &a); }
    a.scalarInputCount = 2;
    scalarID[0] |= 1ull << 32; bad(7, &a); scalarID[0] = 0xf1234567u;
    scalarID[1] |= 1ull << 32; bad(7, &a); scalarID[1] = 3; bad(7, &a);
    SurfaceInspector::checkScalarID(uc);
    a = {}; a.scalarInput = scalars; a.scalarInputCount = 2;
    a.structureInput = &bounds; a.structureInputSize = sizeof(bounds);
    for (unsigned n : {0u, 1u, 2u, 3u, 4u, 5u, 6u, 8u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 255u, 256u, 32768u, UINT32_MAX}) {
        surfaceCaller = "SkyLightCaller";
        CHECK(method(n, nullptr) == kIOReturnUnsupported);
        surfaceCaller = "differentTask";
        CHECK(method(n, &a) == kIOReturnUnsupported);
        auto suffix = std::to_string(n) + " task=";
        CHECK(surfaceLogs["PianoA830 GL surface: unsupported selector=" + suffix + "SkyLightCaller\n"] == 1);
        CHECK(!surfaceLogs.count("PianoA830 GL surface: unsupported selector=" + suffix + "differentTask\n"));
    }
    CHECK(uc->clientClose() == kIOReturnSuccess);
    CHECK(method(9, &a) == kIOReturnNotReady);
    uc->release();
    unsigned before = IOUserClient::stops;
    for (unsigned i = 0; i < 1000; ++i) {
        CHECK(open(&uc) == kIOReturnSuccess && gpu.children == 1);
        nativeAdrenoSurfaceEnabled = 0;
        CHECK(!Surface::handles(0x20) && method(9, &a) == kIOReturnSuccess);
        CHECK(uc->clientMemoryForType(0, nullptr, nullptr) == kIOReturnUnsupported);
        CHECK(uc->clientClose() == kIOReturnSuccess);
        CHECK(uc->clientClose() == kIOReturnSuccess);
        uc->release(); nativeAdrenoSurfaceEnabled = 1;
        CHECK(!gpu.children && !IOUserClient::live);
    }
    CHECK(open(&uc) == kIOReturnSuccess);
    CHECK(uc->clientDied() == kIOReturnSuccess && uc->clientDied() == kIOReturnNotReady);
    uc->release();
    CHECK(!gpu.children && !IOUserClient::live && IOUserClient::stops == before + 1001);
    std::printf("PASS: GL surface: %u invalid wire cases, 20 unsupported selectors twice, 5 failed opens, 1000 close cycles and task death\n", invalid);
}
