// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "NativeGOPWire.h"

namespace gopgpu {

constexpr uint32_t kOfferTimeoutMs = 50;
constexpr uint32_t kMaxWaitMs = 1000;

enum class Result : unsigned {
    pending, gpu, inactive, stopped,
    noClient, incompatible, mapError, clientError, timeout, disconnected, quarantined, count
};
constexpr unsigned kFirstFallback = unsigned(Result::noClient);
constexpr unsigned kResultCount = unsigned(Result::count);

enum class Stage { offered, mapping, delivered };

struct Request {
    uint64_t sequence = 0;
    uint64_t began = 0;
    uint64_t deadline = 0;
    Stage stage = Stage::offered;
    Result result = Result::pending;
};

// One slot shared by the display worker and a WAIT/COMPLETE client. The caller
// serializes the transitions. The worker owns the request until it observes
// the outcome. A mapping in progress must revalidate the sequence before delivery.
struct Handoff {
    Request *pending = nullptr;
    uint64_t sequence = 0;
    uint64_t stale = 0;
    bool armed = false;

    bool offer(Request &request, uint64_t began, uint64_t deadline)
    {
        if (!armed || stale || pending)
            return false;
        if (++sequence == 0)
            ++sequence;
        request = {sequence, began, deadline};
        pending = &request;
        return true;
    }
    bool matches(uint64_t seq, Stage stage) const
    {
        return pending && pending->sequence == seq && pending->stage == stage;
    }
    void finish(Result result)
    {
        if (pending) {
            pending->result = result;
            pending = nullptr;
        }
    }
    bool expire(uint64_t now)
    {
        if (!pending || now < pending->deadline)
            return false;
        // V1 has no GPU cancellation. After delivering a mapping, pause new
        // offers until the expired writer acknowledges retirement or closes.
        if (pending->stage == Stage::delivered)
            stale = pending->sequence;
        armed = false;
        finish(Result::timeout);
        return true;
    }
    void disconnect()
    {
        armed = false;
        stale = 0;
        finish(Result::disconnected);
    }
    void stop()
    {
        armed = false;
        stale = 0;
        finish(Result::stopped);
    }
};

// Full copies expose a page-aligned, linear source. V1 has no offset,
// rectangle, blending or scaling fields.
inline uint64_t mappedBytes(uint64_t available, uint64_t offset, uint64_t stride,
                            uint64_t row, uint64_t height, uint64_t pageMask)
{
    if ((offset & pageMask) || offset > available || stride < row || !row || !height)
        return 0;
    // The VM map and the userspace import cover the final, partial VM page.
    const uint64_t bytes = available - offset;
    return bytes <= UINT64_MAX - pageMask && height <= bytes / stride ? bytes : 0;
}

struct Stats {
    static constexpr unsigned kSamples = 256;
    uint64_t offered = 0;
    uint64_t gpuFrames = 0;
    uint64_t fallbacks[kResultCount] = {};
    uint64_t timeouts = 0;
    uint64_t late = 0;
    uint64_t completions = 0;
    uint64_t totalNs = 0;
    uint64_t maxNs = 0;
    uint64_t samples[kSamples] = {};

    void completed(uint64_t ns, bool success)
    {
        samples[completions % kSamples] = ns;
        ++completions;
        gpuFrames += success;
        totalNs += ns;
        if (ns > maxNs)
            maxNs = ns;
    }
    // Lower median of the latest kSamples accepted completions.
    uint64_t p50()
    {
        const unsigned count = completions < kSamples ? unsigned(completions) : kSamples;
        if (!count)
            return 0;
        for (unsigned i = 1; i < count; ++i) {
            const uint64_t value = samples[i];
            unsigned j = i;
            while (j && samples[j - 1] > value) {
                samples[j] = samples[j - 1];
                --j;
            }
            samples[j] = value;
        }
        return samples[(count - 1) / 2];
    }
};

} // namespace gopgpu
