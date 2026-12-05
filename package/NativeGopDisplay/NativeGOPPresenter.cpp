// SPDX-License-Identifier: GPL-2.0-or-later
// Adapted from GopFramebuffer's NativeGOPPresenter.cpp. See NOTICE.
#ifdef GOP_GPU_PRESENTER_HOST
#include "tests/gop_gpu_presenter_host_shim.h"
#else
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <mach/kmod.h>
#include <sys/sysctl.h>
#endif

#include "NativeGOPPresenter.h"

SYSCTL_DECL(_machdep);

namespace gopgpu {
namespace {

IOLock *presenterLock;
IOMemoryMap *target;
IOInterruptEventSource *repairEvent;
NGPMode mode;
Handoff handoff;
Frame offeredFrame;
task_t client;
uint64_t session;
bool waiting;
bool repairPending;
Stats stats;
struct sysctl_oid statsOid;

// The client caches up to four GPU source imports. Keep six user mappings with
// stable IDs so it can reuse these imports without wiring the same pages again.
struct Kept {
    Frame frame;
    IOMemoryMap *map;
    uint64_t used;
    uint32_t id;
    bool prepared;
};
Kept kept[6];
uint32_t nextId;
uint64_t useCount;

void releaseMapping(Kept entry)
{
    OSSafeReleaseNULL(entry.map);
    if (entry.prepared)
        entry.frame.memory->complete(kIODirectionOut);
    OSSafeReleaseNULL(entry.frame.memory);
    OSSafeReleaseNULL(entry.frame.surface);
}

void dropClient(Kept (&old)[6])
{
    ++session;
    waiting = false;
    for (unsigned i = 0; i < 6; ++i) {
        old[i] = kept[i];
        kept[i] = {};
    }
    IOLockWakeup(presenterLock, &handoff, false);
}

void requestRepair()
{
    repairPending = true;
    if (repairEvent)
        repairEvent->interruptOccurred(nullptr, nullptr, 0);
}

void expire(uint64_t now)
{
    if (handoff.expire(now)) {
        ++stats.timeouts;
        IOLockWakeup(presenterLock, &handoff, false);
    }
}

int readStats(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    Stats snapshot;
    IOLockLock(presenterLock);
    snapshot = stats;
    IOLockUnlock(presenterLock);
    uint64_t fallbacks = 0;
    for (unsigned i = kFirstFallback; i < kResultCount; ++i)
        fallbacks += snapshot.fallbacks[i];
    const auto count = [&](Result r) { return snapshot.fallbacks[unsigned(r)]; };
    const auto mean = snapshot.completions ? snapshot.totalNs / snapshot.completions : 0;
    const auto median = snapshot.p50();
    char buf[512];
    const int length = snprintf(buf, sizeof(buf),
        "offered=%llu gpu_frames=%llu cpu_fallbacks=%llu no_client=%llu incompatible=%llu "
        "map_error=%llu client_error=%llu cpu_timeout=%llu disconnected=%llu quarantined=%llu "
        "timeouts=%llu late=%llu completions=%llu mean_ms=%llu.%03llu max_ms=%llu.%03llu p50_ms=%llu.%03llu",
        snapshot.offered, snapshot.gpuFrames, fallbacks, count(Result::noClient), count(Result::incompatible),
        count(Result::mapError), count(Result::clientError), count(Result::timeout), count(Result::disconnected),
        count(Result::quarantined), snapshot.timeouts, snapshot.late, snapshot.completions,
        mean / 1000000ull, mean / 1000ull % 1000ull, snapshot.maxNs / 1000000ull, snapshot.maxNs / 1000ull % 1000ull,
        median / 1000000ull, median / 1000ull % 1000ull);
    if (length < 0)
        return EINVAL;
    const size_t bytes = static_cast<size_t>(length) + 1;
    return SYSCTL_OUT(req, buf, bytes < sizeof(buf) ? bytes : sizeof(buf));
}

void registerStats()
{
    statsOid.oid_parent = &sysctl__machdep_children;
    statsOid.oid_number = OID_AUTO;
    statsOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    statsOid.oid_name = "native_gop_gpu_presenter";
    statsOid.oid_handler = readStats;
    statsOid.oid_fmt = "A";
    statsOid.oid_descr = "NativeGopDisplay scanout GPU hand-off counters and offer-to-COMPLETE latency";
    statsOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&statsOid);
}

IOReturn getMode(task_t task, void *out)
{
    IOLockLock(presenterLock);
    const IOReturn result = !target ? kIOReturnNotReady : client && client != task ? kIOReturnExclusiveAccess : kIOReturnSuccess;
    if (result == kIOReturnSuccess) {
        if (!client) {
            task_reference(task);
            client = task;
        }
        memcpy(out, &mode, sizeof(mode));
    }
    IOLockUnlock(presenterLock);
    return result;
}

void deliver(Kept &entry, uint64_t sequence, NGPSwap &reply)
{
    handoff.pending->stage = Stage::delivered;
    entry.used = ++useCount;
    const auto &frame = entry.frame;
    reply = {sequence, entry.map->getVirtualAddress(), entry.map->getLength(), frame.stride,
             frame.width, frame.height, frame.format, entry.id};
}

IOReturn waitSwap(task_t task, uint64_t timeoutMs, NGPSwap &reply)
{
    uint64_t deadline;
    clock_interval_to_deadline(timeoutMs > kMaxWaitMs ? kMaxWaitMs : uint32_t(timeoutMs), kMillisecondScale, &deadline);
    IOLockLock(presenterLock);
    if (!target || client != task || handoff.stale) {
        IOLockUnlock(presenterLock);
        return kIOReturnNotReady;
    }
    if (waiting || (handoff.pending && handoff.pending->stage != Stage::offered)) {
        IOLockUnlock(presenterLock);
        return kIOReturnBusy;
    }
    const uint64_t generation = session;
    waiting = true;
    handoff.armed = true;
    wait_result_t woke = THREAD_AWAKENED;
    while (session == generation && !handoff.pending && woke == THREAD_AWAKENED)
        woke = IOLockSleepDeadline(presenterLock, &handoff, deadline, THREAD_ABORTSAFE);
    if (session != generation) {
        IOLockUnlock(presenterLock);
        return kIOReturnNotReady;
    }
    waiting = false;
    expire(mach_absolute_time());
    if (woke != THREAD_AWAKENED && woke != THREAD_TIMED_OUT) {
        handoff.armed = false;
        handoff.finish(Result::disconnected);
        IOLockWakeup(presenterLock, &handoff, false);
        IOLockUnlock(presenterLock);
        return kIOReturnAborted;
    }
    if (!handoff.pending) {
        IOLockUnlock(presenterLock);
        return kIOReturnTimeout;
    }

    const uint64_t sequence = handoff.pending->sequence;
    for (auto &entry : kept) {
        if (entry.map && entry.frame.memory == offeredFrame.memory && entry.frame.surface == offeredFrame.surface &&
            entry.frame.offset == offeredFrame.offset && entry.frame.bytes == offeredFrame.bytes) {
            entry.frame = offeredFrame;
            deliver(entry, sequence, reply);
            IOLockUnlock(presenterLock);
            return kIOReturnSuccess;
        }
    }
    handoff.pending->stage = Stage::mapping;
    Kept entry = {};
    entry.frame = offeredFrame;
    entry.frame.memory->retain();
    entry.frame.surface->retain();
    IOLockUnlock(presenterLock);

    entry.prepared = entry.frame.memory->prepare(kIODirectionOut) == kIOReturnSuccess;
    if (entry.prepared)
        entry.map = entry.frame.memory->createMappingInTask(task, 0, kIOMapAnywhere,
                                                            entry.frame.offset, entry.frame.bytes);
    const bool mapped = entry.map && entry.map->getVirtualAddress() && !(entry.map->getVirtualAddress() & PAGE_MASK) &&
                        entry.map->getLength() == entry.frame.bytes;

    IOLockLock(presenterLock);
    expire(mach_absolute_time());
    if (!handoff.matches(sequence, Stage::mapping)) {
        IOLockUnlock(presenterLock);
        releaseMapping(entry);
        return kIOReturnTimeout;
    }
    if (!mapped) {
        handoff.armed = false;
        handoff.finish(Result::mapError);
        IOLockWakeup(presenterLock, &handoff, false);
        IOLockUnlock(presenterLock);
        releaseMapping(entry);
        return kIOReturnNoMemory;
    }
    auto *victim = &kept[0];
    for (auto &slot : kept)
        if (!slot.map || (victim->map && slot.used < victim->used))
            victim = &slot;
    const Kept evicted = *victim;
    if (++nextId == 0)
        ++nextId;
    entry.id = nextId;
    *victim = entry;
    deliver(*victim, sequence, reply);
    IOLockUnlock(presenterLock);
    releaseMapping(evicted);
    return kIOReturnSuccess;
}

IOReturn completeSwap(task_t task, const NGPComplete &complete)
{
    IOLockLock(presenterLock);
    const auto now = mach_absolute_time();
    expire(now);
    if (task == client && complete.sequence && complete.sequence == handoff.stale) {
        ++stats.late;
        handoff.stale = 0;
        requestRepair();
    }
    if (task != client || !handoff.matches(complete.sequence, Stage::delivered)) {
        IOLockUnlock(presenterLock);
        return kIOReturnNotFound;
    }
    uint64_t ns;
    absolutetime_to_nanoseconds(now - handoff.pending->began, &ns);
    stats.completed(ns, complete.status == 0);
    handoff.finish(complete.status ? Result::clientError : Result::gpu);
    IOLockWakeup(presenterLock, &handoff, false);
    IOLockUnlock(presenterLock);
    return kIOReturnSuccess;
}

} // namespace

