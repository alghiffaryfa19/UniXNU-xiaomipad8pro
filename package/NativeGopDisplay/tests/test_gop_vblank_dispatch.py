#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run production vblank dispatch and timed-present methods with host IOKit doubles."""

from argparse import ArgumentParser
import os
from pathlib import Path
import subprocess
import tempfile

TESTS = Path(__file__).resolve().parent
ROOT = TESTS.parents[2]


def methods(path, signatures, revision):
    if revision:
        source = subprocess.check_output(['git', 'show', f'{revision}:{path}'], cwd=ROOT, text=True)
    else:
        source = (ROOT / path).read_text()
    for signature in signatures:
        start = source.index('\n' + signature + '(') + 1
        end = source.index('\n}', start) + 2
        yield source[start:end]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument('--revision', help='read production methods from this Git revision')
    args = parser.parse_args()
    dispatch = methods('package/PianoDpu/PianoDpu.cpp', ['IOReturn PianoDpu::callPlatformFunction'], args.revision)
    client = methods('package/PianoDpu/DpuFlip.cpp',
                     ['uint32_t vblankClientBits', 'void fireVblankClients', 'bool vblankFunction'], args.revision)
    display = methods('package/NativeGopDisplay/NativeGopDisplay.cpp',
                      ['bool NativeGopDisplay::vblankArm', 'void NativeGopDisplay::vblankTick',
                       'void NativeGopDisplay::vblankIrqFired', 'bool NativeGopDisplay::deferTimedPresent'], args.revision)
    with tempfile.TemporaryDirectory() as temp:
        source = Path(temp) / 'vblank_dispatch.cpp'
        source.write_text('\n'.join(['#include "vblank_dispatch_fixture.h"', *dispatch, *client, *display]))
        binary = source.with_suffix('')
        subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', TESTS,
                        source, '-o', binary], check=True)
        return subprocess.run([binary]).returncode


if __name__ == '__main__':
    raise SystemExit(main())
