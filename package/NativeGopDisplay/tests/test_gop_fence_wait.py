#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the production copy worker's fence wait with scripted GPU completions."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

from test_gop_vblank_dispatch import methods


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read the display worker from this Git revision')
    args = parser.parse_args()
    display = methods('package/NativeGopDisplay/NativeGopDisplay.cpp',
                      ['bool NativeGopDisplay::waitGpuFence'], args.revision)
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'fence_wait.cpp'
        source.write_text('\n'.join(['#include "fence_wait_fixture.h"', *display]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
                        '-I', Path(__file__).resolve().parent, source, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