bool activate(IOMemoryMap *scanout, const NGPMode &newMode, IOInterruptEventSource *event)
{
    if (!presenterLock || !scanout)
        return false;
    IOLockLock(presenterLock);
    const bool accepted = !target;
    if (accepted) {
        scanout->retain();
        if (event)
            event->retain();
        target = scanout;
        repairEvent = event;
        mode = newMode;
        repairPending = false;
    }
    IOLockUnlock(presenterLock);
    return accepted;
}

void deactivate(IOMemoryMap *scanout)
{
    if (!presenterLock || !scanout)
        return;
    Kept old[6];
    IOLockLock(presenterLock);
    if (target != scanout) {
        IOLockUnlock(presenterLock);
        return;
    }
    auto *event = repairEvent;
    const auto task = client;
    target = nullptr;
    repairEvent = nullptr;
    client = nullptr;
    repairPending = false;
    handoff.stop();
    dropClient(old);
    IOLockUnlock(presenterLock);
    for (auto &entry : old)
        releaseMapping(entry);
    if (task)
        task_deallocate(task);
    OSSafeReleaseNULL(event);
    scanout->release();
}

Result present(IOMemoryMap *scanout, const Frame &frame)
{
    if (!presenterLock || !scanout)
        return Result::inactive;
    IOLockLock(presenterLock);
    if (target != scanout || !frame.memory || !handoff.armed || handoff.stale) {
        const Result result = target != scanout ? Result::inactive : handoff.stale ? Result::quarantined :
                              !handoff.armed ? Result::noClient : Result::incompatible;
        IOLockUnlock(presenterLock);
        return result;
    }
    uint64_t interval;
    nanoseconds_to_absolutetime(kOfferTimeoutMs * 1000000ull, &interval);
    const auto now = mach_absolute_time();
    Request request;
    if (!handoff.offer(request, now, now + interval)) {
        IOLockUnlock(presenterLock);
        return Result::noClient;
    }
    offeredFrame = frame; // the worker's retained job owns the IOSurface while this call runs
    frame.memory->retain();
    ++stats.offered;
    IOLockWakeup(presenterLock, &handoff, false);
    while (request.result == Result::pending) {
        IOLockSleepDeadline(presenterLock, &handoff, request.deadline, THREAD_UNINT);
        if (request.result == Result::pending)
            expire(mach_absolute_time());
    }
    IOLockUnlock(presenterLock);
    frame.memory->release();
    return request.result;
}

