#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Builds PianoTablet.prefPane and PianoTabletSettings.app (the fallback) into DIR, ad hoc signed, and prints each Mach-O's CDHash (the value
# for the boot trust cache; tooling/userland/stage.py packages these bundles and computes the CDHashes from the staged files).
#   build-pane.sh DIR
set -euo pipefail
out=${1:?usage: build-pane.sh DIR}
mkdir -p "$out"
out=$(cd "$out" && pwd)
cd "$(dirname "$0")"
flags=(-mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -fobjc-arc)
pane=$out/PianoTablet.prefPane/Contents app=$out/PianoTabletSettings.app/Contents
mkdir -p "$pane/MacOS" "$app/MacOS"
# The pane is one fat arm64e+arm64 file (27.3's legacy loader is arm64e and refused the arm64-only one: "need 'arm64e'"); the app is arm64.
for a in arm64e arm64; do
  xcrun clang -arch $a "${flags[@]}" -bundle PianoTabletPane.m PianoSettingsController.m -framework Cocoa -framework PreferencePanes -o "$out/pane-$a.tmp"
done
xcrun lipo -create "$out/pane-arm64e.tmp" "$out/pane-arm64.tmp" -output "$pane/MacOS/PianoTablet"
rm -f "$out/pane-arm64e.tmp" "$out/pane-arm64.tmp"
codesign --force --sign - "$pane/MacOS/PianoTablet" 2> /dev/null
cp Info.plist "$pane/Info.plist"
xcrun clang -arch arm64 "${flags[@]}" PianoTabletApp.m PianoSettingsController.m -framework Cocoa -o "$app/MacOS/PianoTabletSettings"
cp Info-app.plist "$app/Info.plist"
for f in "$pane/MacOS/PianoTablet" "$app/MacOS/PianoTabletSettings"; do
  echo "linker signature: $(basename "$f") CDHash=$(codesign -dvvv "$f" 2>&1 | sed -n 's/^CDHash=//p' | tr '\n' ' ') archs: $(lipo -archs "$f")"
done
codesign --force --sign - "$out/PianoTablet.prefPane" "$out/PianoTabletSettings.app" 2> /dev/null
for b in PianoTablet.prefPane PianoTabletSettings.app; do
  codesign --verify --strict "$out/$b" && echo "bundle seal: $b verifies"
done
