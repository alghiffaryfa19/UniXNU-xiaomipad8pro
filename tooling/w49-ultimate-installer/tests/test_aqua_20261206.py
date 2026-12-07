"""Replays of the three 2026-12-06 "userland-mismatch" STOPs, from the run folders' own probe output.

1. pad1 has no auto-login: the deploy probe sat 180 s at the login window, then its last
   sample got a sub-second timeout and failed (exit 69). Now the HID login is typed first.
2. pad1 boot 2: --check ok, but the login-window DPU frames stood still on a dark panel.
   Now the probe is rechecked with panel wakes, else the GUI gate's verified scanout counts.
3. pad2 boot 2: Piano Monitor's main-app registration never completes (FIXLIST 48) while
   every per-user agent is loaded in gui/501. Now that is a recorded WARNING.
"""
import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import pad_install
import pad_userland
from pad_userland import aqua_session, qualify_session

FIXTURES = Path(__file__).resolve().parent / "fixtures/aqua-20261206"
BOOT = "4CCF02BF-AE11-48E6-9366-C422C68E05F2"
PINS = (BOOT, "a" * 64, "b" * 64)
HELPER = r'''import json, sys
from pathlib import Path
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

    def strftime(self, fmt):
        return "00:00:00"


def result(code, stdout, stderr=""):
    return SimpleNamespace(returncode=code, stdout=stdout, stderr=stderr)


def fixture(name):
    return result(int((FIXTURES / f"{name}.exit").read_text()), (FIXTURES / f"{name}.stdout").read_text(),
                  (FIXTURES / f"{name}.stderr").read_text())


def manifest(name):
    return (FIXTURES / f"{name}.manifest.tsv").read_text()


class FakeRun:
    def __init__(self, root, results, device="/fixture/input"):
        self.results = list(results)
        self.calls = []
        self.lines = []
        self.run = root / "run"
        self.run.mkdir(exist_ok=True)
        self.repo = root / "repo"
        self.args = SimpleNamespace(input_device=device, login_secret=None)
        self.gui_verified_session = None

    def remote(self, command, log, **kwargs):
        self.calls.append((command, kwargs))
        item = self.results.pop(0) if len(self.results) > 1 else self.results[0]
        return item(kwargs) if callable(item) else item

    def log(self, line):
        self.lines.append(line)


class Base(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        (self.root / "repo/tooling/native").mkdir(parents=True)
        (self.root / "repo/tooling/native/piano-input.py").write_text(HELPER)
        self.log = self.root / "run-boot" / "agents.log"
        self.log.parent.mkdir()
        self.clock = Clock()
        patcher = patch.object(pad_userland, "time", self.clock)
        patcher.start()
        self.addCleanup(patcher.stop)

    def inputs(self):
        path = self.root / "input.jsonl"
        return [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []


class NoAutoLoginDeployTests(Base):
    """Cause 1: run 20261206-161114-pad1-ya1v2ohe, userland/aqua.log."""

    def recorded_probes(self):
        rows = [line.split("\t") for line in (FIXTURES / "pad1-no-autologin-deploy.tsv").read_text().splitlines()]
        probes = []
        for code, stdout, stderr in rows:
            out = "" if stdout == "-" else stdout.replace("|", "\t") + "\n"
            probes.append(result(int(code), out, "" if stderr == "-" else stderr + "\n"))
        return probes

    def test_recorded_run_now_types_the_login_and_deploys_into_aqua(self):
        probes = self.recorded_probes()
        self.assertEqual(probes[-1].returncode, 69)
        waiting = [p for p in probes if "PIANO_AQUA" not in p.stdout and p.returncode == 1]
        pending = [p for p in probes if "PIANO_AQUA\tPENDING\t?\t-\t" in p.stdout]
        self.assertTrue(waiting and pending)
        logged_in = []
        ready = result(0, "PIANO_AQUA\tREADY\t?\tleo:501\t0\n", "autoLoginUser preference unavailable\n")
        run = FakeRun(self.root, [])
        sequence = waiting + pending[:1]

        def remote(command, log, **kwargs):
            run.calls.append((command, kwargs))
            if logged_in:
                return ready
            return sequence.pop(0) if len(sequence) > 1 else sequence[0]
        run.remote = remote
        session = aqua_session(run, self.log, "deploy", BOOT, login=lambda: logged_in.append(1) or True)
        self.assertEqual(logged_in, [1])
        self.assertEqual(session.domain, "gui/501")
        self.assertTrue(any("Typing the HID login before live deployment" in line for line in run.lines), run.lines)
        self.assertTrue(any(line.startswith("Aqua READY for console user leo in gui/501") for line in run.lines))
        self.assertLess(self.clock.now - 1000, 180)

    def test_without_a_secret_the_recorded_window_still_deploys_pending_with_a_full_last_sample(self):
        # The recorded failure: the sample in the last second timed out (exit 124 -> 69).
        pending = self.recorded_probes()[-2]

        def ssh(kwargs):
            return pending if kwargs["timeout"] >= 5 else result(69, "", "No SSH destination ready for pad1\n")
        run = FakeRun(self.root, [ssh])
        session = aqua_session(run, self.log, "deploy", BOOT)
        self.assertIsNone(session.domain)
        self.assertTrue(all(kwargs["timeout"] == pad_userland.DEPLOY_PROBE_TIMEOUT for _, kwargs in run.calls))
        self.assertTrue(any("Aqua PENDING after 180 s (login window, auto-login preference unavailable)" in line
                            for line in run.lines), run.lines)

    def test_failed_login_falls_back_to_the_pending_deploy(self):
        run = FakeRun(self.root, [result(0, "PIANO_AQUA\tPENDING\t-\t-\t50\n")])
        calls = []
        session = aqua_session(run, self.log, "deploy", BOOT, login=lambda: calls.append(1) or False)
        self.assertEqual(calls, [1])
        self.assertIsNone(session.domain)
        self.assertEqual(len(run.calls), 2)

    def test_login_helper_error_is_logged_and_not_fatal(self):
        def broken():
            raise OSError("input port gone")
        run = FakeRun(self.root, [result(0, "PIANO_AQUA\tPENDING\t-\t-\t50\n")])
        self.assertIsNone(aqua_session(run, self.log, "deploy", BOOT, login=broken).domain)
        self.assertIn("HID login before deployment did not complete (OSError).", run.lines)

    def test_configured_auto_login_is_never_typed_over(self):
        run = FakeRun(self.root, [result(0, "PIANO_AQUA\tPENDING\tleo\t-\t50\n")])
        calls = []
        session = aqua_session(run, self.log, "deploy", BOOT, login=lambda: calls.append(1))
        self.assertEqual(calls, [])
        self.assertIsNone(session.domain)
        self.assertGreaterEqual(self.clock.now - 1000, 180)

    def test_unreachable_tablet_still_fails(self):
        run = FakeRun(self.root, [result(69, "", "No SSH destination ready for pad1\n")])
        with self.assertRaisesRegex(ValueError, "Cannot verify the console Aqua session after 180 s"):
            aqua_session(run, self.log, "deploy", BOOT, login=lambda: True)

    def deploy_boot(self, desk_login):
        install = pad_install.Install.__new__(pad_install.Install)
        install.run = self.root / "run"
        install.args = SimpleNamespace(login_secret=Path("/fixture/secret"), input_device="/fixture/input")
        install.resume_identity = None
        install.rollback_plan = None
        install.expected_userland = {}
        install.log = lambda line: None
        seen = {}

        def fake_deploy(run, changes, **kwargs):
            seen.update(kwargs)
            seen["result"] = kwargs["login"]()
            return None, True
        identity = SimpleNamespace(session=BOOT, epoch=1)
        with patch.object(pad_install, "deploy", fake_deploy), \
                patch.object(pad_install, "desk_login", return_value=desk_login) as script, \
                patch.object(pad_install.pad_gui_alive, "pre_deploy_reports", return_value=[]), \
                patch.object(install, "ensure_keep_awake", create=True) as awake, \
                patch.object(install, "finish_deployment_boot", create=True) as finish:
            self.assertEqual(install.deploy_boot(identity, {}, install.run / "boot-01"), "DEPLOYED")
        folder = install.run / "boot-01"
        script.assert_called_once_with(install, folder / "desk-login.log")
        self.assertEqual(awake.call_args_list, [((folder / "agents.log",),)] if desk_login else [])
        self.assertTrue(callable(seen["login"]))
        self.assertEqual(seen["result"], desk_login)
        finish.assert_called_once_with(identity, folder, try_login=not desk_login)

    def test_deploy_boot_hands_the_probe_a_login_through_desk_login(self):
        # 12-07: the probe's login is desk-login.sh over the installer's SSH transport and the run's input device.
        # A proven login keeps the tablet awake for the deployment and needs no second login afterwards.
        self.deploy_boot(True)

    def test_deploy_boot_keeps_the_later_login_when_desk_login_fails(self):
        self.deploy_boot(False)

    def test_wrong_secret_path_is_a_clear_argument_error(self):
        argv = ["pad-install.sh", "--pad", "pad1", "--resume", str(self.root), "--login-secret",
                str(self.root / "missing.secret"), "--input-device", "/fixture/input"]
        stderr = io.StringIO()
        with patch.object(sys, "argv", argv), contextlib.redirect_stderr(stderr), self.assertRaises(SystemExit):
            pad_install.parse_args()
        self.assertIn("--login-secret requires a readable file", stderr.getvalue())


class DarkLoginWindowTests(Base):
    """Cause 2: run 20261206-153718-pad1-mj35h_ev, boot-02/agents.log."""

    def advanced(self):
        stalled = fixture("pad1-frames")
        return result(0, stalled.stdout + "PIANO_LOGIN_FRAMES\t500\t507\n")

    def test_recorded_dark_panel_passes_after_a_panel_wake(self):
        run = FakeRun(self.root, [fixture("pad1-frames"), self.advanced()])
        session = aqua_session(run, self.log, "manual", *PINS)
        self.assertIsNone(session.domain)
        self.assertEqual(session.warnings, ())
        self.assertEqual(len(run.calls), 2)
        self.assertGreaterEqual(len(self.inputs()), 2)
        self.assertEqual(self.inputs()[:2], [["--device", "/fixture/input", "move", "1", "0"],
                                             ["--device", "/fixture/input", "move", "-1", "0"]])
        self.assertTrue(any("frames advanced after" in line for line in run.lines), run.lines)
        pending = qualify_session(run, manifest("pad1-frames"), session, self.log)
        self.assertIsInstance(pending, list)
        self.assertTrue(any("deferred by --check" in line for line in run.lines))

    def test_still_dark_after_wakes_counts_the_gui_gate_of_the_same_boot_as_a_warning(self):
        run = FakeRun(self.root, [fixture("pad1-frames")])
        run.gui_verified_session = BOOT
        session = aqua_session(run, self.log, "manual", *PINS)
        self.assertEqual(len(run.calls), 1 + pad_userland.FRAME_RETRIES)
        self.assertEqual(len(session.warnings), 1)
        self.assertIn("GUI gate verified on this boot", session.warnings[0])
        qualify_session(run, manifest("pad1-frames"), session, self.log)
        self.assertTrue(any(line.startswith("WARNING: Login window DPU frames") for line in run.lines))
        self.assertIn("Login window DPU frames did not advance", (run.run / "warnings.log").read_text())

    def test_frozen_panel_without_gui_gate_evidence_still_fails(self):
        run = FakeRun(self.root, [fixture("pad1-frames")])
        with self.assertRaisesRegex(ValueError, "Userland manual Aqua verification failed"):
            aqua_session(run, self.log, "manual", *PINS)
        self.assertEqual(len(run.calls), 1 + pad_userland.FRAME_RETRIES)

    def test_gui_gate_of_another_boot_does_not_count(self):
        run = FakeRun(self.root, [fixture("pad1-frames")])
        run.gui_verified_session = "00000000-0000-4000-8000-000000000009"
        with self.assertRaisesRegex(ValueError, "Userland manual Aqua verification failed"):
            aqua_session(run, self.log, "manual", *PINS)

    def test_a_failed_check_with_frozen_frames_is_never_rescued(self):
        stalled = fixture("pad1-frames")
        broken = result(1, stalled.stdout.replace("--check done: ok", "--check done: failed"), stalled.stderr)
        run = FakeRun(self.root, [broken])
        run.gui_verified_session = BOOT
        with self.assertRaises(ValueError):
            aqua_session(run, self.log, "manual", *PINS)
        self.assertEqual(len(run.calls), 1)


class PendingRegistrationTests(Base):
    """Cause 3: runs 20261206-140836-pad2-7p2z5t9k and 20261206-144041-pad2-d039n2zt, boot-02/agents.log."""

    def qualify(self, probe, name="pad2-registration-a"):
        run = FakeRun(self.root, [probe])
        session = aqua_session(run, self.log, "manual", *PINS)
        return run, session, qualify_session(run, manifest(name), session, self.log)

    def test_recorded_runs_pass_with_a_recorded_warning(self):
        for name in ("pad2-registration-a", "pad2-registration-b"):
            with self.subTest(run=name):
                run, session, pending = self.qualify(fixture(name), name)
                self.assertIsNone(pending)
                self.assertEqual(session.domain, "gui/501")
                self.assertEqual(session.registration_pending_uid, "501")
                self.assertGreaterEqual(self.clock.now - 1000, pad_userland.REGISTRATION_WAIT)
                warning = [line for line in run.lines if line.startswith("WARNING: Piano Monitor main-app")]
                self.assertEqual(len(warning), 1, run.lines)
                self.assertIn("registration still pending", (run.run / "warnings.log").read_text())
                self.assertIn("[warning] Piano Monitor main-app", self.log.read_text())

    def test_a_required_agent_not_loaded_still_fails(self):
        probe = fixture("pad2-registration-a")
        line = "piano-userland: com.unixnu.piano-camera-default: loaded in gui/501"
        self.assertIn(line, probe.stdout)
        missing = result(1, probe.stdout.replace(
            line, "piano-userland: com.unixnu.piano-camera-default: on in the manifest but not loaded in gui/501"),
            probe.stderr)
        with self.assertRaisesRegex(ValueError, "required per-user agent is not loaded"):
            self.qualify(missing)

    def test_a_required_agent_row_absent_still_fails(self):
        probe = fixture("pad2-registration-a")
        line = "piano-userland: com.unixnu.piano-osk-watch: loaded in gui/501\n"
        with self.assertRaises(ValueError):
            self.qualify(result(1, probe.stdout.replace(line, ""), probe.stderr))

    def test_any_other_check_failure_still_fails(self):
        probe = fixture("pad2-registration-a")
        extra = ("piano-userland: /usr/local/libexec/piano-osk-setup: sha256 " + "1" * 64
                 + ", the manifest's " + "2" * 64 + " (piano-osk)\n")
        for stdout, stderr in ((probe.stdout.replace("piano-userland: --check done", extra + "piano-userland: --check done"),
                                probe.stderr),
                               (probe.stdout, probe.stderr + "piano-first-login: registration check failed for uid 501\n"),
                               (probe.stdout.replace("piano-passd-policy: PASS", "piano-passd-policy: FAIL"), probe.stderr),
                               (probe.stdout, "piano-first-login: registration pending for uid 502\n"),
                               (probe.stdout + "piano-userland: com.example.unknown: loaded in gui/501\n", probe.stderr)):
            with self.subTest(stdout=stdout[-80:], stderr=stderr), self.assertRaises(ValueError):
                self.qualify(result(1, stdout, stderr))

    def test_completed_registration_needs_no_warning(self):
        probe = fixture("pad2-registration-a")
        run, session, pending = self.qualify(result(0, probe.stdout.replace("done: failed", "done: ok"), ""))
        self.assertIsNone(pending)
        self.assertEqual(session.warnings, ())
        self.assertFalse((run.run / "warnings.log").exists())


if __name__ == "__main__":
    unittest.main()
