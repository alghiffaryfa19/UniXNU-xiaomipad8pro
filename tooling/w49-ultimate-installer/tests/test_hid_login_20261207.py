"""Replay of the 2026-12-07 pad1 "userland-mismatch" STOP (run 20261207-111836-pad1, userland/aqua.log).

The tablet has no auto-login and sat at the login window (console uid 0, SecurityAgent up) although the run had
--login-secret and --input-device. The deployment probe read PENDING / auto "?" for 180 s, its last sample timed out
(exit 124) and the run stopped at "new ESP, old userland". A manual piano-input.py --device typed the password and
Finder came up within 25 s. Now the probe logs in once through tooling/native/desk-login.sh with the installer's own
SSH transport and the run's input device, then keeps waiting for the Aqua session; without a secret, or when that
login proves nothing, the recorded paths are unchanged.
"""
import subprocess
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

import pad_install
import pad_userland
from pad_userland import desk_login

BOOT = "4CCF02BF-AE11-48E6-9366-C422C68E05F2"
SECRET_TEXT = "fixture-hid-password"
STATE_LINE = "desk-login: state loginwindow (console uid 0, lock flag 0, SecurityAgent 1, Finder none)"
PROVED = "desk-login: the desktop: the Finder opened (new PID and console user confirmed) 25s after password"
UNPROVEN = "desk-login: no new Finder plus console-user proof within the login window"
TYPING = ("Console at the login window without a confirmed auto-login user. "
          "Typing the HID login before live deployment.")

# desk-login.sh's stand-in: its arguments record what reaches argv, its output is what the host may log.
SCRIPT = ("#!/bin/bash\n"
          "printf '%s\\n' \"$@\" > \"$RECORD\"\n"
          "echo run >> \"$RECORD.runs\"\n"
          f"echo '{STATE_LINE}'\n"
          "if [ -n \"${FAIL:-}\" ]; then echo '" + UNPROVEN + "' >&2; exit 1; fi\n"
          f"echo '{PROVED}'\n")


class Clock:
    def __init__(self):
        self.now = 1000.0

    def monotonic(self):
        return self.now

    def sleep(self, seconds):
        self.now += max(0, seconds)


def result(code, stdout, stderr=""):
    return SimpleNamespace(returncode=code, stdout=stdout, stderr=stderr)


def waiting():
    return result(1, "", "Waiting for 45 s of uptime\n")


def pending(waited, auto="?"):
    return result(0, f"PIANO_AQUA\tPENDING\t{auto}\t-\t{waited}\n", "autoLoginUser preference unavailable\n")


def ready(waited=0):
    return result(0, f"PIANO_AQUA\tREADY\t?\tleo:501\t{waited}\n", "autoLoginUser preference unavailable\n")


TIMED_OUT = result(124, "", "")
UNREACHABLE = result(69, "", "No SSH destination ready for pad1\n")


class FakeRun:
    """What deploy_boot, deployment_session and desk_login use of the installer."""

    def __init__(self, root, results):
        self.root = root
        self.results = list(results)
        self.calls = []
        self.lines = []
        self.folder = root / "run" / "boot-01"
        self.folder.mkdir(parents=True)
        self.run = self.folder.parent
        self.repo = root / "repo"
        (self.repo / "tooling/native").mkdir(parents=True)
        self.script = self.repo / "tooling/native/desk-login.sh"
        self.script.write_text(SCRIPT)
        self.record = root / "argv.txt"
        self.args = SimpleNamespace(input_device="/fixture/input", login_secret=self.repo / "private" / "hid.secret")
        self.args.login_secret.parent.mkdir()
        self.args.login_secret.write_text(SECRET_TEXT + "\n")
        self.ssh_args = ["/usr/bin/ssh", "-T", "-i", str(root / "out/desk-dev/id_ed25519"), "-o", "BatchMode=yes"]
        self.target = "leo@fixture%en7"
        self.env = dict(RECORD=str(self.record))
        self.resume_identity = None
        self.rollback_plan = None
        self.expected_userland = {}
        self.ensure_keep_awake = Mock()
        self.finish_deployment_boot = Mock()

    def resolve_ssh_target(self, log, deadline, **options):
        self.calls.append(("resolve", deadline, options))
        return self.target

    def log(self, line):
        self.lines.append(line)

    def remote(self, command, log, **kwargs):
        self.calls.append((command, kwargs))
        item = self.results.pop(0) if len(self.results) > 1 else self.results[0]
        return item(kwargs) if callable(item) else item

    def argv(self):
        return self.record.read_text().splitlines() if self.record.exists() else None

    def runs(self):
        marker = self.root / "argv.txt.runs"
        return len(marker.read_text().splitlines()) if marker.exists() else 0


