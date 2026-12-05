// SPDX-License-Identifier: MIT
// IOKit boundary for running the production surface client alongside the live host Metal core.
#pragma once
#include <array>
#include <atomic>
#include <cstdarg>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>

static constexpr IOReturn kIOReturnNotPrivileged = 101, kIOReturnNotOpen = 102,
    kIOReturnNotFound = 103, kIOReturnError = 104, kIOReturnIPCError = 105;
using mach_port_name_t = uint32_t;
static constexpr mach_port_name_t MACH_PORT_DEAD = UINT32_MAX;

using IOLock = std::mutex;
static bool failSurfaceLockAllocation;
static thread_local bool surfaceLockHeld;
static IOLock *IOLockAlloc()
{
    static IOLock lock;
    return failSurfaceLockAllocation ? nullptr : &lock;
}
static void IOLockLock(IOLock *lock) { CHECK(!surfaceLockHeld); lock->lock(); surfaceLockHeld = true; }
static void IOLockUnlock(IOLock *lock) { CHECK(surfaceLockHeld); surfaceLockHeld = false; lock->unlock(); }

struct OSObject {
    static inline std::atomic<unsigned> live = 0;
    std::atomic<unsigned> refs{1};
    bool iosurface;
    explicit OSObject(bool value) : iosurface(value) { ++live; }
    OSObject *metaCast(const char *name) { return iosurface && !std::strcmp(name, "IOSurfaceSendRight") ? this : nullptr; }
    void retain() { CHECK(refs.fetch_add(1)); }
    void release()
    {
        CHECK(!surfaceLockHeld);
        const unsigned old = refs.fetch_sub(1);
        CHECK(old);
        if (old == 1) { --live; delete this; }
    }
};

struct SurfaceTask {
    struct Right { OSObject *object; unsigned count; };
    unsigned refs{};
    std::map<mach_port_name_t, Right> rights;
    mach_port_name_t next = 100;

    ~SurfaceTask() { CHECK(!refs && rights.empty()); }
    mach_port_name_t addRight(OSObject *object, bool merge = true)
    {
        if (merge) {
            for (auto &[port, right] : rights) {
                if (right.object != object) continue;
                ++right.count;
                return port;
            }
        }
        object->retain();
        const auto name = next++;
        rights.emplace(name, Right{object, 1});
        return name;
    }
    void deallocate(mach_port_name_t name)
    {
        auto it = rights.find(name);
        CHECK(it != rights.end());
        if (--it->second.count) return;
        it->second.object->release();
        rights.erase(it);
    }
    mach_port_name_t createPort(bool iosurface = true)
    {
        auto *object = new OSObject(iosurface);
        const auto name = addRight(object);
        object->release();
        return name;
    }
};
static thread_local task_t surfaceTask;
static task_t current_task() { return surfaceTask; }
static void task_reference(task_t task) { ++static_cast<SurfaceTask *>(task)->refs; }
static void task_deallocate(task_t task) { CHECK(static_cast<SurfaceTask *>(task)->refs--); }

