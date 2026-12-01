#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Grade a requestAnimationFrame interval capture (rr.html) against a refresh rate.

A skipped refresh is an interval of two or more periods (rounded to the grid, so >= 1.5 periods). An interval that is
late by less than half a period is callback jitter: the callback still ran once per refresh. WebKit reports callback
times in whole milliseconds, taken when the rendering update starts, so a steady 120 Hz train reads 8 and 9 ms and a
jittered one 7..11 ms; none of those is a 16.7 ms frame. What reached the panel is graded by grade_flip_ring.py.

Input: the JSON the page posts (version 2: every interval), or the server's record around it ({"data": ...}), or a
version 1 summary (n, median, p90, p99, share8, share16, shareLong, meanInt, wall). A version 1 summary has no
intervals: the grader bounds the skipped share from its percentiles and says so.
"""
import argparse
import json
import math
import sys


def resolution_ms(intervals):
    """The timestamp step: 1.0 when every interval is a whole millisecond, else 0 (finer than we can tell)."""
    if not intervals:
        return 0.0
    return 1.0 if all(abs(v - round(v)) < 1e-6 for v in intervals) else 0.0


def quantile(sorted_values, p):
    return sorted_values[min(len(sorted_values) - 1, int(math.floor(p * len(sorted_values))))]


def grade_intervals(intervals, hz, wall_ms=None):
    """Statistics of one phase. intervals in ms, the wait for the first callback already removed."""
    period = 1000.0 / hz
    values = [float(v) for v in intervals if isinstance(v, (int, float)) and math.isfinite(v) and v > 0]
    n = len(values)
    if n < 2:
        return {"valid": False, "reason": "fewer than two intervals", "n": n}
    res = resolution_ms(values)
    span = sum(values)
    steps = [max(1, int(math.floor(v / period + 0.5))) for v in values]
    skipped_intervals = sum(1 for k in steps if k >= 2)
    missed = sum(k - 1 for k in steps)
    # Jitter: the distance from the grid point the interval was rounded to. A whole-millisecond clock adds up to one
    # step of rounding to every interval, so only the part above the step is the callback's own.
    off = [abs(v - k * period) for v, k in zip(values, steps)]
    ordered = sorted(values)
    off_sorted = sorted(off)
    report = {
        "valid": True,
        "n": n,
        "hz": hz,
        "period_ms": round(period, 4),
        "timestamp_resolution_ms": res,
        "span_ms": round(span, 3),
        "callbacks_per_s": round(1000.0 * n / span, 2),
        "median_ms": round(quantile(ordered, 0.5), 3),
        "p90_ms": round(quantile(ordered, 0.9), 3),
        "p99_ms": round(quantile(ordered, 0.99), 3),
        "max_ms": round(ordered[-1], 3),
        "single_period_share": round(100.0 * (n - skipped_intervals) / n, 2),
        "skipped_interval_share": round(100.0 * skipped_intervals / n, 2),
        "missed_refreshes": missed,
        "stalls_gt_50_ms": sum(1 for v in values if v > 50),
        "jitter_p50_ms": round(quantile(off_sorted, 0.5), 3),
        "jitter_p95_ms": round(quantile(off_sorted, 0.95), 3),
        "jitter_max_single_period_ms": round(max([o for o, k in zip(off, steps) if k == 1] or [0.0]), 3),
        # What version 1 printed as "@~16.7 ms": kept so an old and a new capture can be put side by side.
        "legacy_share16": round(100.0 * sum(1 for v in values if 9.5 < v <= 25) / n, 1),
    }
    if wall_ms and len(wall_ms) == 2 and wall_ms[1] > wall_ms[0]:
        report["wall_ms"] = wall_ms[1] - wall_ms[0]
        report["callbacks_per_wall_s"] = round(1000.0 * (n + 1) / (wall_ms[1] - wall_ms[0]), 2)
    return report


def grade_summary(summary, hz):
    """A version 1 summary: no intervals, so only bounds."""
    period = 1000.0 / hz
    n = summary.get("n")
    wall = summary.get("wall")
    if not isinstance(n, int) or n < 2:
        return {"valid": False, "reason": "no count", "legacy": True}
    report = {"valid": True, "legacy": True, "n": n, "hz": hz, "period_ms": round(period, 4)}
    for key in ("median", "p90", "p99", "share8", "share16", "shareLong", "meanInt"):
        if key in summary:
            report["v1_" + key] = summary[key]
    numbers = [summary.get(k) for k in ("median", "p90", "p99")]
    if all(isinstance(v, (int, float)) for v in numbers):
        report["timestamp_resolution_ms"] = resolution_ms(numbers)
    if isinstance(wall, list) and len(wall) == 2 and wall[1] > wall[0]:
        report["wall_ms"] = wall[1] - wall[0]
        report["callbacks_per_wall_s"] = round(1000.0 * n / (wall[1] - wall[0]), 2)
        # Every skipped refresh removes one callback from the window.
        expected = (wall[1] - wall[0]) / period
        report["missed_refreshes_upper_bound"] = max(0, int(math.ceil(expected - n)))
    # The quantile at p is an interval's value: when it is below 1.5 periods, at most (1 - p) of the intervals skipped.
    bound = None
    for p, key in ((0.99, "p99"), (0.9, "p90"), (0.5, "median")):
        v = summary.get(key)
        if isinstance(v, (int, float)) and v < 1.5 * period:
            bound = round(100.0 * (1 - p), 1)
            break
    report["skipped_interval_share_upper_bound"] = bound if bound is not None else 100.0
    share16 = summary.get("share16")
    if isinstance(share16, (int, float)) and bound is not None and share16 > bound:
        report["note"] = ("version 1 share16 (%.1f %%) counts every interval in 9.5..25 ms; p%s below %.1f ms bounds the "
                          "skipped intervals at %.1f %%: the rest is callback jitter, not 16.7 ms frames"
                          % (share16, "99" if bound == 1.0 else ("90" if bound == 10.0 else "50"), 1.5 * period, bound))
    return report


def grade(document, hz):
    data = document.get("data", document)
    phases = data.get("phases", {})
    result = {"ua": data.get("ua", ""), "hz": hz, "phases": {}}
    for name, phase in phases.items():
        if isinstance(phase, dict) and isinstance(phase.get("intervals"), list):
            result["phases"][name] = grade_intervals(phase["intervals"], hz, phase.get("wall"))
        elif isinstance(phase, dict):
            result["phases"][name] = grade_summary(phase, hz)
    return result


def passed(result, max_skipped_share):
    phases = result["phases"].values()
    return bool(result["phases"]) and all(
        p.get("valid") and not p.get("legacy") and p["skipped_interval_share"] <= max_skipped_share
        and p["stalls_gt_50_ms"] == 0 for p in phases)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("capture", help="rr.html result JSON")
    parser.add_argument("--hz", type=float, default=120.0, help="the display's refresh rate (default 120)")
    parser.add_argument("--max-skipped-share", type=float, default=1.0,
                        help="PASS when every phase has at most this share (%%) of multi-period intervals (default 1)")
    args = parser.parse_args(argv)
    if not args.hz > 0:
        parser.error("--hz must be positive")
    with open(args.capture, encoding="utf-8") as handle:
        document = json.load(handle)
    result = grade(document, args.hz)
    result["pass"] = passed(result, args.max_skipped_share)
    json.dump(result, sys.stdout, indent=1)
    sys.stdout.write("\n")
    return 0 if result["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
