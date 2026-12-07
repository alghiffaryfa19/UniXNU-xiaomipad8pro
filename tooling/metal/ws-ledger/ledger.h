// SPDX-License-Identifier: MIT
#pragma once

#include "schema.h"
#include <algorithm>
#include <atomic>
#include <ostream>

namespace ws_ledger {

// Multiple producers, one consumer. Keep this storage for one phase and retire
// producers before destroying it. Each reservation, including a preempted one,
// owns its slot until the consumer releases that generation.
template<std::size_t Capacity = max_slots> class Ring {
    static_assert(Capacity >= 2 && Capacity <= max_slots && std::has_single_bit(Capacity));
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

    struct Slot {
        std::atomic<std::uint64_t> generation{};
        Record record;
    };
    static_assert(sizeof(Slot) == slot_bytes);
    std::array<Slot, Capacity> slots_{};
    alignas(64) std::atomic<std::uint64_t> tail_{0};
    alignas(64) std::uint64_t head_ = 0; // Consumer only.
    alignas(64) std::atomic<std::uint64_t> dropped_{0};

public:
    Ring() {
        for (std::size_t i = 0; i < Capacity; ++i)
            slots_[i].generation.store(i, std::memory_order_relaxed);
    }

    bool push(const Record &record) {
        auto pos = tail_.load(std::memory_order_relaxed);
        // Bound contention retries as well as storage. Both forms of loss count.
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            auto &slot = slots_[pos & (Capacity - 1)];
            if (slot.generation.load(std::memory_order_acquire) != pos) {
                const auto next = tail_.load(std::memory_order_relaxed);
                if (next == pos)
                    break;
                pos = next;
                continue;
            }
            if (tail_.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
                slot.record = record;
                slot.generation.store(pos + 1, std::memory_order_release);
                return true;
            }
        }
        dropped_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }

    bool pop(FileSlot &out) {
        auto &slot = slots_[head_ & (Capacity - 1)];
        if (slot.generation.load(std::memory_order_acquire) != head_ + 1)
            return false;
        out = {head_, slot.record};
        slot.generation.store(head_ + Capacity, std::memory_order_release);
        ++head_;
        return true;
    }

    // Final accounting requires producer quiescence.
    std::uint64_t accepted() const { return tail_.load(std::memory_order_relaxed); }
    std::uint64_t dropped() const { return dropped_.load(std::memory_order_relaxed); }
};

// Latch the sink once at a recording boundary. Build diagnostic payloads only
// inside the callable. The default sink is null and the false specialization
// compiles out the hook entirely, including the sink check.
template<bool Instrumented = true, std::size_t Capacity = max_slots, class Build>
bool record(Ring<Capacity> *sink, Build &&build) {
    if constexpr (Instrumented) {
        if (sink)
            return sink->push(build());
    }
    return false;
}

// Drain on a non-producer thread to a fresh seekable binary stream at offset 0,
// with this writer as the only consumer. Finish after all producers have stopped.
class CaptureWriter {
    std::ostream &stream_;
    Header header_;
    std::uint64_t limit_;
    std::uint64_t drained_ = 0;
    bool finished_ = false;

    template<class T> void write(const T &item) {
        stream_.write(reinterpret_cast<const char *>(&item), sizeof(item));
    }

public:
    static constexpr auto max_records = (phase_bytes - sizeof(Header)) / sizeof(FileSlot);

    CaptureWriter(std::ostream &stream, Header header, std::uint64_t limit = max_records)
        : stream_(stream), header_(header), limit_(std::min<std::uint64_t>(limit, max_records)) {
        header_.flags = 0;
        header_.end_ns = header_.records = header_.attempted = header_.dropped =
            header_.omitted = header_.saturated = 0;
        write(header_);
    }

    template<std::size_t Capacity> bool drain(Ring<Capacity> &ring) {
        if (finished_)
            return false;
        FileSlot slot;
        while (stream_ && ring.pop(slot)) {
            if (slot.sequence.get() != drained_)
                return false;
            if (drained_++ < limit_)
                write(slot);
        }
        return stream_.good();
    }

    template<std::size_t Capacity>
    bool finish(Ring<Capacity> &ring, std::uint64_t end_ns, std::uint64_t saturations = 0) {
        if (end_ns < header_.begin_ns.get() || !drain(ring) || drained_ != ring.accepted())
            return false;
        const auto stored = std::min(drained_, limit_);
        header_.records = stored;
        header_.omitted = drained_ - stored;
        header_.dropped = ring.dropped();
        header_.attempted = drained_ + header_.dropped.get();
        header_.saturated = saturations;
        header_.end_ns = end_ns;
        header_.flags = finalized | (header_.omitted.get() ? capped : 0);
        stream_.seekp(0);
        write(header_);
        stream_.flush();
        finished_ = true;
        return stream_.good();
    }
};

struct FenceKey {
    std::uint64_t epoch = 0;
    std::uint32_t value = 0;
    std::uint32_t wrap = 0;
    friend bool operator==(const FenceKey &, const FenceKey &) = default;
};

// One tracker per client/queue era. Feed successful new submissions in native
// order even when no record is emitted. Failed/empty submits and asynchronous
// completion observations leave the tracker alone. Save the returned key with
// the submission for use at completion. Zero is reserved by the native ABI.
class FenceSequence {
    FenceKey last_;
public:
    explicit FenceSequence(std::uint64_t epoch) : last_{epoch, 0, 0} {}
    FenceKey last() const { return last_; }
    bool advance(std::uint32_t value) {
        const std::uint32_t distance = value - last_.value;
        if (!last_.epoch || !value || (last_.value && (!distance || distance >= (1u << 31))))
            return false;
        if (last_.value && value < last_.value) {
            if (last_.wrap == UINT32_MAX)
                return false;
            ++last_.wrap;
        }
        last_.value = value;
        return true;
    }
};

constexpr std::uint32_t chunk_count(std::uint32_t ib_count) {
    return ib_count / native_max_ibs + (ib_count % native_max_ibs != 0);
}

} // namespace ws_ledger
