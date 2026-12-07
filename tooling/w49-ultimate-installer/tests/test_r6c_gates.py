"""Host tests for the w49-r6c installer fixes: panel wake before frame counting and
the first-login registration wait in the Aqua verification."""
import json
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import pad_gui_alive
from pad_gui_alive import (BootIdentity, GuiUnverified, PANEL_HOLD_SECONDS, verify_gui_alive, verify_panel_scanout,
                           wake_panel)
import pad_userland
from pad_userland import aqua_session

READY = "PIANO_AQUA\tREADY\t-\tleo:501\t0\n"
OK_TAIL = "piano-userland: --check done: ok (changed:)\n"
PENDING_STDERR = "piano-first-login: registration pending for uid 501\n"
BOOT = BootIdentity("00000000-0000-4000-8000-000000000002", 1796520000)
HELPER = r'''import json, os, sys
from pathlib import Path
assert all(os.path.samestat(os.fstat(fd), os.stat(os.devnull)) for fd in (0, 1, 2))
with (Path(__file__).parents[3] / "input.jsonl").open("a") as handle:
    print(json.dumps(sys.argv[1:]), file=handle)
'''


class Clock:
    def __init__(self):
        self.now = 1000.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += max(0, seconds)


class FakeRun:
    def __init__(self, results, root=None, device=None):
        self.results = list(results)
        self.calls = []
        self.lines = []
        self.repo = root / "repo" if root else None
        self.args = SimpleNamespace(input_device=device)

    def remote(self, command, log, **kwargs):
        self.calls.append(command)
        next_result = self.results.pop(0) if len(self.results) > 1 else self.results[0]
        return next_result if next_result is not None else result(0, "456")

    def log(self, line):
        self.lines.append(line)


def result(code, stdout, stderr=""):
    return SimpleNamespace(returncode=code, stdout=stdout, stderr=stderr)


