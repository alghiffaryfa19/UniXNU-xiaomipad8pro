#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Exercise the staged boot job with stand-in commands and a scratch plist."""

import contextlib
import importlib.util
import os
from pathlib import Path
import plistlib
import signal
import subprocess
import tempfile
import time
import unittest


spec = importlib.util.spec_from_file_location('stage_soft_metal', Path(__file__).with_name('stage-soft-metal.py'))
stage = importlib.util.module_from_spec(spec)
spec.loader.exec_module(stage)


class BootLogWatcherTest(unittest.TestCase):
    def test_sigterm_interrupts_the_staged_watcher(self):
        predicate = 'process == "fixture"'
        for mode, extra, expected in (
            ('log_stream', ['--info'], predicate),
            ('log_errors', [], f'({predicate}) AND (messageType == error OR messageType == fault)'),
        ):
            with self.subTest(mode=mode), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                job = root / Path(stage.BOOT_JOB).name
                job.write_bytes(plistlib.dumps({'ProgramArguments': ['/bin/sh', '-c', stage.SETTIME], 'RunAtLoad': True}))
                stage.set_boot_commands(job, ['echo boot-command'], **{mode: predicate})
                record = plistlib.loads(job.read_bytes())
                self.assertEqual(record['ExitTimeOut'], 5)
                self.assertTrue(record['RunAtLoad'])
                arguments = record['ProgramArguments']
                subprocess.run(['/bin/bash', '-n', *arguments[1:]], check=True)

                for name, script in {
                    'sh': 'echo settime',
                    'log': 'printf "%s\\n" "$@" > log-args; printf "Timestamp header\\nlog entry\\n"',
                    'sleep': 'echo "$1" > sleeping; exec /bin/sleep "$1"',
                }.items():
                    stub = root / name
                    stub.write_text(f'#!/bin/sh\n{script}\n')
                    stub.chmod(0o755)

                env = {**os.environ, 'PATH': f'{root}:/usr/bin:/bin'}
                with (root / 'output').open('w') as output:
                    proc = subprocess.Popen(arguments, cwd=root, env=env, stdout=output, start_new_session=True)
                    try:
                        deadline = time.monotonic() + 5
                        while not (root / 'sleeping').exists() and time.monotonic() < deadline:
                            time.sleep(.02)
                        self.assertTrue((root / 'sleeping').exists(), 'watcher never reached sleep')
                        proc.terminate()
                        self.assertEqual(proc.wait(timeout=2), 0)
                    finally:
                        with contextlib.suppress(ProcessLookupError):
                            os.killpg(proc.pid, signal.SIGKILL)
                        proc.wait(timeout=5)
                self.assertEqual((root / 'sleeping').read_text().strip(), '20')
                self.assertEqual((root / 'log-args').read_text().splitlines(),
                                 ['show', '--last', '25s', *extra, '--style', 'compact', '--predicate', expected])
                self.assertEqual((root / 'output').read_text().splitlines(), ['settime', 'boot-command', 'log entry'])


if __name__ == '__main__':
    unittest.main()
