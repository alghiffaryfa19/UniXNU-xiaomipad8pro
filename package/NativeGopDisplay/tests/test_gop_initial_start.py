#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Execute the actual boot decisions, registry publication, hotplug and rematch against host IOKit doubles."""
from pathlib import Path
import os
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / 'NativeGopDisplay.cpp').read_text()
methods = ['bool NativeGopDisplay::start(', 'bool NativeGopDisplay::start_hardware(',
           'bool NativeGopDisplay::createDisplayAttributes(', 'IOReturn NativeGopDisplay::publishInitialMode(']
with tempfile.TemporaryDirectory() as temp:
    bodies = []
    for method in methods:
        start = driver.index(method)
        end = driver.index('\n}', start) + 2
        bodies.append(driver[start:end])
    source = Path(temp) / 'startup.cpp'
    source.write_text('#include "initial_start_fixture.h"\n' + '\n'.join(bodies))
    binary = source.with_suffix('')
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-sanitize-recover=all', '-I', tests,
                    source, '-o', binary], check=True)
    subprocess.run([binary], check=True)
