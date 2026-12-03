// SPDX-License-Identifier: GPL-2.0-or-later
#include "GopSwapInfo.h"

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {
struct SwapInfo {
    uint32_t id, padding;
    uint64_t words[5];
};
static_assert(sizeof(SwapInfo) == 48);
constexpr unsigned kRingSize = 6;
constexpr unsigned kCapacity = kRingSize - 1;
constexpr uint64_t kPeriod = 8'333'333;

using Display = std::array<uint16_t, 9120 / sizeof(uint16_t)>;
static_assert(sizeof(Display) == 9120);

SwapInfo info(uint32_t id)
{
    return {id, 0, {id * kPeriod, 0, id * 13ull, id ^ 0xa5a5u, 0}};
}

// Exercise the same hold-word and ring operations as the two gated hooks.
// The completion count is independent of notification delivery.
template <unsigned ABI>
struct Framebuffer {
    Display display{};
    gopswapinfo::Ring<SwapInfo, kRingSize> ring{};
    bool enabled = true;
    bool powered = true;
    unsigned completed = 0, held = 0, dropped = 0, flushed = 0;
    std::vector<SwapInfo> dispatched;

    void flush()
    {
        flushed += ring.flush([this](const SwapInfo *blob) { dispatched.push_back(*blob); });
    }

    void power(bool on)
    {
        if (powered == on)
            return;
        powered = on;
        if (gopswapinfo::setHeld<ABI>(display.data(), enabled, !on) && on)
            flush();
    }

    void complete(uint32_t id)
    {
        ++completed;
        auto *blob = ring.next();
        *blob = info(id);
        if (gopswapinfo::held<ABI>(display.data())) {
            ++held;
            dropped += ring.hold();
            return;
        }
        flush();
        dispatched.push_back(*blob);
    }
};

template <unsigned ABI, unsigned Offset>
void shortHold()
{
    static_assert(gopswapinfo::kHoldsABI(ABI));
    static_assert(gopswapinfo::kSwapInfoHeld(ABI) == Offset);
    constexpr unsigned kHoldWord = Offset / sizeof(uint16_t);
    Framebuffer<ABI> fb;
    fb.display.fill(0x7c3e);
    auto expected = fb.display;
    assert(gopswapinfo::setHeld<ABI>(fb.display.data(), true, false));
    expected[kHoldWord] = 0;
    assert(fb.display == expected);
    fb.complete(1);
    fb.power(false);
    expected[kHoldWord] = 1;
    assert(fb.display == expected);
    fb.complete(2);
    fb.complete(3);
    fb.power(false);
    assert(fb.completed == 3 && fb.held == 2 && fb.dispatched.size() == 1 && fb.flushed == 0);
    fb.power(true);
    expected[kHoldWord] = 0;
    assert(fb.display == expected && fb.completed == 3);
    assert(fb.dispatched.size() == 3 && fb.flushed == 2 && fb.dropped == 0);
    assert(fb.dispatched[1].id == 2 && fb.dispatched[2].id == 3);
    fb.power(true);
    fb.power(false);
    fb.power(true);   // empty hold and repeated edges have nothing to replay
    fb.complete(4);
    assert(fb.dispatched.size() == 4 && fb.dispatched[3].id == 4 && fb.flushed == 2);
}

template <unsigned ABI>
void longHold()
{
    Framebuffer<ABI> fb;
    constexpr unsigned kDarkCompletions = 6 * 60 * 60 * 120;
    fb.complete(1);
    fb.power(false);
    for (unsigned n = 0; n < kDarkCompletions; ++n)
        fb.complete(n + 2);
    assert(fb.completed == kDarkCompletions + 1 && fb.held == kDarkCompletions);
    assert(fb.dropped == kDarkCompletions - kCapacity && fb.dispatched.size() == 1);
    fb.power(true);   // replay completes before any new swap
    assert(fb.flushed == kCapacity && fb.dispatched.size() == kCapacity + 1);
    assert(fb.dispatched[1].id == kDarkCompletions + 2 - kCapacity);
    fb.complete(kDarkCompletions + 2);
    assert(fb.dispatched.size() == kCapacity + 2 && fb.flushed == kCapacity);
    for (unsigned i = 2; i < fb.dispatched.size(); ++i) {
        assert(fb.dispatched[i].id == fb.dispatched[i - 1].id + 1);
        assert(fb.dispatched[i].words[0] - fb.dispatched[i - 1].words[0] == kPeriod);
    }
    fb.power(false);
    fb.complete(kDarkCompletions + 3);
    fb.power(true);
    assert(fb.flushed == kCapacity + 1 && fb.dispatched.back().id == kDarkCompletions + 3);
    std::printf("  ABI %u six-hour hold: %u completions, %u discarded, %u replayed at first wake\n",
                ABI, kDarkCompletions, fb.dropped, kCapacity);
}

template <unsigned ABI>
void killSwitch()
{
    Framebuffer<ABI> fb;
    fb.enabled = false;
    const auto original = fb.display;
    std::array<SwapInfo, 20> legacy{};
    for (unsigned i = 0; i < legacy.size(); ++i) {
        if (i == 2 || i == 13)
            fb.power(false);
        if (i == 9 || i == 18)
            fb.power(true);
        // Before the change, the zero hold word sent the current blob on
        // every completion and left both indices at zero.
        legacy[i] = info(i + 1);
        fb.complete(i + 1);
        assert(fb.dispatched.size() == i + 1);
        assert(fb.display == original);
    }
    assert(fb.held == 0 && fb.flushed == 0 && fb.dropped == 0);
    assert(std::memcmp(fb.dispatched.data(), legacy.data(), sizeof(legacy)) == 0);
}

void incompatibleAbi()
{
    static_assert(!gopswapinfo::kHoldsABI(3));
    Framebuffer<3> fb;
    fb.display.fill(0x93e7);   // a nonzero family word must never be treated as hold
    const auto original = fb.display;
    fb.power(false);
    assert(fb.display == original);
    fb.complete(1);
    fb.power(true);
    assert(fb.display == original);
    assert(fb.held == 0 && fb.flushed == 0 && fb.dispatched.size() == 1);
}
}  // namespace

int main()
{
    shortHold<1, 7634>();
    shortHold<2, 9114>();
    longHold<1>();
    longHold<2>();
    killSwitch<1>();
    killSwitch<2>();
    incompatibleAbi();
    std::puts("gop_swapinfo_hold_host: 7 cases passed");
}
