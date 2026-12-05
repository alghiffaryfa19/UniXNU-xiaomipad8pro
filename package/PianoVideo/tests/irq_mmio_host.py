# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the kernel IRQ entry points with recording MMIO and scheduler primitives."""
from pathlib import Path
import os
import subprocess
import sys

tests = Path(__file__).resolve().parent
build = Path(sys.argv[1])
video = Path(sys.argv[2]).resolve() if len(sys.argv) == 3 else tests.parent


def include(name, source, first, after):
    # Preserve the actual definitions and source locations. The rest of these
    # translation units needs IOKit, the secure monitor and a kernel scheduler.
    text = source.read_text()
    start = text.index(first)
    end = text.index(after, start)
    line = text.count('\n', 0, start) + 1
    (build / name).write_text(f'#line {line} "{source}"\n' + text[start:end])


kernel = video / "PianoVideo.cpp"
include("spi.inc", video.parent / "common/PianoIrq.h", "struct SpiLine {", "\n// The stock workloop")
include("iris.inc", kernel, "  pianoirq::SpiLine line", "  // PianoA830's DRV-2 owner")
include("worker.inc", kernel, 'extern "C" uint32_t piano_video_native_arm(void) {',
        'extern "C" int piano_video_native_frame_release')
binary = build / "irq_mmio_host"
subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-I", build, "-I", video / "tests",
                str(tests / "irq_mmio_host.cpp"), "-o", binary], check=True)
sys.exit(subprocess.run([binary]).returncode)
