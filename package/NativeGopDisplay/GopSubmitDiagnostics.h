// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gopsubmit {

// IOMFBSwapRec, not the family's finalized IOMFBSwapIORequest.
constexpr size_t idOffset(unsigned abi) { return abi == 2 ? 0xd8 : 0x98; }

inline uint32_t diagnosticID(const void *record, unsigned abi)
{
    uint32_t id;
    memcpy(&id, static_cast<const uint8_t *>(record) + idOffset(abi), sizeof id);
    return id;
}

// A collision replaces the older sample, but a miss must leave an unrelated
// sample available for its own PROGRAM. Contention drops diagnostics only.
class SubmitTimes {
    struct Sample {
        uint32_t id = 0;
        uint64_t time = 0;
    };
    static constexpr size_t kSlots = 16;
    Sample fSamples[kSlots] = {};
    bool fBusy = false;

    bool tryAcquire() { return !__atomic_exchange_n(&fBusy, true, __ATOMIC_ACQUIRE); }
    void release() { __atomic_store_n(&fBusy, false, __ATOMIC_RELEASE); }

public:
    void record(uint32_t id, uint64_t time)
    {
        if (!tryAcquire())
            return;
        fSamples[id % kSlots] = {id, time};
        release();
    }

private:
    uint64_t read(uint32_t id, bool consume)
    {
        if (!tryAcquire())
            return 0;
        Sample &sample = fSamples[id % kSlots];
        uint64_t time = 0;
        if (sample.id == id) {
            time = sample.time;
            if (consume)
                sample.time = 0;
        }
        release();
        return time;
    }

public:
    uint64_t take(uint32_t id) { return read(id, true); }
    uint64_t peek(uint32_t id) { return read(id, false); }
};

} // namespace gopsubmit