class Base(unittest.TestCase):
    def setUp(self):
        self.root = Path(tempfile.mkdtemp())
        self.clock = Clock()
        patcher = patch.object(pad_userland, "time", self.clock)
        patcher.start()
        self.addCleanup(patcher.stop)

    def deploy_boot(self, run):
        """deploy_boot as the installer runs it, with deploy() reduced to its Aqua wait over the probe samples."""
        seen = {}

        def fake_deploy(run, changes, **kwargs):
            seen["session"] = pad_userland.deployment_session(run, run.folder / "aqua.log", kwargs["boot_session"],
                                                              login=kwargs["login"])
            return None, False
        with patch.object(pad_install, "deploy", fake_deploy), \
                patch.object(pad_install.pad_gui_alive, "pre_deploy_reports", return_value=[]):
            outcome = pad_install.Install.deploy_boot(run, SimpleNamespace(session=BOOT, epoch=1), {}, run.folder)
        return outcome, seen.get("session")

    def assert_secret_nowhere(self, *texts):
        for text in texts:
            self.assertNotIn(SECRET_TEXT, text)


class DeskLoginTests(Base):
    def setUp(self):
        super().setUp()
        self.run = FakeRun(self.root, [])
        self.log = self.run.folder / "desk-login.log"

    def test_the_script_gets_the_installers_transport_and_the_runs_device(self):
        self.assertTrue(desk_login(self.run, self.log))
        self.assertEqual(self.run.argv(), ["--ssh", " ".join([*self.run.ssh_args, "leo@fixture%en7"]), "--device",
                                           "/fixture/input", "--secret", str(self.run.args.login_secret),
                                           "--now", "--timeout", "150"])
        self.assertEqual(self.run.calls, [("resolve", 1010, {})])
        self.assertEqual(self.log.read_text(), f"{STATE_LINE}\n{PROVED}\n[exit 0]\n")

    def test_the_secret_is_a_file_to_the_script_and_never_argv_or_log(self):
        desk_login(self.run, self.log)
        self.assertIn(str(self.run.args.login_secret), self.run.record.read_text())   # the path is all it is told
        self.assert_secret_nowhere(self.run.record.read_text(), self.log.read_text())

    def test_failed_login_keeps_its_reason_and_is_false(self):
        self.run.env["FAIL"] = "1"
        self.assertFalse(desk_login(self.run, self.log))
        self.assertEqual(self.log.read_text(), f"{STATE_LINE}\n{UNPROVEN}\n[exit 1]\n")

    def test_no_destination_or_a_word_needing_quotes_never_runs_the_script(self):
        self.run.target = None
        with self.assertRaisesRegex(ValueError, "No SSH destination for the HID login"):
            desk_login(self.run, self.log)
        self.run.target = "leo@fixture%en7"
        self.run.ssh_args[2] = str(self.root / "key with spaces")
        with self.assertRaisesRegex(ValueError, "not whitespace-separated plain words"):
            desk_login(self.run, self.log)
        self.assertIsNone(self.run.argv())

    def test_a_script_that_does_not_end_is_stopped_and_reported(self):
        with patch.object(pad_userland.subprocess, "run",
                          side_effect=subprocess.TimeoutExpired(["desk-login.sh"], 180)) as spawn:
            self.assertFalse(desk_login(self.run, self.log))
        self.assertEqual(spawn.call_args.kwargs["timeout"],
                         pad_userland.DESK_LOGIN_TIMEOUT + pad_userland.DESK_LOGIN_GRACE)
        self.assertEqual(self.log.read_text(), "desk-login.sh did not end within its budget\n[exit 124]\n")