class OSDictionary {};
class IOService { public: int children = 0; };
struct IOExternalMethodDispatch {};
struct IOExternalMethodArguments {
    const uint64_t *scalarInput{};
    unsigned scalarInputCount{};
    const void *structureInput{};
    unsigned structureInputSize{};
    const void *structureInputDescriptor{};
    uint64_t *scalarOutput{};
    unsigned scalarOutputCount{}, structureOutputSize{}, structureOutputDescriptorSize{};
    const void *structureOutputDescriptor{}, *structureVariableOutputData{};
    unsigned asyncWakePort{}, asyncReferenceCount{};
};
static const char *surfaceCaller = "glwin2";
static std::mutex surfaceLogMutex;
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
    std::lock_guard<std::mutex> lock(surfaceLogMutex);
    ++surfaceLogs[line];
}
#define IOLog surfaceLog
#define OSDeclareDefaultStructors(name)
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
    static inline uint32_t lastType{};
    static inline bool failExport{}, deadExport{};
    static inline std::function<void()> beforeExport;
    IOUserClient() { ++live; }
    virtual ~IOUserClient() { CHECK(!provider_); --live; }
    bool initWithTask(task_t, void *, unsigned type, OSDictionary *)
    {
        lastType = type;
        return (type == 0 || type == 0x20) && failure != Init;
    }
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
    void release() { free(); }
    virtual void free() { delete this; }
    // XNU dispatches task death to clientClose once. stop/detach complete synchronously in this double.
    IOReturn clientDied() { if (dead_) return kIOReturnNotReady; dead_ = true; return clientClose(); }
    virtual IOReturn clientClose() = 0;
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *, IOExternalMethodDispatch *, OSObject *, void *) = 0;
    virtual IOReturn clientMemoryForType(unsigned, IOOptionBits *, IOMemoryDescriptor **) { return kIOReturnUnsupported; }
    static IOReturn copyObjectForPortNameInTask(task_t owner, mach_port_name_t port, OSObject **object)
    {
        CHECK(!surfaceLockHeld && owner == current_task());
        const auto &rights = static_cast<SurfaceTask *>(owner)->rights;
        const auto it = rights.find(port);
        *object = it == rights.end() ? nullptr : it->second.object;
        if (!*object) return kIOReturnIPCError;
        (*object)->retain();
        return kIOReturnSuccess;
    }
    static IOReturn copyPortNameForObjectInTask(task_t owner, OSObject *object, mach_port_name_t *port)
    {
        CHECK(!surfaceLockHeld && owner == current_task());
        if (beforeExport) beforeExport();
        if (failExport) return kIOReturnIPCError;
        *port = deadExport ? MACH_PORT_DEAD : static_cast<SurfaceTask *>(owner)->addRight(object);
        return kIOReturnSuccess;
    }
};
uint32_t nativeAdrenoSurfaceEnabled = 1;
#include "../NativeAdrenoPublish.cpp"
#undef IOLog

static IOReturn surfaceMethod(IOUserClient *uc, uint32_t selector, IOExternalMethodArguments *args)
{
    return uc->externalMethod(selector, args, nullptr, nullptr, nullptr);
}

static IOReturn surfaceCall(IOUserClient *uc, uint32_t selector, std::initializer_list<uint64_t> inputs,
                            uint64_t *output = nullptr, unsigned outputs = 0,
                            const void *record = nullptr, unsigned bytes = 0)
{
    IOExternalMethodArguments args;
    args.scalarInput = inputs.begin();
    args.scalarInputCount = unsigned(inputs.size());
    args.scalarOutput = output;
    args.scalarOutputCount = outputs;
    args.structureInput = record;
    args.structureInputSize = bytes;
    return surfaceMethod(uc, selector, &args);
}

static IOUserClient *openSurface(IOService &gpu, SurfaceTask &task, uint32_t type = 0)
{
    IOUserClient *uc = nullptr;
    CHECK(PianoGLSurfaceClient::open(&gpu, &task, nullptr, type, nullptr, &uc) == kIOReturnSuccess);
    CHECK(uc && IOUserClient::lastType == type);
    return uc;
}

static void closeSurface(IOUserClient *uc)
{
    CHECK(uc->clientClose() == kIOReturnSuccess);
    uc->release();
}

static void expectQuery(IOUserClient *uc, uint32_t sid, std::array<uint64_t, 4> expected)
{
    std::array<uint64_t, 4> output = {99, 99, 99, 99};
    CHECK(surfaceCall(uc, 20, {sid}, output.data(), unsigned(output.size())) == kIOReturnSuccess);
    CHECK(output == expected);
}

static uint64_t registerSurface(IOUserClient *uc, uint32_t sid, mach_port_name_t first,
                                mach_port_name_t second, uint64_t mode, IOReturn expected = kIOReturnSuccess)
{
    uint64_t generation = 0;
    CHECK(surfaceCall(uc, 21, {sid, first, second, mode}, &generation, 1) == expected);
    CHECK(bool(generation) == (expected == kIOReturnSuccess));
    return generation;
}

