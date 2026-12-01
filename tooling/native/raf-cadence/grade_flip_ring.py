#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Grade the panel side of a browser animation: PianoDpu's flip ring (machdep.piano_dpu_flip_ring) over a time window.

The ring holds one record per latched flip of a NEW surface (package/PianoDpu/DpuFlipRing.h), so while one window
animates every refresh, an interval of two periods between records is a refresh that showed the previous frame again.
It counts every composed desktop frame, whichever app caused it: an upper bound for the animating window's own frames.
The latch time is the record time minus the lines since the reference line (the start of the arc of line positions the
flip thread was seen at), as tooling/native/piano-frametime/flip_ring.c does, so intervals come out in whole periods.

Dump on the tablet, right after the page reports RRDONE (the ring keeps 8192 records, 68 s at 120 Hz):
    python3 -c 'import time; print(time.time())' > ring.epoch; sysctl -b machdep.piano_dpu_flip_ring > ring.bin
Windows: --raf CAPTURE takes each phase's wall-clock window from the rr.html result (needs --dump-epoch, the wall time
of the dump, which is mapped to the header's read time); --last SECONDS takes the window ending at the read.
"""
import argparse
import json
import math
import struct
import sys

MAGIC = 0x31524650
HEADER = struct.Struct("<IIIIIIQQQII")
ENTRY = struct.Struct("<QIIHHIII")
assert HEADER.size == 56 and ENTRY.size == 32


class RingError(ValueError):
    pass


def parse(data):
    if len(data) < HEADER.size:
        raise RingError("shorter than the header")
    magic, version, header_bytes, entry_bytes, capacity, count, first, total, now_us, lines, hz = HEADER.unpack_from(data)
    if magic != MAGIC or version != 1 or header_bytes != HEADER.size or entry_bytes != ENTRY.size:
        raise RingError("not a version 1 flip ring")
    if count > capacity or len(data) < HEADER.size + count * ENTRY.size:
        raise RingError("record count does not fit the buffer")
    entries = [ENTRY.unpack_from(data, HEADER.size + i * ENTRY.size) for i in range(count)]
    return {"capacity": capacity, "count": count, "first": first, "total": total, "now_us": now_us, "lines": lines,
            "hz": hz, "entries": entries}


def reference_line(entries, lines):
    """The start of the occupied arc of line_after positions, and the arc's length."""
    if not lines or lines > 65535:
        return 0, 0
    seen = bytearray(lines)
    marked = 0
    for e in entries:
        if e[4] < lines:
            seen[e[4]] = 1
            marked += 1
    if not marked:
        return 0, 0
    best = best_end = run = 0
    for i in range(2 * lines):
        if seen[i % lines]:
            run = 0
        else:
            run += 1
            if run > best and run <= lines:
                best, best_end = run, i % lines
    return ((best_end + 1) % lines if best else 0), lines - best


def latch_time(entry, lines, ref, hz):
    t = entry[0] / 1e6
    if lines and entry[4] < lines:
        t -= ((entry[4] + lines - ref) % lines) / (lines * hz)
    return t


