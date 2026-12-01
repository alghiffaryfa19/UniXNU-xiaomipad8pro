// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

namespace pianodisplay {

// Cause of a completed display fence wait, returned by the GPU platform calls.
enum class FenceWake : uint32_t { Ready, Event, Slice };

struct Fence {
  uint64_t reset = 0, producer = 0;
  uint32_t resetFloor = 0, issued = 0, completed = 0;

  static constexpr bool later(uint32_t value, uint32_t floor)
  {
    const uint32_t delta = value - floor;
    return delta && delta < 0x80000000u;
  }

  constexpr bool fresh() const
  {
    return reset && !(reset & 1u) && (producer >> 63) && issued &&
           later(issued, resetFloor) && later(issued, uint32_t(producer));
  }

  constexpr bool covers(const Fence &target) const
  {
    return fresh() && target.fresh() && reset == target.reset && producer == target.producer &&
           (issued == target.issued || later(issued, target.issued)) &&
           (completed == target.issued || later(completed, target.issued)) &&
           (completed == issued || later(issued, completed));
  }
};

// Changes are serialized by the GPU service's connection lock. Readers can
// compare one atomic token across a sample, including a close/reopen cycle.
struct ProducerEpoch {
  uint64_t token = 0;
  uint32_t connections = 0;

  void change(bool opened, uint32_t floor)
  {
    if (opened) ++connections;
    else --connections;
    const uint64_t epoch = (read() >> 32) & 0x7fffffffu;
    const uint64_t next = epoch < 0x7fffffffu ? epoch + 1 : epoch;
    const uint64_t active = connections && next < 0x7fffffffu ? 1ull << 63 : 0;
    __atomic_store_n(&token, active | (next << 32) | floor, __ATOMIC_RELEASE);
  }

  uint64_t read() const { return __atomic_load_n(&token, __ATOMIC_ACQUIRE); }
};

// Reset and replay repair the ring's numeric completion counter. Publish a
// closed epoch before either operation, and exclude every fence assigned
// before submissions reopen, including every replayed fence.
struct Epoch {
  uint64_t serial = 2;
  uint32_t floor = 0;

  void beginReset() { __atomic_fetch_or(&serial, 1, __ATOMIC_ACQ_REL); }
  void endReset(uint32_t last)
  {
    __atomic_store_n(&floor, last, __ATOMIC_RELAXED);
    __atomic_add_fetch(&serial, 1, __ATOMIC_RELEASE);
  }
  uint64_t read() const { return __atomic_load_n(&serial, __ATOMIC_ACQUIRE); }
  uint32_t readFloor() const { return __atomic_load_n(&floor, __ATOMIC_RELAXED); }
};

}  // namespace pianodisplay