class RegistrationWaitTests(unittest.TestCase):
    def setUp(self):
        self.clock = Clock()
        patcher = patch.object(pad_userland, "time", self.clock)
        patcher.start()
        self.addCleanup(patcher.stop)
        self.log = Path(tempfile.mkdtemp()) / "agents.log"

    def test_pending_registration_is_in_progress_until_it_completes(self):
        failed = result(1, READY + "piano-userland: --check done: failed (changed:)\n", PENDING_STDERR)
        run = FakeRun([failed, failed, result(0, READY + OK_TAIL)])
        session = aqua_session(run, self.log, "manual", "boot", "a" * 64, "b" * 64)
        self.assertEqual(session.domain, "gui/501")
        self.assertEqual(len(run.calls), 3)
        self.assertEqual(self.clock.now - 1000, 2 * pad_userland.REGISTRATION_POLL)
        self.assertIn("First-login registration in progress. Rechecking for up to 120 s.", run.lines)

    def test_pending_registration_in_the_new_stage_wording_is_also_waited_for(self):
        wrapped = result(1, READY + "piano-userland: Piano Monitor --check: piano-first-login: "
                         "registration pending for uid 502\n")
        run = FakeRun([wrapped, result(0, READY + OK_TAIL)])
        self.assertEqual(aqua_session(run, self.log, "manual").domain, "gui/501")
        self.assertEqual(len(run.calls), 2)

    def test_registration_still_pending_after_120_s_fails_userland(self):
        failed = result(1, READY, PENDING_STDERR)
        run = FakeRun([failed])
        with self.assertRaisesRegex(ValueError, "Userland manual Aqua verification failed"):
            aqua_session(run, self.log, "manual")
        self.assertGreaterEqual(self.clock.now - 1000, pad_userland.REGISTRATION_WAIT)
        self.assertLessEqual(self.clock.now - 1000, pad_userland.REGISTRATION_WAIT + pad_userland.REGISTRATION_POLL)
        self.assertEqual(len(run.calls), pad_userland.REGISTRATION_WAIT // pad_userland.REGISTRATION_POLL + 1)
        self.assertIn("First-login registration still pending after 120 s.", run.lines)

    def test_other_check_failures_are_not_retried(self):
        run = FakeRun([result(1, READY + "piano-userland: --check done: failed (changed:)\n",
                              "piano-first-login: registration failed or interrupted for uid 501\n")])
        with self.assertRaises(ValueError):
            aqua_session(run, self.log, "manual")
        self.assertEqual(len(run.calls), 1)
        self.assertEqual(self.clock.now, 1000)

    def test_session_change_retry_is_kept(self):
        changed = result(75, "PIANO_AQUA_CHANGED\n")
        run = FakeRun([changed, result(0, READY + OK_TAIL)])
        self.assertEqual(aqua_session(run, self.log, "manual").domain, "gui/501")
        self.assertEqual(len(run.calls), 2)


def ring(total):
    return struct.pack("<6I2Q", 0x31524650, 1, 56, 32, 16, 0, total, total).hex()


class PanelWakeTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        (self.root / "repo/tooling/native").mkdir(parents=True)
        (self.root / "repo/tooling/native/piano-input.py").write_text(HELPER)
        self.log = self.root / "gui.log"
        self.clock = Clock()
        for name in ("monotonic", "sleep"):
            patcher = patch.object(pad_gui_alive, name, getattr(self.clock, name))
            patcher.start()
            self.addCleanup(patcher.stop)

    def inputs(self):
        path = self.root / "input.jsonl"
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []

    def dark_until_woken(self, run):
        frames = [500]

        def probe(_run, _log, _deadline, mode, _boot, *args):
            if mode != "final":
                run.calls.append("panel-sample")
            if mode == "final":
                return {"LOG": [json.dumps({"count": 0, "finished": 1})], "CDHASH": ["90" * 20]}
            if self.inputs():
                frames[0] += 7
            return {"WS": ["177 1796520100"], "DPU": ["state=on display=off"], "FLIP_RING": [ring(frames[0])]}
        return patch.object(pad_gui_alive, "probe", side_effect=probe)

    def test_dark_lock_screen_is_woken_before_frames_are_counted(self):
        run = FakeRun([None], self.root, "/fixture/input")
        with self.dark_until_woken(run):
            verify_gui_alive(run, BOOT, {"90" * 20}, self.log, self.clock.now + pad_gui_alive.GUI_TIMEOUT)
        motions = self.inputs()
        self.assertEqual(motions, [["--device", "/fixture/input", "move", "1", "0"],
                                   ["--device", "/fixture/input", "move", "-1", "0"],
                                   ["--device", "/fixture/input", "key", "shift"]])
        self.assertTrue(any("after 1 panel wake(s)" in line for line in run.lines), run.lines)
        self.assertIn("[panel wake] pointer nudge and shift keystroke sent", self.log.read_text())

    def test_panel_scanout_wakes_a_dark_panel(self):
        run = FakeRun([None], self.root, "/fixture/input")
        with self.dark_until_woken(run):
            verify_panel_scanout(run, BOOT, self.log)
        self.assertEqual(len(self.inputs()), 3)
        self.assertTrue(any(line.endswith("after a panel wake") for line in run.lines), run.lines)

    def test_advancing_frames_need_no_input(self):
        run = FakeRun([None], self.root, "/fixture/input")
        frames = [500]

        def probe(_run, _log, _deadline, mode, _boot, *args):
            if mode == "final":
                return {"LOG": [json.dumps({"count": 0, "finished": 1})], "CDHASH": ["90" * 20]}
            frames[0] += 3
            return {"WS": ["177 1796520100"], "DPU": ["state=on"], "FLIP_RING": [ring(frames[0])]}
        with patch.object(pad_gui_alive, "probe", side_effect=probe):
            verify_gui_alive(run, BOOT, {"90" * 20}, self.log, self.clock.now + pad_gui_alive.GUI_TIMEOUT)
        self.assertEqual(self.inputs(), [])

    def test_without_an_input_device_a_dark_panel_still_fails(self):
        run = FakeRun([None], self.root, None)
        with self.dark_until_woken(run), self.assertRaisesRegex(GuiUnverified, "did not advance"):
            verify_gui_alive(run, BOOT, {"90" * 20}, self.log, self.clock.now + pad_gui_alive.GUI_TIMEOUT)
        self.assertEqual(self.inputs(), [])

    def test_wake_failure_is_logged_not_fatal(self):
        (self.root / "repo/tooling/native/piano-input.py").write_text("raise SystemExit(3)\n")
        run = FakeRun([None], self.root, "/fixture/input")
        self.assertFalse(wake_panel(run, self.log))
        self.assertIn("[panel wake unavailable: CalledProcessError]", self.log.read_text())

    def test_panel_scanout_holds_the_display_until_the_gate_ends(self):
        run = FakeRun([None], self.root, "/fixture/input")
        with self.dark_until_woken(run):
            verify_panel_scanout(run, BOOT, self.log)
        hold = f"/usr/bin/nohup /usr/bin/caffeinate -d -u -t {PANEL_HOLD_SECONDS} </dev/null >/dev/null 2>&1 & echo $!"
        self.assertEqual(run.calls[0], hold)
        self.assertLess(run.calls.index(hold), run.calls.index("panel-sample"))
        self.assertEqual(run.calls[-1], "/bin/kill 456 2>/dev/null; /bin/true")
        log = self.log.read_text()
        self.assertIn(f"[panel hold] caffeinate -d -u -t {PANEL_HOLD_SECONDS} running as PID 456", log)
        self.assertIn("[panel hold] caffeinate 456 released", log)

    def test_failed_panel_scanout_still_releases_the_display_hold(self):
        run = FakeRun([None], self.root, None)
        with self.dark_until_woken(run), self.assertRaisesRegex(GuiUnverified, "did not advance"):
            verify_panel_scanout(run, BOOT, self.log)
        self.assertEqual(run.calls[-1], "/bin/kill 456 2>/dev/null; /bin/true")
        self.assertIn("[panel hold] caffeinate 456 released", self.log.read_text())


if __name__ == "__main__":
    unittest.main()
