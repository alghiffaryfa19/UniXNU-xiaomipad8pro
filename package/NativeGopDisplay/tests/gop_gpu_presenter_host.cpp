// SPDX-License-Identifier: GPL-2.0-or-later
// Script the real hand-off entry points on the host with task/map/IOLock doubles.
#define GOP_GPU_PRESENTER_HOST 1
#include "../NativeGOPPresenter.cpp"

#include <cstddef>
#include <future>

using namespace gopgpu;
using namespace std::chrono_literals;

static_assert(NGP_VERSION == 1 && NGP_BGRX8888 == 1 && NGP_RGBA16F_LINEAR == 2 && NGP_RGBA16F_ENCODED == 3);
static_assert(NGP_METHOD_MODE == 0 && NGP_METHOD_PRESENT == 1 && NGP_METHOD_WAIT_SWAP == 2 &&
              NGP_METHOD_COMPLETE_SWAP == 3 && NGP_MEMORY_SCANOUT_RW == 1);
static_assert(offsetof(NGPMode, version) == 0 && offsetof(NGPMode, format) == 4 && offsetof(NGPMode, width) == 8 &&
              offsetof(NGPMode, height) == 16 && offsetof(NGPMode, stride) == 24 && offsetof(NGPMode, bytes) == 32);
static_assert(offsetof(NGPPresent, address) == 0 && offsetof(NGPPresent, bytes) == 8 && offsetof(NGPPresent, width) == 16 &&
              offsetof(NGPPresent, height) == 20 && offsetof(NGPPresent, stride) == 24 && offsetof(NGPPresent, format) == 28);
static_assert(offsetof(NGPTransfer, sequence) == 0 && offsetof(NGPTransfer, bytes) == 8);
static_assert(offsetof(NGPWait, timeout_ms) == 0);
static_assert(offsetof(NGPSwap, sequence) == 0 && offsetof(NGPSwap, address) == 8 && offsetof(NGPSwap, bytes) == 16 &&
              offsetof(NGPSwap, stride) == 24 && offsetof(NGPSwap, width) == 32 && offsetof(NGPSwap, height) == 36 &&
              offsetof(NGPSwap, format) == 40 && offsetof(NGPSwap, reserved) == 44);
static_assert(offsetof(NGPComplete, sequence) == 0 && offsetof(NGPComplete, status) == 8 && offsetof(NGPComplete, reserved) == 12);

