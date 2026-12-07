// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "frametime_stats.h"

// machdep.piano_dpu_flip_ring (PianoDpu, piano-dpu-flip-ring=1; package/PianoDpu/DpuFlipRing.h): one record per latched flip of a
// new surface. This is the panel side of a present: it counts every composed desktop frame the panel accepted, whichever app
// caused it, so with one animating window it bounds that window's distinct frames from above.
enum { FT_RING_MAGIC = 0x31524650, FT_RING_VERSION = 1, FT_RING_MAX_RECORDS = 8192 };

typedef struct {
    uint64_t us;
    uint32_t frame_before, frame_after;
    uint16_t line_before, line_after;
    uint32_t latch_us, work_us, irqs;
} FtRingEntry;

typedef struct {
    uint32_t magic, version, header_bytes, entry_bytes;
    uint32_t capacity, count;
    uint64_t first, total, now_us;
    uint32_t lines, hz;
} FtRingHeader;

enum { FT_RING_READ_BYTES = 56 + FT_RING_MAX_RECORDS * 32 };

typedef struct {
    FtRingEntry *entries;
    size_t count, capacity;
    uint64_t first, lost;   // sequence of entries[0]; records the ring overwrote between two reads
    uint32_t lines;
    size_t reads;
} FtRingLog;

// One read of the sysctl. Appends the records after the log's last one and counts a sequence gap as lost.
// Returns false and leaves the log unchanged for a malformed or foreign buffer, or when memory runs out.
bool ft_ring_append(FtRingLog *log, const void *data, size_t size);
void ft_ring_free(FtRingLog *log);

typedef struct {
    FtStats latches;          // presents on the refresh grid: record time minus the lines since the reference line
    unsigned reference_line;  // the first line position the flip thread was seen at after a latch (start of the occupied arc)
    unsigned line_spread;     // length of that arc in lines: the flip thread's wake-up spread
    size_t in_window;
    uint64_t lost;
    size_t frame_delta[4];    // frame_after - frame_before: 0, 1, 2, other
    unsigned line_before_min[2], line_before_max[2], line_after_min[2], line_after_max[2];   // for delta 0 and delta 1
    size_t counter_steps[5];  // frame_after of consecutive records: +0, +1, +2, +3, more
    double latch_mean_ms, latch_max_ms;
} FtRingReport;

// Records with start <= latch time < end. hz is the display's nominal rate; false as ft_analyze.
bool ft_ring_analyze(const FtRingLog *log, double start, double end, double hz, FtRingReport *report);
// A usable panel-side capture: no lost records and at least one interval.
bool ft_ring_valid(const FtRingLog *log, const FtRingReport *report);