def grade_window(ring, start, end, hz):
    """Latches with start <= time < end, on the ring's clock (seconds)."""
    period = 1.0 / hz
    ref, spread = reference_line(ring["entries"], ring["lines"])
    times = [latch_time(e, ring["lines"], ref, hz) for e in ring["entries"]]
    kept = [t for t in times if start <= t < end]
    covered = bool(times) and times[0] <= start and ring["now_us"] / 1e6 >= end - 1e-3
    report = {"start_s": round(start, 4), "end_s": round(end, 4), "latches": len(kept), "covered": covered,
              "reference_line": ref, "line_spread": spread}
    if not covered:
        report["valid"] = False
        report["reason"] = "the ring does not cover the window (dumped too late or too early)"
        return report
    if len(kept) < 2:
        report["valid"] = False
        report["reason"] = "fewer than two latches in the window: nothing animated, or the clocks are not aligned"
        return report
    deltas = [b - a for a, b in zip(kept, kept[1:])]
    steps = [max(0, int(math.floor(d / period + 0.5))) for d in deltas]
    n = len(deltas)
    hist = {"1": 0, "2": 0, "3": 0, "4+": 0, "0": 0}
    for k in steps:
        hist["0" if k == 0 else (str(k) if k < 4 else "4+")] += 1
    off_grid = sum(1 for d, k in zip(deltas, steps) if abs(d - k * period) > 0.25 * period)
    ordered = sorted(deltas)
    q = lambda p: ordered[min(n - 1, int(math.floor(p * n)))]
    report.update({
        "valid": True,
        "intervals": n,
        "new_frames_per_s": round(n / (kept[-1] - kept[0]), 3),
        "window_new_frames_per_s": round(len(kept) / (end - start), 3),
        "single_period_share": round(100.0 * hist["1"] / n, 2),
        "two_period_share": round(100.0 * hist["2"] / n, 2),
        "longer_share": round(100.0 * (hist["3"] + hist["4+"]) / n, 2),
        "period_histogram": hist,
        "skipped_refreshes": sum(k - 1 for k in steps if k > 1),
        "off_grid": off_grid,
        "p50_ms": round(1000 * q(0.5), 3),
        "p95_ms": round(1000 * q(0.95), 3),
        "p99_ms": round(1000 * q(0.99), 3),
        "max_ms": round(1000 * ordered[-1], 3),
        "stalls_gt_50_ms": sum(1 for d in deltas if d > 0.050),
    })
    return report


def windows_from_raf(document, dump_epoch, ring, trim_ms):
    data = document.get("data", document)
    offset = ring["now_us"] / 1e6 - dump_epoch   # ring clock minus wall clock
    out = {}
    for name, phase in data.get("phases", {}).items():
        wall = phase.get("wall") if isinstance(phase, dict) else None
        if isinstance(wall, list) and len(wall) == 2 and wall[1] - wall[0] > 2 * trim_ms:
            out[name] = ((wall[0] + trim_ms) / 1000.0 + offset, (wall[1] - trim_ms) / 1000.0 + offset)
    return out


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("ring", help="sysctl -b machdep.piano_dpu_flip_ring output")
    parser.add_argument("--hz", type=float, default=0.0, help="refresh rate (default: the ring header's verified rate)")
    parser.add_argument("--raf", help="rr.html result JSON: one window per phase")
    parser.add_argument("--dump-epoch", type=float, help="wall time (s) of the dump, for --raf")
    parser.add_argument("--trim-ms", type=float, default=250.0, help="cut from both ends of each phase (default 250)")
    parser.add_argument("--last", type=float, help="one window: the last SECONDS before the read")
    parser.add_argument("--min-single-share", type=float, default=99.0,
                        help="PASS when every window has at least this share (%%) of one-period intervals (default 99)")
    args = parser.parse_args(argv)
    with open(args.ring, "rb") as handle:
        try:
            ring = parse(handle.read())
        except RingError as error:
            print("flip ring: %s" % error, file=sys.stderr)
            return 2
    hz = args.hz or float(ring["hz"])
    if not hz > 0:
        parser.error("the ring has no verified rate: pass --hz")
    windows = {}
    if args.raf:
        if args.dump_epoch is None:
            parser.error("--raf needs --dump-epoch")
        with open(args.raf, encoding="utf-8") as handle:
            windows.update(windows_from_raf(json.load(handle), args.dump_epoch, ring, args.trim_ms))
    if args.last:
        now = ring["now_us"] / 1e6
        windows["last"] = (now - args.last, now)
    if not windows:
        parser.error("no window: pass --raf with --dump-epoch, or --last")
    result = {"hz": hz, "lines": ring["lines"], "records": ring["count"], "total": ring["total"], "windows": {}}
    for name, (start, end) in windows.items():
        result["windows"][name] = grade_window(ring, start, end, hz)
    result["pass"] = all(w.get("valid") and w["single_period_share"] >= args.min_single_share and w["off_grid"] == 0
                         for w in result["windows"].values())
    json.dump(result, sys.stdout, indent=1)
    sys.stdout.write("\n")
    return 0 if result["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
