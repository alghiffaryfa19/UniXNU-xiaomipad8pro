#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host check of frontend 0020 (newCommandQueueWithDescriptor:, the selector Apple's OpenGL-on-Metal renderer drives every CGL
# context's queue through), on the build Mac over the hostsim:
#   tooling/metal/turnip-a830/test-cmdq-host.sh BUNDLE SHIM
# BUNDLE: a NativeAdrenoMetal.bundle (tooling/metal/build-turnip-a830.sh); SHIM: the hostsim's IOKit shim, the macOS kernel build
# (check-turnip-a830-host.py's out/turnip-a830/hostsim/macos/libhostiokit.dylib). One run of cmdq_host on the bundle's own device:
#   the selector is in the device class's method table (a real IMP, not the missing-selector forwarder) and
#   respondsToSelector:/instancesRespondToSelector: answer YES;
#   a descriptor shaped as the renderer's (MTLCommandQueueDescriptor, maxCommandBufferCount 32) and a nil descriptor each return a
#   non-nil queue, and each queue works - a command buffer made on it commits and completes; so do a default descriptor,
#   newCommandQueue and newCommandQueueWithMaxCommandBufferCount: (the sibling answers unchanged), all the same class.
# Exit 0 when all hold. Output: OUT (default /tmp/cmdq-host-$$).
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}
OUT=${OUT:-/tmp/cmdq-host-$$}; mkdir -p "$OUT/cache"
S=$D/tooling/metal/turnip-a830
M=$BUNDLE/Contents/MacOS
xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -std=c++17 -O1 -x objective-c++ -Wno-deprecated-declarations "$S/cmdq_host.mm" \
  -o "$OUT/cmdq_host" -framework Foundation -framework Metal
fail=0
env DYLD_INSERT_LIBRARIES="$SHIM" HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
  "$OUT/cmdq_host" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" \
  > "$OUT/run.txt" 2> "$OUT/run.err" || fail=1
want() {   # want LINE: the exact line is in the run's output
  if grep -qxF "$1" "$OUT/run.txt"; then echo "PASS $1"; else echo "FAIL: no '$1'"; fail=1; fi
}
begins() {  # begins PREFIX: a line of the run's output starts with it
  if grep -qF "$1" "$OUT/run.txt" && [ "$(grep -cF "$1" "$OUT/run.txt")" -ge 1 ] && grep -q "^$1" "$OUT/run.txt"; then
    echo "PASS $(grep "^$1" "$OUT/run.txt" | head -1)"
  else echo "FAIL: no line starting '$1'"; fail=1; fi
}
# The run's own verdict: every check prints only on failure (CHECK), the informational lines name what was made.
want 'PASS: cmdq host'
want 'respondsToSelector: newCommandQueueWithDescriptor: YES'
begins 'descriptor(32): '
begins 'descriptor(nil): '
want 'siblings: newCommandQueue and newCommandQueueWithMaxCommandBufferCount: unchanged'
if grep -q 'FAIL: ' "$OUT/run.txt"; then fail=1; grep 'FAIL: ' "$OUT/run.txt"; fi
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
