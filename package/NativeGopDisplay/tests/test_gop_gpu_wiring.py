#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Check the real call sites in addition to the scripted presenter transport."""

from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[3]
REV = sys.argv[1] if len(sys.argv) > 1 else None


def source(path):
    if REV:
        return subprocess.check_output(["git", "show", f"{REV}:{path}"], cwd=ROOT, text=True)
    return (ROOT / path).read_text()


def ordered(code, *markers):
    for marker in markers:
        index = code.find(marker)
        assert index >= 0, f"missing or out-of-order call: {marker}"
        code = code[index + len(marker):]


def main():
    display = source("package/NativeGopDisplay/NativeGopDisplay.cpp")
    run_job = display.split("bool NativeGopDisplay::runJob(", 1)[1].split("bool NativeGopDisplay::directProducerReady(", 1)[0]
    ordered(run_job, "runCursorJob(", "dpuFlip(base", "if (!*flipped && plan.count)",
            "gopgpu::present(", "copy == gopgpu::Result::gpu", "compose(glyph,",
            "compose(plan,", "dpuFlip(nullptr", "commitJob(")
    copy_loop = display.split("void NativeGopDisplay::copyLoop()", 1)[1].split("NativeGopDisplay::surfaceBytes(", 1)[0]
    ordered(copy_loop, "runJob(job,", "if (fCopyStop)", "finishJob(fBusy,", "fJobDone->interruptOccurred(")
    startup = display.split("bool NativeGopDisplay::startOnce(", 1)[1].split("void NativeGopDisplay::stop(", 1)[0]
    ordered(startup, "IOMobileFramebufferLegacy::start(provider)", "uint32_t gpuCopy = 1;",
            'PE_parse_boot_argn("sheng-fb-gpu"', "gopgpu::activate(")
    stop = display.split("void NativeGopDisplay::stop(", 1)[1].split("void NativeGopDisplay::free()", 1)[0]
    ordered(stop, "fCopyStop = true", "gopgpu::deactivate(", "stopCopies()", "OSSafeReleaseNULL(fScanoutMap)")
    build = source("tooling/k27/build-native-piano-a830.sh")
    for symbol in ("native_gop_handoff_call", "native_gop_handoff_memory", "native_gop_handoff_closed"):
        assert f"--externalize {symbol}" in build, f"PianoA830 would resolve its own weak {symbol}"
    print("GOP GPU wiring: startup, flip/copy ordering, retirement, teardown and externalization passed")


if __name__ == "__main__":
    main()
