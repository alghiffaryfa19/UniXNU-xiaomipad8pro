#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds vtenc-probe (public VideoToolbox API only) and self-tests it on the
# build host against Apple's software H.264 encoder. No target access.
# Same flags and output name as the configs/userland.toml unit, so the CDHash
# printed here is the one the installed trust cache carries.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
O=${1:-$D/out/native-tools/vtenc-probe}
mkdir -p "$(dirname "$O")"
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror \
  "$D/tooling/native/vtenc-probe.c" -framework CoreFoundation -framework CoreMedia -framework CoreVideo \
  -framework VideoToolbox -o "$O"
"$O" --list | grep -q 'VTENC encoder codec=avc1'
"$O" --encoder com.apple.videotoolbox.videoencoder.h264 --frames 12 --force-idr 6 | tee /dev/stderr | grep -q 'VTENC result PASS'
"$O" --encoder com.apple.videotoolbox.videoencoder.h264 --frames 6 --format BGRA | grep -q 'VTENC result PASS'
codesign -dvvv "$O" 2>&1 | grep -E '^CDHash='
printf 'Built %s\n' "$O"
