#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host test: maint-session.py never runs a real session without a tablet serial (every fastboot call carries -s SERIAL).
A real run without --serial / PIANO_SERIAL stops at its first fastboot command, before running it, with a message naming both;
a dry run continues with a placeholder and lists the missing serial among the checks that would stop a real run. Runs with an empty HOME (no
~/.config/piano/env), a scratch PIANO_PERSIST_OUT and PIANO_TEST_NO_REAL_DEVICE=1; no tablet, no network."""
import os
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent


def run(home, out, *args):
    env = {'PATH': '/usr/bin:/bin', 'HOME': str(home), 'PIANO_TEST_NO_REAL_DEVICE': '1', 'PIANO_PERSIST_OUT': str(out)}
    return subprocess.run([sys.executable, str(HERE / 'maint-session.py'), *args], env=env, capture_output=True, text=True,
                          timeout=120)


def main():
    failures = 0
    with tempfile.TemporaryDirectory() as tmp:
        home, out = Path(tmp) / 'home', Path(tmp) / 'out'
        home.mkdir()
        real = run(home, out, 'abl-check')
        text = real.stdout + real.stderr
        ok = real.returncode == 3 and 'no tablet serial' in text and '--serial' in text and 'PIANO_SERIAL' in text \
            and 'fastboot -s' not in text
        print(('ok  ' if ok else 'FAIL') + f' real run without a serial stops (rc {real.returncode})')
        failures += not ok
        dry = run(home, out, '--dry-run', 'abl-check')
        text = dry.stdout + dry.stderr
        ok = dry.returncode == 0 and 'PIANO_SERIAL is not set' in text and 'a real run stops at its first' in text
        print(('ok  ' if ok else 'FAIL') + f' dry run without a serial lists the stop (rc {dry.returncode})')
        failures += not ok
    print(f'{"PASS" if not failures else "FAIL"}: {failures} failure(s)')
    return 1 if failures else 0


if __name__ == '__main__':
    sys.exit(main())
