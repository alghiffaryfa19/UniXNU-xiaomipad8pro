// SPDX-License-Identifier: GPL-2.0-or-later
// Portable row-band partitioning shared by NativeGopDisplay and its host tests.
#pragma once
#include "GopCompose.h"

namespace gopcopy {

constexpr unsigned kMaxWorkers = 6;

struct RowSlice {
    int32_t y0 = 0, y1 = 0;
};

inline unsigned sliceCount(int32_t y0, int32_t y1, unsigned workers)
{
    if (y1 <= y0) return 0;
    if (!workers) workers = 1;
    const uint32_t rows = static_cast<uint32_t>(int64_t(y1) - y0);
    return workers < rows ? workers : rows;
}

inline RowSlice sliceAt(int32_t y0, int32_t y1, unsigned workers, unsigned index)
{
    const unsigned count = sliceCount(y0, y1, workers);
    if (!count || index >= count) return {y1, y1};
    const uint32_t rows = static_cast<uint32_t>(int64_t(y1) - y0);
    const uint32_t base = rows / count, extra = rows % count;
    const int64_t start = int64_t(y0) + index * base + (index < extra ? index : extra);
    const int64_t height = base + (index < extra ? 1 : 0);
    return {static_cast<int32_t>(start), static_cast<int32_t>(start + height)};
}

struct Schedule {
    unsigned workers = 0;
    unsigned count = 0;
    gopcompose::Rect bands[gopcompose::Plan::kMaxRects * kMaxWorkers];

    // Each worker reuses one workspace for all of its assigned bands.
    // Returning false stops that worker when a refresh is cancelled.
    template <class Copy>
    bool copyWorker(unsigned worker, Copy copy) const
    {
        for (unsigned i = worker; i < count; i += workers)
            if (!copy(bands[i]))
                return false;
        return true;
    }

    // A failed start leaves the band assignment with the caller. Join before
    // reading results or releasing any sources and work items.
    template <class Start, class Copy, class Join>
    void runWorkers(Start start, Copy copy, Join join) const
    {
        if (!workers)
            return;
        for (unsigned i = 1; i < workers; ++i)
            if (!start(i))
                copy(i);
        copy(0);
        join();
    }
};

inline Schedule schedule(const gopcompose::Plan &plan, unsigned workers)
{
    if (workers < 1 || workers > kMaxWorkers)
        workers = 4;
    Schedule result;
    for (unsigned i = 0; i < plan.count; ++i) {
        const auto &rect = plan.rect[i];
        if (rect.empty())
            continue;
        const int32_t end = static_cast<int32_t>(rect.bottom());
        const unsigned count = sliceCount(rect.y, end, workers);
        for (unsigned j = 0; j < count; ++j) {
            const auto slice = sliceAt(rect.y, end, workers, j);
            result.bands[result.count++] = {rect.x, slice.y0, rect.w, slice.y1 - slice.y0};
        }
    }
    result.workers = result.count < workers ? result.count : workers;
    return result;
}

} // namespace gopcopy