void countFallback(IOMemoryMap *scanout, Result reason)
{
    if (unsigned(reason) < kFirstFallback || !scanout)
        return;
    IOLockLock(presenterLock);
    if (target == scanout)
        ++stats.fallbacks[unsigned(reason)];
    IOLockUnlock(presenterLock);
}

bool needsRepair(IOMemoryMap *scanout, bool consume)
{
    if (!presenterLock || !scanout)
        return false;
    IOLockLock(presenterLock);
    const bool pending = target == scanout && repairPending;
    if (pending && consume)
        repairPending = false;
    IOLockUnlock(presenterLock);
    return pending;
}

} // namespace gopgpu

extern "C" __attribute__((visibility("default"))) IOReturn
native_gop_handoff_call(uint32_t op, task_t task, const void *in, size_t inSize, void *out, size_t outSize)
{
    using namespace gopgpu;
    if (!presenterLock || !task)
        return kIOReturnNotReady;
    switch (op) {
    case NGP_METHOD_MODE:
        return !inSize && out && outSize == sizeof(NGPMode) ? getMode(task, out) : kIOReturnBadArgument;
    case NGP_METHOD_WAIT_SWAP: {
        if (!in || inSize != sizeof(NGPWait) || !out || outSize != sizeof(NGPSwap))
            return kIOReturnBadArgument;
        NGPWait wait;
        NGPSwap swap;
        memcpy(&wait, in, sizeof(wait));
        const auto status = waitSwap(task, wait.timeout_ms, swap);
        if (status == kIOReturnSuccess)
            memcpy(out, &swap, sizeof(swap));
        return status;
    }
    case NGP_METHOD_COMPLETE_SWAP: {
        if (!in || inSize != sizeof(NGPComplete) || outSize)
            return kIOReturnBadArgument;
        NGPComplete complete;
        memcpy(&complete, in, sizeof(complete));
        return completeSwap(task, complete);
    }
    default:
        return kIOReturnUnsupported;
    }
}

