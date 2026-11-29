#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
# Build piano-mic-probe (configs/userland.toml unit piano-mic-probe; docs/drivers/audio.md): thin arm64, macOS 14+, signed ad hoc as
# com.unixnu.piano.mic.probe with piano-mic-probe.entitlements (com.apple.private.tcc.allow = [kTCCServiceMicrophone] +
# no-container, the piano-bt-probe pattern). AMFI runs the entitled file only from the trust cache (the tablet's ESP); --plain signs
# the same code without entitlements for host runs (tests/test-mic-analysis.py). Prints the output path; the CDHash goes to stderr.
#   usage: build.sh OUTDIR [--plain]
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR [--plain]}
mkdir -p "$O"
B=$O/piano-mic-probe
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -fblocks -O2 -Wall -Wextra -Werror \
  -I "$H" "$H/piano-mic-probe.m" -framework Foundation -framework AVFoundation -framework CoreAudio -o "$B.tmp"
SIGN=(codesign --force --sign - --identifier com.unixnu.piano.mic.probe --pagesize 4096)
if [ "${2:-}" = --plain ]; then
  "${SIGN[@]}" "$B.tmp" 2>/dev/null
else
  "${SIGN[@]}" --entitlements "$H/piano-mic-probe.entitlements" "$B.tmp" 2>/dev/null
fi
codesign --verify --strict "$B.tmp"
chmod 755 "$B.tmp"
mv -f "$B.tmp" "$B"
codesign -dvvv "$B" 2>&1 | grep -E '^(Identifier|CDHash)=' >&2 || true
echo "$B"
