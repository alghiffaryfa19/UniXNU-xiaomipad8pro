// SPDX-License-Identifier: MIT
#include "flip_ring.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(sizeof(FtRingEntry) == 32, "PianoDpu's record");
_Static_assert(sizeof(FtRingHeader) == 56, "PianoDpu's header");

bool ft_ring_append(FtRingLog *log, const void *data, size_t size)
{
    FtRingHeader h;
    if (!log || !data || size < sizeof(h))
        return false;
    memcpy(&h, data, sizeof(h));
    if (h.magic != FT_RING_MAGIC || h.version != FT_RING_VERSION || h.header_bytes != sizeof(h) ||
        h.entry_bytes != sizeof(FtRingEntry) || h.count > FT_RING_MAX_RECORDS ||
        (size - sizeof(h)) / sizeof(FtRingEntry) < h.count || h.first > UINT64_MAX - h.count ||
        h.first + h.count > h.total)
        return false;
    const uint64_t next = log->reads ? log->first + log->count : h.first;
    const uint64_t end = h.first + h.count;
    uint64_t from = h.first > next ? h.first : next;
    if (from > end)
        from = end;
    const size_t add = (size_t)(end - from);
    const uint64_t gap = log->reads && h.first > next ? h.first - next : 0;
    if (add) {
        if (gap && log->count) {
            // Keep sequence arithmetic simple: a gap restarts the stored run, the loss stays counted.
            log->count = 0;
        }
        if (log->count + add > log->capacity) {
            size_t capacity = log->capacity ? log->capacity : 4096;
            while (capacity < log->count + add) {
                if (capacity > SIZE_MAX / 2 / sizeof(FtRingEntry))
                    return false;
                capacity *= 2;
            }
            FtRingEntry *grown = realloc(log->entries, capacity * sizeof(*grown));
            if (!grown)
                return false;
            log->entries = grown;
            log->capacity = capacity;
        }
        if (!log->count)
            log->first = from;
        memcpy(log->entries + log->count,
               (const unsigned char *)data + sizeof(h) + (size_t)(from - h.first) * sizeof(FtRingEntry),
               add * sizeof(FtRingEntry));
        log->count += add;
    } else if (!log->reads) {
        log->first = h.first;
    }
    log->lost += gap;
    if (h.lines)
        log->lines = h.lines;
    ++log->reads;
    return true;
}

void ft_ring_free(FtRingLog *log)
{
    free(log->entries);
    *log = (FtRingLog){0};
}

// The flip thread reads the line counter a little after the latch, so the positions form one arc of the frame. Its start is the
// reference: time minus the lines since the reference is the same point of every refresh, whatever the wake-up delay was. A fixed
// reference such as line 0 would split the arc when the latch sits just before the timing wrap (programmable fetch).
static void reference(const FtRingLog *log, unsigned *line, unsigned *spread)
{
    *line = *spread = 0;
    const uint32_t lines = log->lines;
    if (!lines || lines > 65535 || !log->count)
        return;
    unsigned char *seen = calloc(lines, 1);
    if (!seen)
        return;
    size_t marked = 0;
    for (size_t i = 0; i < log->count; ++i) {
        if (log->entries[i].line_after < lines) {
            seen[log->entries[i].line_after] = 1;
            ++marked;
        }
    }
    if (marked) {
        // The longest empty run on the circle; the occupied arc starts right after it.
        uint32_t best = 0, best_end = 0, run = 0;
        for (uint32_t i = 0; i < 2 * lines; ++i) {
            if (seen[i % lines]) {
                run = 0;
            } else if (++run > best && run <= lines) {
                best = run;
                best_end = i % lines;
            }
        }
        *line = best ? (best_end + 1) % lines : 0;
        *spread = lines - best;
    }
    free(seen);
}

static double latch_time(const FtRingEntry *e, uint32_t lines, unsigned ref, double hz)
{
    const double t = e->us / 1e6;
    return lines && e->line_after < lines ? t - ((e->line_after + lines - ref) % lines) / (lines * hz) : t;
}

bool ft_ring_analyze(const FtRingLog *log, double start, double end, double hz, FtRingReport *report)
{
    *report = (FtRingReport){0};
    report->lost = log->lost;
    for (int i = 0; i < 2; ++i)
        report->line_before_min[i] = report->line_after_min[i] = UINT_MAX;
    double *wraps = log->count ? malloc(log->count * sizeof(*wraps)) : NULL;
    if (log->count && !wraps)
        return false;
    if (!(hz > 0) || !(end > start)) {
        free(wraps);
        return false;
    }
    reference(log, &report->reference_line, &report->line_spread);
    size_t kept = 0;
    double latch = 0;
    bool previous = false;
    uint32_t previous_frame = 0;
    for (size_t i = 0; i < log->count; ++i) {
        const FtRingEntry *e = &log->entries[i];
        const double t = latch_time(e, log->lines, report->reference_line, hz);
        if (t < start || t >= end) {
            previous = false;
            continue;
        }
        wraps[kept++] = t;
        const uint32_t delta = e->frame_after - e->frame_before;
        ++report->frame_delta[delta < 3 ? delta : 3];
        if (delta < 2) {
            if (e->line_before < report->line_before_min[delta]) report->line_before_min[delta] = e->line_before;
            if (e->line_before > report->line_before_max[delta]) report->line_before_max[delta] = e->line_before;
            if (e->line_after < report->line_after_min[delta]) report->line_after_min[delta] = e->line_after;
            if (e->line_after > report->line_after_max[delta]) report->line_after_max[delta] = e->line_after;
        }
        if (previous) {
            const uint32_t step = e->frame_after - previous_frame;
            ++report->counter_steps[step < 4 ? step : 4];
        }
        previous = true;
        previous_frame = e->frame_after;
        const double ms = e->latch_us / 1000.0;
        latch += ms;
        if (ms > report->latch_max_ms)
            report->latch_max_ms = ms;
    }
    for (int i = 0; i < 2; ++i) {
        if (!report->frame_delta[i])
            report->line_before_min[i] = report->line_after_min[i] = 0;
    }
    report->in_window = kept;
    report->latch_mean_ms = kept ? latch / kept : 0;
    const bool ok = ft_analyze(wraps, kept, start, end, hz, &report->latches);
    free(wraps);
    return ok;
}

bool ft_ring_valid(const FtRingLog *log, const FtRingReport *report)
{
    return log->reads && !report->lost && report->latches.intervals > 0;
}
