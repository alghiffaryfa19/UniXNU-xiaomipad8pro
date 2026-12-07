// SPDX-License-Identifier: MIT
#include "flip_ring.h"

#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { LINES = 2310 };

// A flip latches at refresh `refresh` of a 120 Hz panel, at line LATCH (the programmable-fetch start, 67 lines before the timing
// wrap); the flip thread reads the counters `delay` lines later. This model steps FRAME_COUNT at the wrap.
enum { LATCH = 2243 };
static FtRingEntry flip(uint64_t refresh, unsigned delay)
{
    const double latch = 100.0 + refresh / 120.0;
    FtRingEntry e = {0};
    e.us = (uint64_t)llround((latch + delay / (LINES * 120.0)) * 1e6);
    e.frame_before = (uint32_t)(refresh - 1);
    e.frame_after = (uint32_t)(refresh - 1 + (LATCH + delay >= LINES ? 1 : 0));
    e.line_before = 1500;
    e.line_after = (uint16_t)((LATCH + delay) % LINES);
    e.latch_us = 6000;
    e.irqs = 1;
    return e;
}

static size_t pack(unsigned char *out, const FtRingEntry *entries, uint64_t first, uint32_t count, uint64_t total)
{
    const FtRingHeader h = {FT_RING_MAGIC, FT_RING_VERSION, sizeof(FtRingHeader), sizeof(FtRingEntry),
                            FT_RING_MAX_RECORDS, count, first, total, 0, LINES, 0};
    memcpy(out, &h, sizeof(h));
    memcpy(out + sizeof(h), entries, count * sizeof(*entries));
    return sizeof(h) + count * sizeof(*entries);
}

int main(void)
{
    static FtRingEntry all[2000];
    static unsigned char buffer[FT_RING_READ_BYTES];
    // 600 presents on every refresh, then 300 on every second refresh; the wake-up delay is 20..219 lines (0.07..0.79 ms),
    // so the reads straddle the timing wrap
    uint64_t refresh = 240;
    for (unsigned i = 0; i < 900; ++i) {
        all[i] = flip(refresh, 20 + (i * 37) % 200);
        refresh += i < 599 ? 1 : 2;
    }
    FtRingLog log = {0};
    FtRingReport report;
    // three overlapping reads, as a poll would make them
    assert(ft_ring_append(&log, buffer, pack(buffer, all, 0, 400, 400)));
    assert(log.count == 400 && log.first == 0 && !log.lost && log.lines == LINES);
    assert(ft_ring_append(&log, buffer, pack(buffer, all + 250, 250, 450, 700)));
    assert(log.count == 700);
    assert(ft_ring_append(&log, buffer, pack(buffer, all + 700, 700, 200, 900)));
    assert(ft_ring_append(&log, buffer, pack(buffer, all + 700, 700, 200, 900)));   // nothing new
    assert(log.count == 900 && !log.lost && log.reads == 4);

    assert(ft_ring_analyze(&log, 100, 120, 120, &report));
    assert(report.in_window == 900 && report.latches.unique == 900 && report.latches.intervals == 899);
    // the reference is where the earliest read after a latch was seen, although the reads straddle line 0
    assert(report.reference_line == LATCH + 20 && report.line_spread == 200);
    // the line correction removes the wake-up delay: every interval is a whole number of periods
    assert(!report.latches.off_grid && report.latches.missed_vsync == 300 && report.latches.non_single_period == 300);
    assert(fabs(report.latches.p50_ms - 1000.0 / 120) < 0.01 && fabs(report.latches.max_ms - 1000.0 / 60) < 0.01);
    assert(report.frame_delta[0] + report.frame_delta[1] == 900 && report.frame_delta[0] && report.frame_delta[1]);
    // the counter phase reads off the two classes: unchanged up to the last line, stepped from line 0
    assert(report.line_after_min[0] == LATCH + 20 && report.line_after_max[0] == LINES - 1);
    assert(report.line_after_min[1] == 0 && report.line_after_max[1] == LATCH + 219 - LINES);
    assert(report.line_before_min[0] == 1500 && report.line_before_max[1] == 1500);
    assert(fabs(report.latch_mean_ms - 6) < 1e-9 && fabs(report.latch_max_ms - 6) < 1e-9);
    assert(ft_ring_valid(&log, &report));
    // a window holding only the 60/s part
    assert(ft_ring_analyze(&log, 100 + 842 / 120.0, 120, 120, &report));
    assert(report.in_window == 299 && fabs(report.latches.cadence_hz - 60) < 0.01);
    ft_ring_free(&log);

    // a poll that came too late: the gap is counted, the capture is not valid, the newer run is kept
    assert(ft_ring_append(&log, buffer, pack(buffer, all, 0, 100, 100)));
    assert(ft_ring_append(&log, buffer, pack(buffer, all + 300, 300, 100, 400)));
    assert(log.lost == 200 && log.count == 100 && log.first == 300);
    assert(ft_ring_analyze(&log, 100, 120, 120, &report) && report.lost == 200 && !ft_ring_valid(&log, &report));
    ft_ring_free(&log);

    // an empty first read, then records
    assert(ft_ring_append(&log, buffer, pack(buffer, all, 0, 0, 0)));
    assert(ft_ring_analyze(&log, 100, 120, 120, &report) && !report.in_window && !ft_ring_valid(&log, &report));
    assert(ft_ring_append(&log, buffer, pack(buffer, all, 0, 10, 10)) && log.count == 10 && !log.lost);
    ft_ring_free(&log);

    // malformed reads leave the log alone
    size_t size = pack(buffer, all, 0, 10, 10);
    assert(!ft_ring_append(&log, buffer, size - 1) && !ft_ring_append(&log, buffer, 10) && !ft_ring_append(&log, NULL, size));
    buffer[0] ^= 1;
    assert(!ft_ring_append(&log, buffer, size));
    size = pack(buffer, all, 5, 10, 10);   // first + count beyond total
    assert(!ft_ring_append(&log, buffer, size) && !log.reads && !log.entries);
    assert(!ft_ring_analyze(&log, 1, 1, 120, &report) && !ft_ring_analyze(&log, 1, 2, 0, &report));
    puts("flip ring: merge, loss, refresh grid, counter phase and malformed input passed");
    return 0;
}
