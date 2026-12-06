#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
# Build piano-osk-watch (configs/userland.toml unit piano-osk): thin arm64, macOS 14+, signed ad hoc as
# com.unixnu.piano.osk.watch with piano-osk-watch.entitlements (com.apple.private.SkyLight.accessibility.ui, so the
# floating ⌨ button survives the login window's secure-input obscuring — the piano-mic-probe pattern). AMFI runs the
# entitled file only once its CDHash is in the trust cache (the tablet's ESP); --plain signs the same code without
# entitlements for host runs. Prints the output path; the CDHash goes to stderr.
#   usage: build.sh OUTDIR [--plain]
set -euo pipefail
H=$(cd "$(dirname "$0")" && pwd)
O=${1:?usage: build.sh OUTDIR [--plain]}
mkdir -p "$O"
B=$O/piano-osk-watch
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -fobjc-arc -O2 -Wall -Wextra -Werror \
  "$H/piano-osk-watch.m" -framework Foundation -framework IOKit -framework AppKit -framework ApplicationServices -o "$B.tmp"
SIGN=(codesign --force --sign - --identifier com.unixnu.piano.osk.watch --pagesize 4096)
if [ "${2:-}" = --plain ]; then
  "${SIGN[@]}" "$B.tmp" 2>/dev/null
else
  "${SIGN[@]}" --entitlements "$H/piano-osk-watch.entitlements" "$B.tmp" 2>/dev/null
fi
codesign --verify --strict "$B.tmp"
chmod 755 "$B.tmp"
mv -f "$B.tmp" "$B"
codesign -dvvv "$B" 2>&1 | grep -E '^(Identifier|CDHash)=' >&2 || true
echo "$B"
