#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests of loggaps.py (piano-launch-probe)."""
import io
import json
import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
import loggaps  # noqa: E402


def nd(ts, pid, tid, msg, sub="com.apple.MobileGestalt", cat="MobileGestalt"):
    return json.dumps({"timestamp": ts, "processID": pid, "threadID": tid, "eventMessage": msg,
                       "subsystem": sub, "category": cat})


class LogGaps(unittest.TestCase):
    def test_launch_wait_shape(self):
        # The 11-22 LAUNCH-WAIT signature: 5.002 s between MG's first call and "giving up waiting for match".
        lines = [
            nd("2026-11-22 01:31:27.261000+0800", 4247, 0x635f, "Unable to read diagnostic data from service"),
            nd("2026-11-22 01:31:27.300000+0800", 4247, 0x63b3, "No persisted cache on this platform."),
            nd("2026-11-22 01:31:32.263000+0800", 4247, 0x63b3, "giving up waiting for match - runloop result is 3"),
            nd("2026-11-22 01:31:32.394000+0800", 4247, 0x635f, "couldn't load support library"),
            nd("2026-11-22 01:31:32.400000+0800", 999, 0x1, "another process"),
        ]
        ev = loggaps.read_events(lines, pid=4247)
        self.assertEqual(len(ev), 4)
        buf = io.StringIO()
        found = loggaps.report(ev, top=3, min_gap=0.25, out=buf)
        self.assertEqual(len(found), 1)
        self.assertAlmostEqual(found[0][0], 4.963, places=3)
        text = buf.getvalue()
        self.assertIn("giving up waiting for match", text)
        self.assertIn("No persisted cache", text)

    def test_compact_style_and_pid_filter(self):
        lines = [
            "Timestamp               Ty Process[PID:TID]",
            "2026-12-01 16:02:37.327 Df Notes[18324:d7fd] [com.apple.notes:Application] -[ICMAppDelegate applicationDidFinishLaunching:]",
            "2026-12-01 16:02:37.900 Df Notes[18324:d7fd] [com.apple.AppKit:StateRestoration] restoring",
            "2026-12-01 16:02:38.000 Df Calendar[1:2] other",
            "2026-12-01 16:03:15.100 E  Notes[18324:d7fd] [com.apple.notes:Application] after the spin",
        ]
        ev = loggaps.read_events(lines, pid=18324)
        self.assertEqual(len(ev), 3)
        self.assertEqual(ev[0][2], 0xD7FD)
        found = loggaps.gaps(ev, 5, 1.0)
        self.assertEqual(len(found), 1)
        self.assertAlmostEqual(found[0][0], 37.2, places=1)

    def test_timezone_offsets_agree(self):
        a = loggaps.parse_ts("2026-12-01 16:02:37.5+0800")
        b = loggaps.parse_ts("2026-12-01 08:02:37.5+0000")
        self.assertAlmostEqual(a, b, places=6)

    def test_empty_is_reported(self):
        buf = io.StringIO()
        self.assertEqual(loggaps.report([], out=buf), [])
        self.assertIn("events 0", buf.getvalue())

    def test_non_json_noise_is_skipped(self):
        # tsudo merges stderr into stdout: stray lines must not break the parse.
        lines = ["Password:", "", nd("2026-12-01 16:10:22.500000+0800", 21240, 7, "x"), "{broken json"]
        self.assertEqual(len(loggaps.read_events(lines)), 1)


if __name__ == "__main__":
    unittest.main(verbosity=1)