extern "C" __attribute__((visibility("default"))) IOMemoryDescriptor *native_gop_handoff_memory()
{
    using namespace gopgpu;
    if (!presenterLock)
        return nullptr;
    IOLockLock(presenterLock);
    auto *memory = target && client == current_task() ? target->getMemoryDescriptor() : nullptr;
    if (memory)
        memory->retain();
    IOLockUnlock(presenterLock);
    return memory;
}

extern "C" __attribute__((visibility("default"))) void native_gop_handoff_closed(task_t task)
{
    using namespace gopgpu;
    if (!presenterLock || !task)
        return;
    Kept old[6];
    IOLockLock(presenterLock);
    if (client != task) {
        IOLockUnlock(presenterLock);
        return;
    }
    client = nullptr;
    const bool exposed = handoff.stale || (handoff.pending && handoff.pending->stage == Stage::delivered);
    handoff.disconnect();
    if (exposed)
        requestRepair();
    dropClient(old);
    IOLockUnlock(presenterLock);
    for (auto &entry : old)
        releaseMapping(entry);
    task_deallocate(task);
}

extern "C" kern_return_t native_kext_start(kmod_info_t *, void *)
{
    using namespace gopgpu;
    presenterLock = IOLockAlloc();
    if (presenterLock)
        registerStats();
    return KERN_SUCCESS;
}

extern "C" kern_return_t native_kext_stop(kmod_info_t *, void *)
{
    using namespace gopgpu;
    if (presenterLock) {
        sysctl_unregister_oid(&statsOid);
        IOLockFree(presenterLock);
        presenterLock = nullptr;
    }
    return KERN_SUCCESS;
}
