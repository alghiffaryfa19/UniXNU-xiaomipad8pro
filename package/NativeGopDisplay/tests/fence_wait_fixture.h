// SPDX-License-Identifier: GPL-2.0-or-later
#include "../GopFence.h"
#include "../../include/PianoDisplayProducer.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>

using IOReturn = int;
using event_t = void *;
using pianodisplay::FenceWake;
constexpr IOReturn kIOReturnSuccess = 0, kIOReturnTimeout = 1, kIOReturnUnsupported = 2;
constexpr int THREAD_UNINT = 0, TIMEOUT_URGENCY_SYS_CRITICAL = 1, TIMEOUT_URGENCY_LEEWAY = 2, THREAD_WAITING = 3;
constexpr auto THREAD_CONTINUE_NULL = nullptr;
static uint64_t now;
static unsigned pollSleeps;
static uint32_t gGpuFenceWatch = 1;
static uint64_t gGpuWatchWakes, gGpuWatchTimeouts;

static uint64_t mach_absolute_time() { return now; }
static void absolutetime_to_nanoseconds(uint64_t time, uint64_t *ns) { *ns = time; }
static void IOSleep(unsigned ms) { now += uint64_t(ms) * gopfence::kPollNs; ++pollSleeps; }
static int assert_wait_timeout_with_leeway(event_t, int, int, uint32_t ns, int, int)
{
    now += ns;
    ++pollSleeps;
    return THREAD_WAITING;
}
static void thread_block(decltype(THREAD_CONTINUE_NULL)) {}
static void IOLockLock(void *) {}
static void IOLockUnlock(void *) {}

struct IOService {
    uint64_t completesAt;
    bool irq = true, watch = true, event = true;
    unsigned watches = 0, events = 0;
    uint64_t longestSlice = 0;

    IOReturn callPlatformFunction(const char *name, bool, void *arg1, void *arg2, void *arg3, void *)
    {
        if (std::strcmp(name, "fences") == 0) {
            *static_cast<uint32_t *>(arg1) = 7;
            *static_cast<uint32_t *>(arg2) = now >= completesAt ? 7 : 6;
            return kIOReturnSuccess;
        }
        const bool targeted = std::strcmp(name, "native-adreno-display-fence-watch") == 0;
        if (!targeted)
            assert(std::strcmp(name, "event") == 0);
        if (!arg1)
            return event ? kIOReturnSuccess : kIOReturnUnsupported;
        assert(*static_cast<uint32_t *>(arg1) == 7);
        if (targeted)
            ++watches;
        else
            ++events;
        if (!(targeted ? watch : event))
            return kIOReturnUnsupported;
        const uint64_t slice = *static_cast<uint64_t *>(arg2);
        longestSlice = std::max(longestSlice, slice);
        if (irq && completesAt < now + slice) {
            now = completesAt;
            if (arg3)
                *static_cast<FenceWake *>(arg3) = FenceWake::Event;
            return kIOReturnSuccess;
        }
        now += slice;
        if (now < completesAt)
            return kIOReturnTimeout;
        if (arg3)
            *static_cast<FenceWake *>(arg3) = FenceWake::Slice;
        return kIOReturnSuccess;
    }
};

struct NativeGopDisplay {
    IOService *fGpu;
    uint32_t fGpuFencePollMode = gopfence::Deadline, fGpuFenceWaitMs = 1000;
    bool fExternal = false, fLateBoostRegistered = false;
    const char *fGpuFenceSymbol = "fences", *fGpuFenceEventSymbol = "event";
    void *fCopyLock = nullptr;
    struct FencePollTiming {
        uint64_t waits = 0, sleeps = 0, sleepNs = 0, lateSleeps = 0;
    } fFencePollTiming[2]{};
    uint64_t fGpuWaits = 0, fGpuWaitNs = 0, fGpuWaitMaxNs = 0, fGpuTimeouts = 0, fGpuEventWakes = 0, fGpuSliceWakes = 0;

    void lateBoost(IOService *, uint64_t, bool) {}
    bool waitGpuFence(uint32_t fence, bool *answered);
};

int main()
{
    constexpr uint64_t ms = gopfence::kPollNs;
    unsigned failures = 0;
    const auto check = [&](bool condition, const char *description) {
        if (!condition) {
            std::fprintf(stderr, "FAIL: %s\n", description);
            ++failures;
        }
    };
    const auto run = [&](IOService &gpu) {
        now = pollSleeps = 0;
        NativeGopDisplay display{&gpu};
        bool answered = false;
        check(display.waitGpuFence(7, &answered) && answered, "worker observes the fence retirement");
        return display;
    };

    IOService watched{3 * ms + ms / 4};
    const auto irq = run(watched);
    check(watched.watches == 4 && watched.longestSlice == ms, "default targeted wait uses 1 ms safety slices");
    check(now == watched.completesAt && pollSleeps == 0 && watched.events == 0, "IRQ releases the worker immediately");
    check(irq.fGpuEventWakes == 1 && irq.fGpuSliceWakes == 0, "only the completion wake counts after three empty slices");

    IOService missed{ms / 4, false};
    const auto fallback = run(missed);
    check(now == ms && fallback.fGpuEventWakes == 0 && fallback.fGpuSliceWakes == 1,
          "a missed IRQ is found by the first 1 ms slice and counted there");

    IOService shared{2 * ms + ms / 4, true, false};
    const auto sharedIrq = run(shared);
    check(shared.watches == 1 && shared.events == 3 && now == shared.completesAt && pollSleeps == 0 &&
          sharedIrq.fGpuEventWakes == 1 && sharedIrq.fGpuSliceWakes == 0, "shared event takes over when the watch is refused");

    IOService legacy{ms / 4, false, false, false};
    const auto polled = run(legacy);
    check(now == ms && pollSleeps == 1 && polled.fGpuEventWakes == 0 && polled.fGpuSliceWakes == 1,
          "older providers retain the poll fallback");

    IOService ready{0};
    const auto already = run(ready);
    check(now == 0 && ready.watches == 0 && already.fGpuEventWakes == 0 && already.fGpuSliceWakes == 0,
          "already retired fences need no wake");

    IOService pending{2 * ms};
    now = 0;
    NativeGopDisplay guarded{&pending};
    guarded.fGpuFenceWaitMs = 1;
    bool answered = false;
    check(!guarded.waitGpuFence(7, &answered) && answered && now == ms && guarded.fGpuTimeouts == 1 &&
          guarded.fGpuEventWakes == 0 && guarded.fGpuSliceWakes == 0, "hang guard does not count an unfinished fence as retired");

    if (!failures)
        std::puts("GOP fence wait: 6 cases passed");
    return failures ? 1 : 0;
}
