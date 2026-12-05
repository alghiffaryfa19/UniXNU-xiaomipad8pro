// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>
typedef struct PianoSpmiWords {
    volatile uint32_t owner;           // 0 free, else the holder's tag
    volatile uint32_t depth;           // the holder's nesting
    volatile uint64_t holder;          // the holding thread
    // every kext's counts (the holder's to change)
    volatile uint32_t takes, contended, nested, taken_over;
    volatile uint32_t wait_max_us, hold_max_us, last_waiter, last_holder;   // last_*: the latest wait, who waited for whom
    volatile uint64_t wait_total_us;
} PianoSpmiWords;