unsigned checks;
#define CHECK(x) do { \
    ++checks; \
    if (!(x)) { std::fprintf(stderr, "%s:%d failed: %s\n", __FILE__, __LINE__, #x); std::abort(); } \
} while (false)

struct Fixture {
    Task owner, stranger;
    IOMemoryDescriptor scanout, source;
    IOMemoryMap mapping{&scanout, 16384};
    IOInterruptEventSource repairs;
    OSObject surface;
    Frame frame{&surface, &source, 0, 16384, 128, 32, 16, NGP_BGRX8888};
    std::atomic<unsigned> cpuCopies{0}, latches{0}, retirements{0};

    IOReturn modeFor(task_t task, NGPMode &out)
    {
        return native_gop_handoff_call(NGP_METHOD_MODE, task, nullptr, 0, &out, sizeof(out));
    }
    IOReturn waitFor(task_t task, uint64_t timeout, NGPSwap &out)
    {
        const NGPWait wait{timeout};
        return native_gop_handoff_call(NGP_METHOD_WAIT_SWAP, task, &wait, sizeof(wait), &out, sizeof(out));
    }
    IOReturn complete(task_t task, uint64_t sequence, uint32_t status = 0)
    {
        const NGPComplete done{sequence, status, 0};
        return native_gop_handoff_call(NGP_METHOD_COMPLETE_SWAP, task, &done, sizeof(done), nullptr, 0);
    }
    void connect()
    {
        NGPMode out{};
        CHECK(modeFor(&owner, out) == kIOReturnSuccess);
        CHECK(out.version == NGP_VERSION && out.width == 32 && out.height == 16 && out.stride == 128 && out.bytes == 2048);
        NGPSwap swap{};
        CHECK(waitFor(&owner, 0, swap) == kIOReturnTimeout);
    }
    auto worker(bool bootBack = false)
    {
        return std::async(std::launch::async, [this, bootBack] {
            const Result outcome = present(&mapping, frame);
            if (outcome == Result::stopped)
                return outcome;
            if (outcome != Result::gpu) {
                ++cpuCopies;
                countFallback(&mapping, outcome);
            }
            if (bootBack) ++latches;
            ++retirements;
            return outcome;
        });
    }
    NGPSwap next()
    {
        NGPSwap swap{};
        CHECK(waitFor(&owner, 500, swap) == kIOReturnSuccess);
        CHECK(swap.address == 0x4000 && swap.bytes == 16384 && swap.stride == 128 && swap.width == 32 &&
              swap.height == 16 && swap.format == NGP_BGRX8888 && swap.sequence && swap.reserved);
        return swap;
    }
};

int main()
{
    Fixture f;
    CHECK(native_kext_start(nullptr, nullptr) == KERN_SUCCESS && registeredOid);
    NGPMode mode{};
    taskInCall = &f.owner;
    CHECK(f.modeFor(&f.owner, mode) == kIOReturnNotReady && !native_gop_handoff_memory());
    CHECK(activate(&f.mapping, {NGP_VERSION, NGP_BGRX8888, 32, 16, 128, 2048}, &f.repairs));
    CHECK(f.mapping.refs == 2 && f.repairs.refs == 2);
    CHECK(!native_gop_handoff_memory());
    CHECK(f.worker().get() == Result::noClient && f.cpuCopies == 1 && f.retirements == 1);
    CHECK(native_gop_handoff_call(NGP_METHOD_MODE, &f.owner, nullptr, 1, &mode, sizeof(mode)) == kIOReturnBadArgument);
    CHECK(native_gop_handoff_call(NGP_METHOD_PRESENT, &f.owner, nullptr, 0, nullptr, 0) == kIOReturnUnsupported);

    f.connect();
    CHECK(f.owner.refs == 2 && f.modeFor(&f.stranger, mode) == kIOReturnExclusiveAccess);
    auto *targetMemory = native_gop_handoff_memory();
    CHECK(targetMemory == &f.scanout && f.scanout.refs == 3);
    targetMemory->release();
    taskInCall = &f.stranger;
    CHECK(!native_gop_handoff_memory());
    NGPSwap rejected{};
    CHECK(f.waitFor(&f.stranger, 0, rejected) == kIOReturnNotReady);

    // A boot-buffer flip and the family's retirement follow completion.
    auto gpu = f.worker(true);
    const auto first = f.next();
    CHECK(f.source.pins == 1 && f.source.maps == 1 && f.surface.refs == 2);
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnBusy);
    CHECK(f.complete(&f.stranger, first.sequence) == kIOReturnNotFound);
    CHECK(f.complete(&f.owner, first.sequence + 1) == kIOReturnNotFound);
    CHECK(f.latches == 0 && f.retirements == 1 && gpu.wait_for(0ms) == std::future_status::timeout);
    CHECK(f.complete(&f.owner, first.sequence) == kIOReturnSuccess);
    CHECK(gpu.get() == Result::gpu && f.latches == 1 && f.retirements == 2 && f.cpuCopies == 1);
    CHECK(f.complete(&f.owner, first.sequence) == kIOReturnNotFound);

    auto error = f.worker(true);
    const auto second = f.next();
    CHECK(second.sequence > first.sequence && second.reserved == first.reserved && f.source.maps == 1);
    CHECK(f.complete(&f.owner, second.sequence, 123) == kIOReturnSuccess);
    CHECK(error.get() == Result::clientError && f.cpuCopies == 2 && f.latches == 2 && f.retirements == 3);

    auto timeout = f.worker(true);
    const auto third = f.next();
    CHECK(timeout.wait_for(500ms) == std::future_status::ready);
    CHECK(timeout.get() == Result::timeout && f.cpuCopies == 3 && f.latches == 3 && f.retirements == 4);
    CHECK(f.worker().get() == Result::quarantined && f.cpuCopies == 4);
    CHECK(f.complete(&f.owner, third.sequence) == kIOReturnNotFound && f.repairs.interrupts == 1);
    CHECK(needsRepair(&f.mapping, false) && needsRepair(&f.mapping, true) && !needsRepair(&f.mapping, false));
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    CHECK(f.worker().get() == Result::timeout && f.cpuCopies == 5);

    // Map failures and mappings that finish after expiry both fall back.
    IOMemoryDescriptor fresh;
    f.frame.memory = &fresh;
    fresh.rejectMap = true;
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    auto failedMap = f.worker();
    CHECK(f.waitFor(&f.owner, 500, rejected) == kIOReturnNoMemory);
    CHECK(failedMap.get() == Result::mapError && fresh.pins == 0 && fresh.refs == 1);
    CHECK(f.worker().get() == Result::noClient);
    fresh.rejectMap = false;
    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    auto slowMap = f.worker();
    fresh.beforeMap = [&] { slowMap.wait(); };
    CHECK(f.waitFor(&f.owner, 500, rejected) == kIOReturnTimeout);
    CHECK(slowMap.get() == Result::timeout && fresh.pins == 0 && fresh.refs == 1);
    fresh.beforeMap = {};

    CHECK(f.waitFor(&f.owner, 0, rejected) == kIOReturnTimeout);
    auto closed = f.worker();
    const auto disconnected = f.next();
    native_gop_handoff_closed(&f.owner);
    CHECK(closed.get() == Result::disconnected && f.owner.refs == 1 && f.source.pins == 0 && fresh.pins == 0);
    CHECK(f.complete(&f.owner, disconnected.sequence) == kIOReturnNotFound);

    f.connect();
    f.frame.memory = nullptr;
    CHECK(f.worker().get() == Result::incompatible);
    f.frame.memory = &fresh;
    auto stopping = f.worker();
    const auto last = f.next();
    const auto retired = f.retirements.load();
    deactivate(&f.mapping);
    CHECK(stopping.get() == Result::stopped && f.retirements == retired && f.latches == 3);
    CHECK(f.complete(&f.owner, last.sequence) == kIOReturnNotFound && f.modeFor(&f.owner, mode) == kIOReturnNotReady);
    CHECK(f.mapping.refs == 1 && f.repairs.refs == 1 && f.surface.refs == 1 &&
          f.owner.refs == 1 && f.source.pins == 0 && fresh.pins == 0);

    CHECK(mappedBytes(49152, 16384, 128, 128, 16, PAGE_MASK) == 32768);
    CHECK(mappedBytes(2048, 0, 128, 128, 16, PAGE_MASK) == 2048);
    CHECK(!mappedBytes(49152, 4, 128, 128, 16, PAGE_MASK));
    CHECK(!mappedBytes(16384, 0, 1024, 1024, 17, PAGE_MASK));
    CHECK(!mappedBytes(16384, 0, 127, 128, 16, PAGE_MASK));

    sysctl_req report;
    CHECK(registeredOid->oid_handler(registeredOid, nullptr, 0, &report) == 0);
    for (const char *field : {"offered=8", "gpu_frames=1", "cpu_fallbacks=10", "no_client=2", "incompatible=1", "map_error=1",
                              "client_error=1", "cpu_timeout=3", "disconnected=1", "quarantined=1",
                              "timeouts=3", "late=1", "completions=2", "mean_ms=", "max_ms=", "p50_ms="})
        CHECK(report.value.find(field) != std::string::npos);
    Stats latency;
    for (uint64_t i = 1; i <= 257; ++i)
        latency.completed(i, i % 2 == 0);
    CHECK(latency.completions == 257 && latency.gpuFrames == 128 && latency.totalNs == 33153 &&
          latency.maxNs == 257 && latency.p50() == 129);
    CHECK(native_kext_stop(nullptr, nullptr) == KERN_SUCCESS && !registeredOid);
    std::printf("GOP GPU presenter: %u checks passed\n", checks);
}
