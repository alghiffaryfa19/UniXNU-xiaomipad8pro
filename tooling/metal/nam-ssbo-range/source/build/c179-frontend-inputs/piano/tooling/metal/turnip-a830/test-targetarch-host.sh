#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host check of frontend 0019 (targetDeviceArchitecture and the 0xCAFEBABE device-slice containers in the library path), on the
# build Mac over the hostsim:
#   tooling/metal/turnip-a830/test-targetarch-host.sh BUNDLE SHIM
# BUNDLE: a NativeAdrenoMetal.bundle (tooling/metal/build-turnip-a830.sh); SHIM: the hostsim's IOKit shim, the macOS kernel build
# (check-turnip-a830-host.py's out/turnip-a830/hostsim/macos/libhostiokit.dylib). One run of targetarch_host on the bundle's own
# device (the payload slice bytes are the bridge's own AIR fixture, or a library compiled from source on this device):
#   the device answers targetDeviceArchitecture with a real MTLTargetDeviceArchitecture (cpuType 0x01000013, subType 0x130 outside
#   Apple's 0x53..0x252, driverVersion 0, versionCombined 0);
#   a 0xCAFEBABE fat with a GPU-ISA device slice (0x01000013/0x163) ahead of an AIR slice (0x01000017) loads the AIR slice, raw or
#   unwrapped from its Mach-O __TEXT,__metallib section, through newLibraryWithData: and newLibraryWithFile:;
#   a fat of twenty GPU-ISA-only slices (Apple's own subtype set, the system archives' shape), a truncated table, a forged count,
#   a slice named beyond the file, a Mach-O AIR slice without a __metallib section and one whose load commands overrun their slice
#   are each refused with Metal's exact MTLLibraryErrorDomain Code=1 string, nothing read out of bounds.
# Exit 0 when all hold. Output: OUT (default /tmp/targetarch-host-$$).
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}
OUT=${OUT:-/tmp/targetarch-host-$$}; mkdir -p "$OUT/cache"
S=$D/tooling/metal/turnip-a830
M=$BUNDLE/Contents/MacOS
xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -std=c++17 -O1 -x objective-c++ -Wno-deprecated-declarations "$S/targetarch_host.mm" \
  -o "$OUT/targetarch_host" -framework Foundation -framework Metal
fail=0
env DYLD_INSERT_LIBRARIES="$SHIM" HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
  "$OUT/targetarch_host" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" \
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
want 'PASS: targetarch host'
want 'architecture: MTLTargetDeviceArchitecture'
want 'targetDeviceArchitecture: cpuType 0x1000013 subType 0x130 driverVersion 0 versionCombined 0'
begins 'payload: '
begins 'function: '
if grep -q 'FAIL: ' "$OUT/run.txt"; then fail=1; grep 'FAIL: ' "$OUT/run.txt"; fi
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
