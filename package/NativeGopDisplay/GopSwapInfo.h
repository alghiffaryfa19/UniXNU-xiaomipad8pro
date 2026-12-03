// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

namespace gopswapinfo {

inline constexpr bool kHoldsABI(unsigned abi) { return abi == 1 || abi == 2; }

// AppleParavirtDisplay's u16 in the base class's tail padding. The mac17j
// layout shifts the tail by 1480 bytes, keeping the slot six bytes from the end.
inline constexpr unsigned kSwapInfoHeld(unsigned abi)
{
    return abi == 1 ? 7634 : abi == 2 ? 9114 : 0;
}

template <unsigned ABI>
inline bool held(void *display)
{
    if constexpr (kHoldsABI(ABI))
        return *reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(display) + kSwapInfoHeld(ABI)) != 0;
    return false;
}

template <unsigned ABI>
inline bool setHeld(void *display, bool enabled, bool hold)
{
    if constexpr (kHoldsABI(ABI)) {
        if (enabled) {
            *reinterpret_cast<uint16_t *>(static_cast<uint8_t *>(display) + kSwapInfoHeld(ABI)) = hold;
            return true;
        }
    }
    return false;
}

// Accessed only under the framebuffer gate. Reserve one slot so read == write
// always means empty, including when completions keep arriving while dark.
template <typename Info, unsigned Size>
struct Ring {
    static_assert(Size > 1);
    Info entries[Size];
    unsigned read = 0, write = 0;

    Info *next() { return &entries[write]; }

    bool hold()
    {
        write = (write + 1) % Size;
        if (read != write)
            return false;
        read = (read + 1) % Size;
        return true;   // discard the oldest record
    }

    template <typename Dispatch>
    unsigned flush(Dispatch dispatch)
    {
        unsigned count = 0;
        while (read != write) {
            Info *info = &entries[read];
            read = (read + 1) % Size;
            dispatch(info);
            ++count;
        }
        return count;
    }
};

}  // namespace gopswapinfo
