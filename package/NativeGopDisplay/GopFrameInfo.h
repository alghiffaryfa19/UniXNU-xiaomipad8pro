// SPDX-License-Identifier: GPL-2.0-or-later
// Frame info for CoreAnimation's heartbeat (native-gop-display-frame-info=1|2, default 0: off; docs/drivers/native-gop-display.md).
//
// Decoded on 27.3 (QuartzCore 1223.20.4): WindowServer's heartbeat on this display is two CADisplayTimers (IOMFBServer's timer
// branch). Each tick calls IOMFBDisplay::timing_reference and CADisplayTimerAlignPhase, then renders. The reference is fed by one
// function only, IOMFBDisplay::add_timing, called from IOMFBServer::frame_info_callback with a swap's Presentation_time (or a
// nonzero Vbl_FrameTime). add_timing drops a time later than now, counts whole periods since the previous time, publishes time and
// count, and averages the measured period when it is within 1/16 of the mode's. Without a frame-info schema the callback is never
// registered: the timers free-run on the Mac clock at the mode's 120.0000 Hz against a panel at 119.9984 Hz (a beat of about ten
// minutes, in which a swap misses the next heartbeat for a third to a half of the time).
//
// So each new-surface flip reports the time the display worker saw its latch, moved by a phase:
//   phase <= 0: latch + phase (never after the latch);
//   phase > 0:  latch + phase - one period (the same point of the grid, one period back: a time in the future is refused).
// The heartbeat then sits `phase` after every latch, where the swap's completion is already visible to can_update_.
// A swap that was not flipped (copied, re-shown, undrawn) reports nothing, as before: no time is made up.
// The daily schema is Presentation_time and Presentation_delta (mask 3). gop-relbufinfo=1 adds Requested_presentation
// and uses classic async notifications on the same verified display path (see NOTICE).
#pragma once
#include <stdint.h>