static unsigned testSurfaceValidation(IOUserClient *client, SurfaceTask &owner)
{
    const auto first = owner.createPort();
    const auto second = owner.createPort();
    uint64_t input[6]{257, first, second, 0xc00, 4096, 0}, output[6]{};
    struct { uint32_t count; int16_t bounds[4]; int16_t rect[4]; } shape = {1, {-2, 3, 1600, 1200}, {0, 0, 1, 1}};
    static_assert(sizeof(shape) == 20);
    const uint32_t inlineID[]{257, 0x4024};
    uint8_t scale[44]{};
    struct Wire { unsigned selector, inputs, outputs, bytes; const void *record; };
    const Wire wires[] = {
        {2, 0, 1, 0, nullptr}, {6, 4, 0, sizeof(shape), &shape}, {7, 2, 0, 0, nullptr},
        {7, 0, 0, sizeof(inlineID), inlineID}, {8, 1, 0, sizeof(scale), scale},
        {9, 2, 0, sizeof(shape), &shape}, {10, 2, 0, 0, nullptr}, {16, 2, 1, 0, nullptr},
        {17, 5, 0, sizeof(shape), &shape}, {20, 1, 4, 0, nullptr}, {21, 4, 1, 0, nullptr},
        {22, 2, 0, 0, nullptr},
    };
    CHECK(surfaceCall(client, 7, {257, 0x4024}) == kIOReturnSuccess);
    unsigned invalid = 0;
    for (const auto &wire : wires) {
        IOExternalMethodArguments args;
        args.scalarInput = input;
        args.scalarInputCount = wire.inputs;
        args.scalarOutput = output;
        args.scalarOutputCount = wire.outputs;
        args.structureInput = wire.record;
        args.structureInputSize = wire.bytes;
        const auto bad = [&](IOExternalMethodArguments *a) {
            CHECK(surfaceMethod(client, wire.selector, a) == kIOReturnBadArgument);
            ++invalid;
        };
        bad(nullptr);
        for (unsigned count : {0u, 1u, 2u, 3u, 4u, 5u, 6u, UINT32_MAX}) {
            if (count == wire.inputs) continue;
            args.scalarInputCount = count;
            bad(&args);
        }
        args.scalarInputCount = wire.inputs;
        for (unsigned count : {0u, 1u, 4u, 5u, UINT32_MAX}) {
            if (count == wire.outputs) continue;
            args.scalarOutputCount = count;
            bad(&args);
        }
        args.scalarOutputCount = wire.outputs;
        if (wire.inputs) { args.scalarInput = nullptr; bad(&args); args.scalarInput = input; }
        if (wire.outputs) { args.scalarOutput = nullptr; bad(&args); args.scalarOutput = output; }
        if (wire.bytes) { args.structureInput = nullptr; bad(&args); args.structureInput = wire.record; }
        for (unsigned bytes : {0u, 1u, 7u, 8u, 9u, 11u, 12u, 13u, 19u, 20u, 21u, 43u, 44u, 45u, UINT32_MAX}) {
            if (bytes == wire.bytes) continue;
            args.structureInputSize = bytes;
            bad(&args);
        }
        args.structureInputSize = wire.bytes;
        args.structureInputDescriptor = input; bad(&args); args.structureInputDescriptor = nullptr;
        args.structureOutputDescriptor = output; bad(&args); args.structureOutputDescriptor = nullptr;
        args.structureOutputDescriptorSize = 4; bad(&args); args.structureOutputDescriptorSize = 0;
        args.structureOutputSize = 4; bad(&args); args.structureOutputSize = 0;
        args.structureVariableOutputData = output; bad(&args); args.structureVariableOutputData = nullptr;
        args.asyncWakePort = 1; bad(&args); args.asyncWakePort = 0;
        args.asyncReferenceCount = 1; bad(&args); args.asyncReferenceCount = 0;
        if (wire.inputs) {
            input[0] |= (1ull << 32); bad(&args); input[0] = 257;
        }
        CHECK(surfaceMethod(client, wire.selector, &args) == kIOReturnSuccess);
    }
    const auto badCall = [&](unsigned sel, std::initializer_list<uint64_t> scalars, unsigned nout = 0) {
        CHECK(surfaceCall(client, sel, scalars, output, nout) == kIOReturnBadArgument);
        ++invalid;
    };
    badCall(7, {0, 0}); badCall(7, {257, 1ull << 32});
    badCall(8, {1ull << 32}); badCall(10, {0, 1ull << 32});
    badCall(16, {0x14, 2}, 1); badCall(16, {0x14, 1ull << 32}, 1);
    badCall(21, {0, first, second, 0}, 1); badCall(21, {257, 0, second, 0}, 1);
    badCall(21, {257, first, MACH_PORT_DEAD, 0}, 1); badCall(21, {257, 1ull << 32, second, 0}, 1);
    badCall(21, {257, first, (1ull << 32) | second, 0}, 1);
    badCall(22, {0, 1}); badCall(22, {257, 0});
    for (unsigned selector : {6u, 9u, 17u}) {
        const auto shapeCall = [&](IOReturn expected) {
            IOExternalMethodArguments args;
            args.scalarInput = input;
            args.scalarInputCount = selector == 6 ? 4 : (selector == 9 ? 2 : 5);
            args.structureInput = &shape;
            args.structureInputSize = sizeof(shape);
            CHECK(surfaceMethod(client, selector, &args) == expected);
            if (expected == kIOReturnBadArgument) ++invalid;
        };
        input[1] = 1ull << 32; shapeCall(kIOReturnBadArgument); input[1] = first;
        shape.bounds[2] = -1; shapeCall(kIOReturnBadArgument); shape.bounds[2] = 1600;
        shape.bounds[3] = -1; shapeCall(kIOReturnBadArgument); shape.bounds[3] = 1200;
        shape.count = UINT32_MAX; shapeCall(kIOReturnBadArgument); shape.count = 1;
        if (selector != 9) {
            input[3] |= 1ull << 32; shapeCall(kIOReturnBadArgument); input[3] = 0xc00;
        }
        if (selector == 17) {
            input[4] |= 1ull << 32; shapeCall(kIOReturnBadArgument); input[4] = 4096;
        }
        shapeCall(kIOReturnSuccess);
    }
    unsigned char unaligned[sizeof(inlineID) + 1]{};
    std::memcpy(unaligned + 1, inlineID, sizeof(inlineID));
    CHECK(surfaceCall(client, 7, {}, nullptr, 0, unaligned + 1, sizeof(inlineID)) == kIOReturnSuccess);
    CHECK(surfaceCall(client, 2, {}, output, 1) == kIOReturnSuccess && output[0] == 1);
    CHECK(surfaceCall(client, 16, {1, 0}, output, 1) == kIOReturnSuccess && output[0] == 0);
    for (unsigned selector : {0u, 1u, 3u, 4u, 5u, 11u, 12u, 13u, 14u, 15u, 18u, 19u, 23u, 255u, 256u, UINT32_MAX}) {
        CHECK(surfaceMethod(client, selector, nullptr) == kIOReturnUnsupported);
        CHECK(surfaceCall(client, selector, {0}) == kIOReturnUnsupported);
        const auto line = "PianoA830 GL surface: unsupported selector=" + std::to_string(selector) + " task=glwin2\n";
        CHECK(surfaceLogs[line] == 1);
    }
    owner.deallocate(first);
    owner.deallocate(second);
    return invalid;
}

