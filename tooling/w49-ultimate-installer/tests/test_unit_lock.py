"""Exercise the installer's unit lock with only local processes and files."""

from argparse import Namespace
from contextlib import contextmanager
import os
from pathlib import Path
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from pad_install import INTERRUPT_SIGNALS, Install, Stop, UNITS

HERE = Path(__file__).resolve().parent
RUNNER = """
import os
from pathlib import Path
import signal
import sys
from time import sleep
from unittest.mock import patch

import pad_install

rename_lock_exclusive = pad_install.rename_lock_exclusive
phase = os.environ['TEST_LOCK_INTERRUPT_PHASE']
ready = Path(os.environ['TEST_LOCK_READY'])

def signal_during_rename(source, target):
    rename_lock_exclusive(source, target)
    publishing = target.name.startswith('piano-tablet-')
    if (phase == 'publish' and publishing) or (phase == 'release' and not publishing):
        os.kill(os.getpid(), signal.SIGTERM)

def execute(run):
    with run.locks():
        run.maintenance_active = True
        if phase == 'command':
            worker = 'import os, pathlib, sys, time; pathlib.Path(sys.argv[1]).write_text(str(os.getpid())); time.sleep(15)'
            run.command([sys.executable, '-B', '-c', worker, ready], run.run / 'fixture.log')
        elif phase == 'hold':
            ready.touch()
            sleep(15)

start = Path(os.environ['TEST_LOCK_START'])
while not start.exists():
    sleep(0.01)
with patch.object(pad_install.Install, 'execute', execute), patch.object(pad_install, 'rename_lock_exclusive', signal_during_rename):
    sys.exit(pad_install.main())
"""


class UnitLockTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="unit-lock-", dir=HERE)
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.locks = self.root / "locks"
        self.locks.mkdir()
        self.start = self.root / "start"
        self.lock = self.locks / f"piano-tablet-{UNITS['pad1'].serial}.lock"
        self.owner = self.lock / "owner"
        self.env = dict(os.environ, PAD_INSTALL_LOCK_DIR=str(self.locks), PAD_INSTALL_RUNS=str(self.root / "runs"))
        with patch.dict(os.environ, self.env):
            self.run = Install(Namespace(pad="pad1"))

    def seed_dead_owner(self):
        with subprocess.Popen([sys.executable, "-B", "-c", "pass"]) as dead:
            self.assertEqual(dead.wait(timeout=5), 0)
        self.lock.mkdir(mode=0o700)
        self.owner.write_text(f"pad-install pad1 pid={dead.pid} run=/fixture/previous\n")
        return dead.pid

    @contextmanager
    def installer(self, name, phase):
        ready = self.root / name
        env = dict(self.env, TEST_LOCK_START=str(self.start), TEST_LOCK_READY=str(ready),
                   TEST_LOCK_INTERRUPT_PHASE=phase)
        command = [sys.executable, "-B", "-c", RUNNER, "--pad", "pad1", "--esp", str(self.root)]
        with subprocess.Popen(command, cwd=HERE.parent, env=env, stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True) as process:
            try:
                yield process, ready
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.communicate(timeout=5)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.communicate(timeout=5)

    def wait_for(self, condition):
        deadline = time.monotonic() + 5
        while not condition() and time.monotonic() < deadline:
            time.sleep(0.01)
        self.assertTrue(condition(), "local installer fixture did not reach the requested state")

    def test_unexpected_exception_releases_lock_for_retry(self):
        with self.assertRaisesRegex(RuntimeError, "synthetic failure"), self.run.locks():
            self.run.maintenance_active = True
            raise RuntimeError("synthetic failure")
        self.assertFalse(list(self.locks.iterdir()))
        with self.run.locks():
            self.assertIn(f"pid={os.getpid()}", self.owner.read_text())
        self.assertFalse(list(self.locks.iterdir()))

    def test_failed_owner_write_preserves_existing_stale_owner(self):
        self.seed_dead_owner()
        previous = self.owner.read_bytes()
        with patch.object(Path, "write_text", side_effect=OSError("synthetic failure")):
            with self.assertRaisesRegex(OSError, "synthetic failure"), self.run.locks():
                self.fail("lock acquired despite the failed owner write")
        self.assertEqual(self.owner.read_bytes(), previous)
        self.assertEqual(list(self.locks.iterdir()), [self.lock])

    def test_unproven_owner_death_does_not_reclaim(self):
        self.lock.mkdir(mode=0o700)
        for record in (None, "pad-install pad1 pid=0\n", "pad-install pad1 pid=9999999999999\n"):
            with self.subTest(record=record):
                if record is not None:
                    self.owner.write_text(record)
                with self.assertRaisesRegex(Stop, "owner PID unavailable"), self.run.locks():
                    self.fail("lock acquired without a valid PID")
        self.owner.write_text(f"pad-install pad1 pid={os.getpid()}\n")
        with patch("pad_install.os.kill", side_effect=PermissionError):
            with self.assertRaisesRegex(Stop, f"owner PID {os.getpid()}"), self.run.locks():
                self.fail("lock acquired without proving the owner was dead")

    def test_only_one_process_reclaims_the_stale_lock(self):
        dead_pid = self.seed_dead_owner()
        (self.lock / "previous-attempt").touch()
        with self.installer("first", "hold") as first, self.installer("second", "hold") as second:
            self.start.touch()
            self.wait_for(lambda: any(ready.exists() for _, ready in (first, second)))
            winner, loser = (first[0], second[0]) if first[1].exists() else (second[0], first[0])
            refused, _ = loser.communicate(timeout=5)
            self.assertEqual(loser.returncode, 1, refused)
            self.assertIn(f"Tablet lock is held: {self.lock} (owner PID {winner.pid})", refused)
            self.assertIn(f"pid={winner.pid}", self.owner.read_text())
            winner.terminate()
            accepted, _ = winner.communicate(timeout=5)
            self.assertIn(f"Reclaimed stale tablet lock {self.lock} (PID {dead_pid} is absent)", accepted)
        self.assertFalse(list(self.locks.iterdir()))

    def test_termination_signals_release_lock_during_a_command(self):
        self.start.touch()
        for sig in INTERRUPT_SIGNALS:
            with self.subTest(sig=sig), self.installer(sig.name, "command") as (process, ready):
                self.wait_for(lambda: ready.exists() and ready.stat().st_size > 0)
                command_pid = int(ready.read_text())
                process.send_signal(sig)
                output, _ = process.communicate(timeout=5)
                self.assertEqual(process.returncode, 1, output)
                self.assertIn("STOP: interrupted", output)
                self.assertFalse(list(self.locks.iterdir()))
                with self.assertRaises(ProcessLookupError):
                    os.kill(command_pid, 0)

    def test_signal_at_publication_or_removal_still_releases_lock(self):
        self.start.touch()
        for phase in ("publish", "release"):
            with self.subTest(phase=phase), self.installer(phase, phase) as (process, _):
                output, _ = process.communicate(timeout=5)
                self.assertEqual(process.returncode, 1, output)
                self.assertIn("STOP: interrupted", output)
                self.assertFalse(list(self.locks.iterdir()))

    def test_next_run_reclaims_after_sigkill(self):
        self.start.touch()
        with self.installer("killed", "hold") as (process, ready):
            self.wait_for(ready.exists)
            process.kill()
            process.communicate(timeout=5)
            self.assertEqual(process.returncode, -signal.SIGKILL)
        self.assertIn(f"pid={process.pid}", self.owner.read_text())
        with self.run.locks():
            self.assertIn(f"pid={os.getpid()}", self.owner.read_text())
        self.assertFalse(list(self.locks.iterdir()))


if __name__ == "__main__":
    unittest.main()
