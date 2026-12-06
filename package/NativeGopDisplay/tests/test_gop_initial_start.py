#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Execute GOP startup and frame-info retirement against host IOKit doubles."""
from pathlib import Path
import os
import subprocess
import tempfile

tests = Path(__file__).resolve().parent
driver = (tests.parent / 'NativeGopDisplay.cpp').read_text()
methods = ['bool NativeGopDisplay::start(', 'bool NativeGopDisplay::start_hardware(', 'IOReturn NativeGopDisplay::last_client_close(',
           'bool NativeGopDisplay::createDisplayAttributes(', 'bool NativeGopDisplay::publishLayerLimit(', 'IOReturn NativeGopDisplay::publishInitialMode(',
           'IOReturn NativeGopDisplay::set_notify_tag_mask_gated(', 'IOReturn NativeGopDisplay::supported_frame_info(',
           'bool NativeGopDisplay::finfo_support_io_shared_queue(', 'IOReturn NativeGopDisplay::set_frame_info_notification_state_gated(',
           'void NativeGopDisplay::completeDisplaySwap_gated(', 'void NativeGopDisplay::flushSwapInfo_gated(',
           'IOReturn NativeGopDisplay::notify_swap_done_gated(',
           'IOReturn NativeGopDisplay::do_swap_info_notify_gated(']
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