static void testSurfaceBroker(IOService &gpu)
{
    SurfaceTask owner, stranger;
    auto *accelerator = openSurface(gpu, owner, 0x20);
    auto *peer = openSurface(gpu, owner, 0x20);
    auto *broker = openSurface(gpu, owner);
    auto *replacement = openSurface(gpu, owner);
    auto *other = openSurface(gpu, stranger);
    surfaceTask = &owner;
    constexpr uint32_t sid = 301;
    constexpr uint64_t mode = (1ull << 32) | 0xc00;
    uint64_t output = 0;
    CHECK(surfaceCall(accelerator, 16, {0x14, 0}, &output, 1) == kIOReturnNotFound);
    expectQuery(broker, sid, {});
    const uint32_t id[] = {sid, 0x4024};
    struct { uint32_t rects; int16_t bounds[4]; } shape = {0, {-2, 3, 1600, 1200}};
    CHECK(surfaceCall(accelerator, 9, {2, 0}, nullptr, 0, &shape, sizeof(shape)) == kIOReturnNotReady);
    CHECK(surfaceCall(accelerator, 7, {}, nullptr, 0, id, sizeof(id)) == kIOReturnSuccess);
    CHECK(surfaceCall(accelerator, 9, {2, 0}, nullptr, 0, &shape, sizeof(shape)) == kIOReturnSuccess);
    CHECK(surfaceLogs["PianoA830 GL surface: SetIDMode sid=301 mode=0x4024\n"] == 1);
    CHECK(surfaceLogs["PianoA830 GL surface: SetShape sid=301 bounds=-2,3,1600,1200\n"] == 1);
    CHECK(surfaceCall(peer, 7, {sid, 0x20}) == kIOReturnSuccess);
    shape.bounds[2] = 0;
    CHECK(surfaceCall(peer, 9, {2, 0}, nullptr, 0, &shape, sizeof(shape)) == kIOReturnSuccess);
    expectQuery(broker, sid, {1, 1600, 1200, 0x20});

    const auto first = owner.createPort();
    const auto second = owner.createPort();
    auto *front = owner.rights.at(first).object;
    auto *back = owner.rights.at(second).object;
    const auto generation = registerSurface(broker, sid, first, second, mode);
    CHECK(front->refs == 2 && back->refs == 2);
    expectQuery(broker, sid, {1, 1600, 1200, mode});

    surfaceTask = &stranger;
    uint64_t queryOutput[4]{};
    CHECK(surfaceCall(broker, 20, {sid}, queryOutput, 4) == kIOReturnNotPrivileged);
    CHECK(surfaceCall(broker, 21, {sid, first, second, 0}, &output, 1) == kIOReturnNotPrivileged);
    CHECK(surfaceCall(broker, 22, {sid, generation}) == kIOReturnNotPrivileged);
    CHECK(surfaceCall(accelerator, 16, {0x14, 0}, &output, 1) == kIOReturnNotPrivileged);
    expectQuery(other, sid, {});
    CHECK(surfaceCall(other, 7, {sid, 42}) == kIOReturnSuccess);
    expectQuery(other, sid, {1, 0, 0, 42});
    registerSurface(other, sid, first, second, 0, kIOReturnBadArgument);
    CHECK(surfaceCall(other, 22, {sid, generation}) == kIOReturnSuccess);
    CHECK(surfaceCall(other, 16, {0x14, 0}, &output, 1) == kIOReturnNotFound);

    surfaceTask = &owner;
    const auto bad = owner.createPort(false);
    registerSurface(replacement, sid, first, bad, 0, kIOReturnBadArgument);
    registerSurface(replacement, sid, first, 90000, 0, kIOReturnBadArgument);
    CHECK(front->refs == 2 && back->refs == 2 && owner.rights.at(bad).object->refs == 1);
    owner.deallocate(bad);
    expectQuery(broker, sid, {1, 1600, 1200, mode});
    CHECK(surfaceCall(broker, 22, {sid, generation + 1}) == kIOReturnSuccess);
    IOUserClient::failExport = true;
    CHECK(surfaceCall(accelerator, 16, {0x14, 0}, &output, 1) == kIOReturnIPCError && front->refs == 2);
    IOUserClient::failExport = false;
    IOUserClient::deadExport = true;
    CHECK(surfaceCall(accelerator, 16, {0x14, 0}, &output, 1) == kIOReturnError && front->refs == 2);
    IOUserClient::deadExport = false;
    CHECK(surfaceCall(accelerator, 16, {0x14, 0}, &output, 1) == kIOReturnSuccess);
    CHECK(output == first && owner.rights.at(first).count == 2);
    CHECK(surfaceCall(accelerator, 16, {0x14, 1}, &output, 1) == kIOReturnSuccess);
    CHECK(output == second && owner.rights.at(second).count == 2);
    owner.deallocate(first);
    owner.deallocate(second);

    const auto newer = registerSurface(replacement, sid, second, first, 0);
    CHECK(newer > generation && front->refs == 2 && back->refs == 2);
    CHECK(surfaceCall(broker, 22, {sid, generation}) == kIOReturnSuccess);
    CHECK(broker->clientDied() == kIOReturnSuccess && broker->clientDied() == kIOReturnNotReady);
    broker->release();
    expectQuery(replacement, sid, {1, 1600, 1200, 0x20});
    CHECK(accelerator->clientDied() == kIOReturnSuccess);
    accelerator->release();
    owner.deallocate(first);
    owner.deallocate(second);
    CHECK(owner.rights.empty() && front->refs == 1 && back->refs == 1);

    // Unregister between the lookup and send-right export. The in-progress export owns a local retain.
    IOUserClient::beforeExport = [&] {
        CHECK(surfaceCall(replacement, 22, {sid, newer}) == kIOReturnSuccess);
        CHECK(OSObject::live == 1);
    };
    CHECK(surfaceCall(peer, 16, {0x14, 0}, &output, 1) == kIOReturnSuccess);
    IOUserClient::beforeExport = nullptr;
    CHECK(owner.rights.at(mach_port_name_t(output)).object == back && back->refs == 1);
    owner.deallocate(mach_port_name_t(output));
    CHECK(!OSObject::live);
    CHECK(surfaceCall(peer, 16, {0x14, 0}, &output, 1) == kIOReturnNotFound);
    expectQuery(replacement, sid, {1, 1600, 1200, 0x20});
    closeSurface(peer);
    expectQuery(replacement, sid, {});
    closeSurface(replacement);
    closeSurface(other);
    CHECK(!owner.refs && !stranger.refs);
}

