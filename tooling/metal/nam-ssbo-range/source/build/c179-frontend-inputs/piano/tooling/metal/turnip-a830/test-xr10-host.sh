#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host check of frontend 0017 (extended-range 10-bit formats withheld from the render server only), on the build Mac over the hostsim:
#   tooling/metal/turnip-a830/test-xr10-host.sh BUNDLE SHIM
# BUNDLE: a NativeAdrenoMetal.bundle; SHIM: the hostsim's IOKit shim, the macOS kernel build (check-turnip-a830-host.py's
# hostsim/macos/libhostiokit.dylib). xr10_host runs under four names, since the answer goes by the process:
#   WeatherLike   a client: supportsExtendedXR10Formats = 1 and CAMetalLayer accepts the four formats (Weather's astronomy view);
#   WindowServer  the render server: 0, and the layer raises "unsupported extended range format" for each (the known-positive of
#                 CAMetalLayer's gate, and what every client got before 0017);
#   PosterBoard   0 as before; AstroPoster 1 as before;
#   WeatherLike with NMB_CLIENT_XR10=0: the A/B switch, 0 and the raise.
# The runtime makes the textures (own and over a 'w30r' / 'w40a' surface) for every process. Exit 0 when all hold.
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}
OUT=${OUT:-/tmp/xr10-host-$$}; mkdir -p "$OUT/cache"
M=$BUNDLE/Contents/MacOS
xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -std=c++17 -O1 -x objective-c++ "$D/tooling/metal/turnip-a830/xr10_host.mm" \
  -o "$OUT/xr10_host" -framework Foundation -framework Metal -framework QuartzCore -framework IOSurface
fail=0
run() {   # run LABEL NAME [VAR=VALUE]: a copy of xr10_host named NAME, its output in OUT/LABEL.txt
  local label=$1 name=$2; shift 2
  cp "$OUT/xr10_host" "$OUT/$name"
  env "$@" DYLD_INSERT_LIBRARIES="$SHIM" HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= \
    "$OUT/$name" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" > "$OUT/$label.txt" 2> "$OUT/$label.err" || true
}
want() {   # want LABEL LINE
  if grep -qxF "$2" "$OUT/$1.txt"; then echo "PASS $1: $2"; else echo "FAIL $1: no '$2'"; fail=1; fi
}
expect() {   # expect LABEL 0|1: the answer, the four layers and the textures of a run
  local label=$1 on=$2 f
  want "$label" "supportsExtendedXR10Formats = $on"
  for f in BGRA10_XR BGRA10_XR_sRGB BGR10_XR BGR10_XR_sRGB; do
    if [ "$on" = 1 ]; then want "$label" "layer $f = accepted"
    else want "$label" "layer $f = raised CAMetalLayerInvalid: unsupported extended range format"; fi
    want "$label" "texture $f = made, over its surface = made"
  done
  want "$label" "layer BGRA8Unorm = accepted"
  want "$label" "DONE"
}
run client WeatherLike;          expect client 1
run server WindowServer;         expect server 0
run board PosterBoard;           expect board 0
run poster AstroPoster;          expect poster 1
run off WeatherLike NMB_CLIENT_XR10=0; expect off 0
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