class ProbeTests(Base):
    def test_the_recorded_window_logs_in_once_through_hid_then_sees_aqua_ready(self):
        self.run = FakeRun(self.root, [waiting(), pending(52), pending(57)])
        sample = self.run.remote

        def remote(command, log, **kwargs):
            # Once the script proved the login the console is leo's (the 12-07 manual login: Finder in 25 s).
            if self.run.record.exists():
                return ready(round(self.clock.now - 1000))
            return sample(command, log, **kwargs)
        self.run.remote = remote
        outcome, session = self.deploy_boot(self.run)
        self.assertEqual(outcome, "DEPLOYED")
        self.assertEqual(session.domain, "gui/501")
        self.assertEqual(self.run.runs(), 1)
        argv = self.run.argv()
        self.assertEqual(argv[:4], ["--ssh", " ".join([*self.run.ssh_args, "leo@fixture%en7"]), "--device", "/fixture/input"])
        self.assertEqual(argv[4:], ["--secret", str(self.run.args.login_secret), "--now", "--timeout", "150"])
        for line in (TYPING, "Aqua: logged in through HID"):
            self.assertIn(line, self.run.lines)
        self.assertRegex(" ".join(self.run.lines), r"Aqua READY for console user leo in gui/501 after \d+ s\.")
        self.assertEqual(self.run.ensure_keep_awake.call_args_list, [((self.run.folder / "agents.log",),)])
        self.assertEqual(self.run.finish_deployment_boot.call_args.kwargs, {"try_login": False})
        self.assert_secret_nowhere(" ".join(self.run.lines), (self.run.folder / "desk-login.log").read_text())

    def test_failed_login_keeps_the_recorded_stop(self):
        # The recorded end of the 12-07 run: PENDING at the window, then the last sample times out (exit 124).
        self.run = FakeRun(self.root, [waiting(), pending(52), pending(57), TIMED_OUT])
        self.run.env["FAIL"] = "1"
        outcome, _ = self.deploy_boot(self.run)
        self.assertEqual(outcome, "FAIL userland-mismatch")
        self.assertIn("userland-mismatch: Cannot verify the console Aqua session after 180 s (exit 124). "
                      f"See {self.run.folder / 'aqua.log'}", self.run.lines)
        self.assertNotIn("Aqua: logged in through HID", self.run.lines)
        self.run.ensure_keep_awake.assert_not_called()
        self.run.finish_deployment_boot.assert_not_called()
        self.assertEqual(self.run.runs(), 1)      # once for the wait, not once per sample

    def test_failed_login_at_a_manual_window_still_deploys_pending(self):
        self.run = FakeRun(self.root, [pending(50, "-")])
        self.run.env["FAIL"] = "1"
        outcome, session = self.deploy_boot(self.run)
        self.assertEqual(outcome, "DEPLOYED")
        self.assertIsNone(session.domain)
        self.assertIn("Aqua PENDING after 50 s (manual login). Deploying files and system jobs. "
                      "Per-user plists load at login.", self.run.lines)
        self.assertNotIn("Aqua: logged in through HID", self.run.lines)
        self.run.ensure_keep_awake.assert_not_called()

    def test_without_a_secret_or_device_nothing_is_typed(self):
        cases = (([pending(50, "-")], "DEPLOYED"), ([UNREACHABLE], "FAIL userland-mismatch"))
        with patch.object(pad_install, "desk_login") as script:
            for index, (probes, outcome) in enumerate(cases):
                with self.subTest(outcome=outcome):
                    self.run = FakeRun(self.root / f"window-{index}", probes)
                    self.run.args = SimpleNamespace(input_device=None, login_secret=None)
                    self.assertEqual(self.deploy_boot(self.run)[0], outcome)
                    self.assertNotIn(TYPING, " ".join(self.run.lines))
                    self.assertEqual(self.run.runs(), 0)
            script.assert_not_called()
        self.assertIn("Cannot verify the console Aqua session after 180 s (exit 69)", " ".join(self.run.lines))


if __name__ == "__main__":
    unittest.main()
