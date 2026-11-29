#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Builds PianoTablet.prefPane and PianoTabletSettings.app (the fallback) into DIR, ad hoc signed, and prints each Mach-O's CDHash (the value
# for the boot trust cache; configs/userland.toml builds the same files through tooling/userland/stage.py, which computes it).
#   build-pane.sh DIR
set -euo pipefail
cd "$(dirname "$0")"
out=${1:?usage: build-pane.sh DIR}
flags=(-arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -fobjc-arc)
pane=$out/PianoTablet.prefPane/Contents app=$out/PianoTabletSettings.app/Contents
mkdir -p "$pane/MacOS" "$app/MacOS"
xcrun clang "${flags[@]}" -bundle PianoTabletPane.m PianoSettingsController.m -framework Cocoa -framework PreferencePanes -o "$pane/MacOS/PianoTablet"
cp Info.plist "$pane/Info.plist"
xcrun clang "${flags[@]}" PianoTabletApp.m PianoSettingsController.m -framework Cocoa -o "$app/MacOS/PianoTabletSettings"
cp Info-app.plist "$app/Info.plist"
for f in "$pane/MacOS/PianoTablet" "$app/MacOS/PianoTabletSettings"; do
  echo "linker signature: $(basename "$f") CDHash=$(codesign -dvvv "$f" 2>&1 | sed -n 's/^CDHash=//p')"
done
codesign --force --sign - "$out/PianoTablet.prefPane" "$out/PianoTabletSettings.app" 2> /dev/null
for b in PianoTablet.prefPane PianoTabletSettings.app; do
  codesign --verify --strict "$out/$b" && echo "bundle seal: $b verifies"
done