static void testSurfaceLimits(IOService &gpu)
{
    std::array<SurfaceTask, 5> tasks;
    std::array<IOUserClient *, 5> clients;
    for (unsigned i = 0; i < clients.size(); ++i) clients[i] = openSurface(gpu, tasks[i]);
    uint32_t registered = 0;
    for (unsigned i = 0; i < 4; ++i) {
        auto &task = tasks[i];
        surfaceTask = &task;
        const auto first = task.createPort();
        const auto second = task.createPort();
        auto *client = clients[i];
        for (uint32_t sid = 1; sid <= 16; ++sid) {
            registerSurface(client, sid, first, second, 1);
            ++registered;
        }
        CHECK(registered == (i + 1) * 16);
        registerSurface(client, 17, first, second, 1, kIOReturnNoResources);
        CHECK(task.rights.at(first).object->refs == 17 && task.rights.at(second).object->refs == 17);
        CHECK(surfaceCall(client, 7, {1, 42}) == kIOReturnSuccess);
        CHECK(surfaceCall(client, 7, {17, 4}) == kIOReturnNoResources);
        uint64_t send = 0;
        CHECK(surfaceCall(client, 16, {0x14, 0}, &send, 1) == kIOReturnSuccess && send == first);
        task.deallocate(first);
        task.deallocate(first);
        task.deallocate(second);
    }
    CHECK(registered == 64 && OSObject::live == 8);
    auto &last = tasks[4];
    surfaceTask = &last;
    const auto first = last.createPort();
    const auto second = last.createPort();
    registerSurface(clients[4], 1, first, second, 0, kIOReturnNoResources);
    CHECK(surfaceCall(clients[4], 7, {1, 4}) == kIOReturnNoResources);
    CHECK(clients[0]->clientDied() == kIOReturnSuccess);
    clients[0]->release();
    CHECK(OSObject::live == 8 && !tasks[0].refs);
    auto *observer = openSurface(gpu, tasks[0]);
    surfaceTask = &tasks[0];
    for (uint32_t sid = 1; sid <= 16; ++sid) expectQuery(observer, sid, {});
    closeSurface(observer);

    surfaceTask = &last;
    registerSurface(clients[4], 1, first, second, 1);
    last.deallocate(first);
    last.deallocate(second);
    // Exercise free as a fallback when there was no explicit close.
    clients[4]->detach(&gpu);
    clients[4]->release();
    CHECK(!last.refs && OSObject::live == 6);
    for (unsigned i = 1; i < 4; ++i) closeSurface(clients[i]);
    CHECK(!OSObject::live);
}