namespace gopframeinfo {

constexpr uint32_t kCount = 2, kExtendedCount = 3, kSplit = 0x80000000u;
inline constexpr const char *kNames[kExtendedCount] = {"Presentation_time", "Presentation_delta", "Requested_presentation"};
enum : uint32_t { kOff = 0, kContinuous = 1, kAbsolute = 2 };   // the clock of the reported time
constexpr int32_t kPhaseDefaultUs = 500, kPhaseMinUs = -4000, kPhaseMaxUs = 4000;

constexpr bool validMode(uint32_t mode) { return mode <= kAbsolute; }
// machdep.native_gop_frame_info_send (root, 0|1; boot arg native-gop-display-frame-info-send, default 1), the same-boot control and
// the live kill switch: with 0 a flipped swap reports nothing, exactly like a swap that was not flipped (the schema stays
// published: WindowServer asked for it when it opened the display). Booted with 0, no time ever reaches add_timing and the timers
// free-run at the mode's 120.0000 Hz from their start phase, as without the arg: today's heartbeat. Set to 1, the next flipped
// swap's time locks them (add_timing counts whole periods since its last time). Set back to 0 after a lock, they keep the last
// reference and the averaged (panel) period, so they drift only slowly: that arm is not today's beat; the phase sysctl sweeps
// the heartbeat across the period instead.
constexpr bool validSend(int64_t value) { return value == 0 || value == 1; }
constexpr bool validPhaseUs(int64_t us) { return us >= kPhaseMinUs && us <= kPhaseMaxUs; }
// The internal panel's verified 120 Hz scanout, with completion at the worker's end (the latch).
constexpr bool enabled(uint32_t mode, unsigned abi, bool internal, uint32_t modeHz, uint32_t publishedHz, bool contract, bool flip,
                       bool deferred, bool hardwarePair)
{
    return mode != kOff && validMode(mode) && abi == 2 && internal && modeHz == 120 && publishedHz == 120 && contract && flip &&
           deferred && !hardwarePair;
}
constexpr unsigned keyCount(bool extended) { return extended ? kExtendedCount : kCount; }
constexpr uint32_t tags(bool extended) { return (1u << keyCount(extended)) - 1; }
constexpr bool validMask(uint32_t mask, bool extended = false) { return !(mask & ~(tags(extended) | kSplit)); }

// Selector 74 (supported_frame_info): the count, and the name at index.
inline bool enumerate(unsigned index, unsigned *count, char *name, unsigned *flags, bool extended = false)
{
    if (!count || !name || !flags)
        return false;
    *count = keyCount(extended);
    *flags = 0;
    for (unsigned i = 0; i < 64; ++i)
        name[i] = 0;
    if (index >= *count)
        return false;
    for (unsigned i = 0; kNames[index][i]; ++i)
        name[i] = kNames[index][i];
    return true;
}

// The time to report for a latch seen at `latch` (clock ticks), one refresh period of `period` ticks, a phase of `phase` ticks.
// Never after the latch; 0 (nothing to report) without a latch or when the result would not be a positive time.
constexpr uint64_t stamp(uint64_t latch, uint64_t period, int64_t phase)
{
    if (!latch || !period)
        return 0;
    const int64_t back = phase > 0 ? phase - int64_t(period) : phase;
    if (back > 0 || uint64_t(-back) >= latch)
        return 0;
    return latch - uint64_t(-back);
}

// The time the completing swap hands to notify_swap_done_gated: its stamp while sending, else 0 (nothing is sent for it).
constexpr uint64_t reported(bool send, uint64_t latch, uint64_t period, int64_t phase)
{
    return send ? stamp(latch, period, phase) : 0;
}

struct Packet {
    uint64_t args[2 + 2 * kExtendedCount] = {};
    unsigned count = 0;
};
// The type-3 async result: mask with the split bit, swap ID, then low/high words of each selected tag. No packet for a time that
// does not advance (the consumer counts periods between times).
inline Packet pack(uint32_t mask, uint32_t swap, uint64_t time, uint64_t previous, bool extended = false, uint64_t requested = 0)
{
    Packet p;
    const uint32_t selected = mask & tags(extended);
    if (!validMask(mask, extended) || !selected || !time || (previous && time <= previous))
        return p;
    p.args[0] = selected | kSplit;
    p.args[1] = swap;
    p.count = 2;
    const uint64_t times[] = {time, previous ? time - previous : 0, requested};
    for (unsigned bit = 0; bit < keyCount(extended); ++bit) {
        if (!(selected & (1u << bit)))
            continue;
        const uint64_t value = times[bit];
        p.args[p.count++] = uint32_t(value);
        p.args[p.count++] = uint32_t(value >> 32);
    }
    return p;
}

// Worker -> work loop (under the copy lock): the time of the job with this serial. Taken once, only by the swap that waited for it.
struct Completion {
    uint64_t serial = 0, time = 0, absoluteLatch = 0;
    uint64_t take(uint64_t expected, uint64_t *latch = nullptr)
    {
        const bool matches = expected && serial == expected;
        const uint64_t result = matches ? time : 0;
        if (latch)
            *latch = matches ? absoluteLatch : 0;
        serial = time = absoluteLatch = 0;
        return result;
    }
};
// Work loop: the completing swap's time until notify_swap_done_gated asks for it. Swap ID 0 is a valid ID.
struct Pending {
    uint32_t swap = 0;
    uint64_t time = 0, absoluteLatch = 0;
    uint64_t take(uint32_t expected, uint64_t *latch = nullptr)
    {
        const bool matches = swap == expected;
        const uint64_t result = matches ? time : 0;
        if (latch)
            *latch = matches ? absoluteLatch : 0;
        time = absoluteLatch = 0;
        return result;
    }
};
struct Stats {
    uint64_t queries = 0, masks = 0, badMasks = 0, stamped = 0, unstamped = 0, packets = 0, sendErrors = 0, notAdvancing = 0;
    uint64_t held = 0;   // latched swaps not reported because machdep.native_gop_frame_info_send was 0 (also in unstamped)
};

}  // namespace gopframeinfo
