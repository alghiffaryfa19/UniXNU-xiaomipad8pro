# SPDX-License-Identifier: GPL-2.0-or-later
import importlib.util
import json
import math
import random
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TOOLS = Path(__file__).resolve().parents[1] / "raf-cadence"


def load(name):
    spec = importlib.util.spec_from_file_location(name, TOOLS / (name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


raf = load("grade_raf")
ring = load("grade_flip_ring")
P = 1000.0 / 120


def train(count, jitter_ms=0.0, skip_every=0, floor_ms=True, seed=7):
    """Callback times of a 120 Hz train; every skip_every-th refresh has no callback; times floored to 1 ms."""
    rng = random.Random(seed)
    times = []
    for i in range(count):
        if skip_every and i % skip_every == skip_every - 1:
            continue
        t = 5.0 + i * P + rng.uniform(0, jitter_ms)
        times.append(math.floor(t) if floor_ms else t)
    return [b - a for a, b in zip(times, times[1:])]


def v1_share16(intervals):
    return 100.0 * sum(1 for v in intervals if 9.5 < v <= 25) / len(intervals)


class RafGrade(unittest.TestCase):
    def test_whole_millisecond_jitter_is_not_a_skipped_refresh(self):
        # The 2026-12-01 Safari capture: 120 callbacks/s, median 8, p90 10, p99 11, "share16" 14-17 %.
        # A steady train whose callbacks start 0..2.5 ms late (or sigma 0.8 ms) reproduces all four numbers.
        intervals = train(840, jitter_ms=2.5)
        self.assertGreater(v1_share16(intervals), 10.0)      # what version 1 called 16.7 ms frames
        report = raf.grade_intervals(intervals, 120.0)
        self.assertTrue(report["valid"])
        self.assertEqual(report["timestamp_resolution_ms"], 1.0)
        self.assertEqual(report["skipped_interval_share"], 0.0)
        self.assertEqual(report["missed_refreshes"], 0)
        self.assertAlmostEqual(report["callbacks_per_s"], 120.0, delta=0.5)
        self.assertEqual(report["median_ms"], 8.0)
        self.assertEqual(report["p90_ms"], 10.0)
        self.assertEqual(report["p99_ms"], 11.0)
        self.assertGreater(report["legacy_share16"], 10.0)

    def test_steady_train_reads_8_and_9(self):
        report = raf.grade_intervals(train(600), 120.0)
        self.assertEqual({8.0, 9.0}, set(train(600)))
        self.assertEqual(report["skipped_interval_share"], 0.0)
        self.assertLessEqual(report["jitter_max_single_period_ms"], 0.67)

    def test_real_skips_are_counted(self):
        intervals = train(1200, jitter_ms=1.0, skip_every=6)
        report = raf.grade_intervals(intervals, 120.0)
        self.assertAlmostEqual(report["skipped_interval_share"], 20.0, delta=0.5)
        self.assertEqual(report["missed_refreshes"], 200 - (1 if (1200 % 6 == 0) else 0))
        self.assertAlmostEqual(report["callbacks_per_s"], 100.0, delta=1.0)

    def test_fine_timestamps_and_60_hz(self):
        report = raf.grade_intervals(train(600, jitter_ms=0.3, floor_ms=False), 120.0)
        self.assertEqual(report["timestamp_resolution_ms"], 0.0)
        self.assertEqual(report["skipped_interval_share"], 0.0)
        sixty = raf.grade_intervals([16.0, 17.0, 17.0] * 100, 60.0)
        self.assertEqual(sixty["skipped_interval_share"], 0.0)
        as120 = raf.grade_intervals([16.0, 17.0, 17.0] * 100, 120.0)
        self.assertEqual(as120["skipped_interval_share"], 100.0)

    def test_stall_and_too_few(self):
        report = raf.grade_intervals([8, 8, 9, 120, 8, 9], 120.0)
        self.assertEqual(report["stalls_gt_50_ms"], 1)
        self.assertEqual(report["missed_refreshes"], 13)
        self.assertFalse(raf.grade_intervals([8], 120.0)["valid"])
        self.assertFalse(raf.grade_intervals([float("nan"), -1, "x"], 120.0)["valid"])

    def test_version_1_summary_is_bounded_not_trusted(self):
        # evidence/rr-safari-before.json, css phase
        summary = {"n": 840, "median": 8, "p90": 10, "p99": 11, "share8": 85.2, "share16": 14.8, "shareLong": 0,
                   "meanInt": 8.34, "wall": [1796113091361, 1796113098366]}
        report = raf.grade_summary(summary, 120.0)
        self.assertTrue(report["legacy"])
        self.assertEqual(report["timestamp_resolution_ms"], 1.0)
        self.assertEqual(report["skipped_interval_share_upper_bound"], 1.0)
        self.assertAlmostEqual(report["callbacks_per_wall_s"], 119.91, delta=0.02)
        self.assertLessEqual(report["missed_refreshes_upper_bound"], 1)
        self.assertIn("callback jitter", report["note"])
        slow = raf.grade_summary({"n": 420, "median": 16.7, "p90": 16.8, "p99": 25.0, "wall": [0, 7000]}, 120.0)
        self.assertEqual(slow["skipped_interval_share_upper_bound"], 100.0)
        self.assertEqual(slow["missed_refreshes_upper_bound"], 420)

    def test_cli_pass_fail_and_legacy_never_passes(self):
        with tempfile.TemporaryDirectory() as folder:
            good = Path(folder) / "good.json"
            good.write_text(json.dumps({"data": {"version": 2, "ua": "x", "phases": {
                "css": {"intervals": train(840, jitter_ms=2.5), "wall": [0, 7000]}}}}))
            bad = Path(folder) / "bad.json"
            bad.write_text(json.dumps({"version": 2, "phases": {"css": {"intervals": train(840, skip_every=5)}}}))
            old = Path(folder) / "old.json"
            old.write_text(json.dumps({"phases": {"css": {"n": 840, "median": 8, "p90": 10, "p99": 11,
                                                          "share16": 14.8, "wall": [0, 7005]}}}))
            run = lambda path: subprocess.run([sys.executable, str(TOOLS / "grade_raf.py"), str(path)],
                                              capture_output=True, text=True)
            self.assertEqual(run(good).returncode, 0)
            self.assertEqual(run(bad).returncode, 1)
            result = run(old)
            self.assertEqual(result.returncode, 1)      # a summary cannot pass: it has no intervals
            self.assertTrue(json.loads(result.stdout)["phases"]["css"]["legacy"])

    def test_page_posts_intervals(self):
        page = (TOOLS / "rr.html").read_text()
        self.assertIn("intervals:iv.slice(1)", page)
        self.assertNotIn("share16", page.split("<script>")[1])


def ring_dump(latches_us, lines=2310, hz=120, now_us=None, first=0, line_of=lambda i: 2250 + (i * 7) % 40):
    entries = b""
    for i, us in enumerate(latches_us):
        line = line_of(i)
        # the record time is taken (line - 2246) lines after the latch
        stamp = us + int(round(((line - 2246) % lines) * 1e6 / (lines * hz)))
        entries += ring.ENTRY.pack(stamp, 100 + i, 101 + i, 2200, line, 4000, 300, 1)
    header = ring.HEADER.pack(ring.MAGIC, 1, 56, 32, 8192, len(latches_us), first, first + len(latches_us),
                              now_us if now_us is not None else (latches_us[-1] + 500000 if latches_us else 0), lines, hz)
    return header + entries


def grid(count, skip=(), start_us=100_000_000):
    out = []
    for i in range(count):
        if i in skip:
            continue
        out.append(start_us + int(round(i * 1e6 / 120)))
    return out


class RingGrade(unittest.TestCase):
    def test_steady_120(self):
        parsed = ring.parse(ring_dump(grid(1200)))
        self.assertEqual(parsed["count"], 1200)
        report = ring.grade_window(parsed, 100.5, 109.5, 120.0)
        self.assertTrue(report["valid"])
        self.assertEqual(report["single_period_share"], 100.0)
        self.assertEqual(report["skipped_refreshes"], 0)
        self.assertEqual(report["off_grid"], 0)
        self.assertAlmostEqual(report["new_frames_per_s"], 120.0, delta=0.05)
        self.assertEqual(report["reference_line"], 2250)

    def test_skipped_refreshes_and_stall(self):
        skip = set(range(5, 1200, 6)) | set(range(700, 708))
        parsed = ring.parse(ring_dump(grid(1200, skip)))
        report = ring.grade_window(parsed, 100.1, 110.0, 120.0)
        self.assertTrue(report["valid"], report)
        self.assertGreater(report["two_period_share"], 19.0)
        self.assertLess(report["single_period_share"], 81.0)
        self.assertEqual(report["stalls_gt_50_ms"], 1)
        self.assertEqual(report["off_grid"], 0)
        self.assertLess(report["window_new_frames_per_s"], 101.0)

    def test_window_must_be_covered_and_populated(self):
        parsed = ring.parse(ring_dump(grid(600)))
        self.assertFalse(ring.grade_window(parsed, 90.0, 99.0, 120.0)["valid"])      # before the first record
        self.assertFalse(ring.grade_window(parsed, 104.0, 120.0, 120.0)["valid"])    # past the read
        idle = ring.parse(ring_dump(grid(600), now_us=130_000_000))
        late = ring.grade_window(idle, 110.0, 120.0, 120.0)                          # covered, nothing latched
        self.assertTrue(late["covered"])
        self.assertFalse(late["valid"])

    def test_malformed(self):
        for data in (b"", b"\0" * 56, ring_dump(grid(10))[:-8]):
            with self.assertRaises(ring.RingError):
                ring.parse(data)

    def test_cli_with_raf_windows(self):
        with tempfile.TemporaryDirectory() as folder:
            dump = Path(folder) / "ring.bin"
            latches = grid(2400, skip=set(range(1300, 2400, 4)))     # steady for 10.8 s, then every 4th refresh skipped
            dump.write_bytes(ring_dump(latches, now_us=121_000_000))
            epoch = 1_796_113_200.0                                  # the wall time of the read (ring clock 121.0 s)
            wall = lambda ring_s: int(round((epoch - 121.0 + ring_s) * 1000))
            capture = Path(folder) / "rr.json"
            capture.write_text(json.dumps({"data": {"phases": {
                "css": {"intervals": [8, 9], "wall": [wall(101.0), wall(110.0)]},
                "scroll": {"intervals": [8, 9], "wall": [wall(111.5), wall(119.5)]}}}}))
            result = subprocess.run([sys.executable, str(TOOLS / "grade_flip_ring.py"), str(dump), "--raf", str(capture),
                                     "--dump-epoch", str(epoch)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 1, result.stderr)
            report = json.loads(result.stdout)
            self.assertEqual(report["windows"]["css"]["single_period_share"], 100.0)
            self.assertAlmostEqual(report["windows"]["scroll"]["two_period_share"], 33.3, delta=0.5)
            last = subprocess.run([sys.executable, str(TOOLS / "grade_flip_ring.py"), str(dump), "--last", "5"],
                                  capture_output=True, text=True)
            self.assertEqual(last.returncode, 1)
            steady = Path(folder) / "steady.bin"
            steady.write_bytes(ring_dump(grid(1200)))
            ok = subprocess.run([sys.executable, str(TOOLS / "grade_flip_ring.py"), str(steady), "--last", "5"],
                                capture_output=True, text=True)
            self.assertEqual(ok.returncode, 0, ok.stdout)


if __name__ == "__main__":
    unittest.main()