static void testGLSurface()
{
    using Surface = PianoGLSurfaceClient;
    IOService gpu;
    SurfaceTask owner;
    surfaceTask = &owner;
    failSurfaceLockAllocation = true;
    Surface::prepareBroker();
    IOUserClient *uc = nullptr;
    CHECK(Surface::open(&gpu, &owner, nullptr, 0, nullptr, &uc) == kIOReturnNoResources && !uc);
    failSurfaceLockAllocation = false;
    Surface::prepareBroker();
    for (const unsigned enabled : {0u, 1u}) {
        nativeAdrenoSurfaceEnabled = enabled;
        for (unsigned type : {0u, 0x20u}) CHECK(Surface::handles(type) == bool(enabled));
        for (unsigned other : {1u, 0x21u, 0x4147u, 0x41470001u, 0x10020u, UINT32_MAX}) CHECK(!Surface::handles(other));
    }
    for (const auto failure : {IOUserClient::Init, IOUserClient::Property1, IOUserClient::Property2, IOUserClient::Attach, IOUserClient::Start}) {
        IOUserClient::failure = failure;
        CHECK(Surface::open(&gpu, &owner, nullptr, 0x20, nullptr, &uc) == kIOReturnNoResources);
        CHECK(!uc && !gpu.children && !IOUserClient::live && !owner.refs);
    }
    IOUserClient::failure = IOUserClient::None;
    uc = openSurface(gpu, owner, 0x20);
    const unsigned invalid = testSurfaceValidation(uc, owner);
    CHECK(uc->clientClose() == kIOReturnSuccess);
    CHECK(surfaceCall(uc, 22, {257, 1}) == kIOReturnNotOpen);
    CHECK(surfaceCall(uc, 10, {0, 0}) == kIOReturnNotOpen);
    closeSurface(uc);
    CHECK(!gpu.children && !owner.refs && !OSObject::live);

    testSurfaceBroker(gpu);
    testSurfaceLimits(gpu);
    surfaceTask = &owner;
    for (unsigned i = 0; i < 1000; ++i) {
        uc = openSurface(gpu, owner, i % 2 ? 0 : 0x20);
        nativeAdrenoSurfaceEnabled = 0;
        CHECK(!Surface::handles(0) && !Surface::handles(0x20));
        CHECK(surfaceCall(uc, 7, {258, 0}) == kIOReturnSuccess);
        CHECK(uc->clientMemoryForType(0, nullptr, nullptr) == kIOReturnUnsupported);
        CHECK(uc->clientClose() == kIOReturnSuccess);
        closeSurface(uc);
        nativeAdrenoSurfaceEnabled = 1;
        CHECK(!gpu.children && !IOUserClient::live && !owner.refs);
    }
    surfaceTask = nullptr;
    CHECK(!gpu.children && !IOUserClient::live);
    std::printf("PASS: GL surface: %u malformed calls on 11 selectors, 16 unsupported selectors twice, 6 open failures, 1000 close cycles\n", invalid);
    std::puts("PASS: GL broker: task isolation, both buffer exports, stale generation, replacement, overlapping export/unregister, death/free, 16/task and 64 total");
}
