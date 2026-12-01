#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline test using a stand-in console and test-owned processes for STOP/CONT."""

import contextlib
import os
from pathlib import Path
import signal
import subprocess
import tempfile
import time
import unittest

SCRIPT = Path(__file__).with_name('piano-lw-quiet.sh')
STUBS = {
    'sysctl': 'cat "$MODEL/bootargs"',
    'stat': 'cat "$MODEL/console"',
    'pgrep': 'echo probe >> "$MODEL/trace"; cat "$MODEL/audio"',
    'logger': 'echo "$*" >> "$MODEL/trace"',
    'sleep': '''echo "sleep $1" >> "$MODEL/trace"
while [ ! -f "$MODEL/step" ]; do /bin/sleep .02; done
rm -f "$MODEL/step"''',
}


class LoginWindowQuietTest(unittest.TestCase):
    def test_login_logout_replacement_and_shutdown(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name, script in STUBS.items():
                path = root / name
                path.write_text('#!/bin/sh\n' + script + '\n')
                path.chmod(0o755)
            def put(name, value):
                (root / name).write_text(f'{value}\n')

            def until(predicate):
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    if predicate():
                        return
                    time.sleep(.02)
                self.fail((root / 'trace').read_text())

            def trace():
                return (root / 'trace').read_text().splitlines()

            def step_to_sleep(number):
                (root / 'step').touch()
                until(lambda: sum(line.startswith('sleep ') for line in trace()) == number)

            def stopped(pid):
                state = subprocess.check_output(['/bin/ps', '-o', 'state=', '-p', str(pid)], text=True)
                return state.strip().startswith('T')

            env = {**os.environ, 'MODEL': tmp, 'PATH': f'{tmp}:/usr/bin:/bin'}
            put('bootargs', 'piano-lw-quiet=0')
            subprocess.run(['/bin/sh', SCRIPT], env=env, check=True, timeout=5)
            self.assertFalse((root / 'trace').exists())

            put('bootargs', '')
            put('console', 'root')
            put('audio', '')
            (root / 'trace').touch()
            first = subprocess.Popen(['/bin/sleep', '60'])
            second = subprocess.Popen(['/bin/sleep', '60'])
            daemon = subprocess.Popen(['/bin/sh', SCRIPT], env=env, start_new_session=True)
            try:
                until(lambda: 'sleep 1' in trace())
                put('audio', first.pid)
                step_to_sleep(2)
                until(lambda: stopped(first.pid))
                step_to_sleep(3)
                step_to_sleep(4)
                self.assertEqual([line for line in trace() if line.startswith('sleep ')],
                                 ['sleep 1', 'sleep 2', 'sleep 2', 'sleep 1'])
                self.assertEqual(trace().count('probe'), 2)

                first.kill()
                first.wait(timeout=5)
                put('audio', second.pid)
                step_to_sleep(5)
                until(lambda: stopped(second.pid))
                put('console', 'owner')
                step_to_sleep(6)
                until(lambda: not stopped(second.pid))
                probes = trace().count('probe')
                step_to_sleep(7)
                self.assertEqual(trace().count('probe'), probes)
                self.assertEqual(trace()[-2:], ['sleep 5', 'sleep 5'])

                put('console', 'loginwindow')
                step_to_sleep(8)
                until(lambda: stopped(second.pid))
                daemon.terminate()
                # Leave the sleep blocked and signal only the daemon. Its EXIT
                # trap must resume audio without waiting for the next poll.
                self.assertEqual(daemon.wait(timeout=2), 0)
                until(lambda: not stopped(second.pid))
            finally:
                with contextlib.suppress(ProcessLookupError):
                    os.killpg(daemon.pid, signal.SIGKILL)
                for proc in (daemon, first, second):
                    if proc.poll() is None:
                        proc.kill()
                    proc.wait(timeout=5)


if __name__ == '__main__':
    unittest.main()
