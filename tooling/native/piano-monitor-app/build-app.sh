#!/bin/bash
# build-app.sh - PianoMonitor.app: SwiftUI menu-bar monitor, arm64, ad hoc signed.
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
#
#   build-app.sh DIR
#
# DIR gets PianoMonitor.app (the bundle, sealed locally) and prints the Mach-O's CDHash - the
# value the boot trust cache needs (configs/userland.toml's unit piano-monitor-app stages the
# binary and the Info.plist through tooling/userland/stage.py, which computes the same).
set -euo pipefail
# Location-independent: cd to the repo root from this script's own directory, as the manifest's
# command runs there (stage.py builds with cwd = the repo root and reads DIR's output relative to
# it; build-piano-remote.sh is the pattern).
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"   # piano-monitor-app -> native -> tooling -> root
cd "$ROOT" || exit 1
out=${1:?usage: build-app.sh DIR}
app=$out/PianoMonitor.app
bin=$app/Contents/MacOS
jobs=$app/Contents/Library/LaunchAgents
mkdir -p "$bin" "$jobs"
rm -f "$jobs"/com.unixnu.piano-*.plist
cp tooling/native/piano-monitor-app/LaunchAgents/*.plist "$jobs/"
xcrun swiftc -O -target arm64-apple-macos14.0 \
  tooling/native/piano-monitor-app/PianoMonitorApp.swift tooling/native/piano-monitor-app/MonitorCore.swift \
  tooling/native/piano-monitor-app/LoginItems.swift -o "$bin/PianoMonitor"
src=tooling/native/piano-monitor-app
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror \
  "$src/PianoJob.c" -o "$bin/PianoJob"
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -fobjc-arc -Wall -Wextra \
  "$src/PianoSnap.m" -framework Foundation -framework CoreGraphics -framework ScreenCaptureKit \
  -framework ImageIO -o "$bin/PianoSnap"
cp tooling/native/piano-monitor-app/Info-app.plist "$app/Contents/Info.plist"
printf 'APPL????' > "$app/Contents/PkgInfo"
codesign --force --sign - "$app" 2> /dev/null
codesign --verify --deep --strict "$app" && echo "bundle seal: PianoMonitor.app verifies"
echo "linker signature: PianoMonitor CDHash=$(codesign -dvvv "$bin/PianoMonitor" 2>&1 | sed -n 's/^CDHash=//p' | head -1) archs: $(lipo -archs "$bin/PianoMonitor")"
