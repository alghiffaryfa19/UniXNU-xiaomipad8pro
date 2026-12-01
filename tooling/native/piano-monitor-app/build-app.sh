#!/bin/bash
# build-app.sh - PianoMonitor.app: SwiftUI menu-bar monitor, arm64, ad hoc signed.
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
#
#   build-app.sh DIR
#
# DIR gets PianoMonitor.app (the bundle, sealed locally) and prints the Mach-O's CDHash - the
# value the boot trust cache needs (configs/userland.toml's unit piano-monitor-app stages the
# binary and the Info.plist through tooling/userland/stage.py, which computes the same).
set -euo pipefail
cd "$(dirname "$0")"
out=${1:?usage: build-app.sh DIR}
app=$out/PianoMonitor.app
bin=$app/Contents/MacOS
mkdir -p "$bin"
xcrun swiftc -O -target arm64-apple-macos14.0 \
  PianoMonitorApp.swift MonitorCore.swift -o "$bin/PianoMonitor"
cp Info-app.plist "$app/Contents/Info.plist"
printf 'APPL????' > "$app/Contents/PkgInfo"
codesign --force --sign - "$app" 2> /dev/null
codesign --verify --strict "$app" && echo "bundle seal: PianoMonitor.app verifies"
echo "linker signature: PianoMonitor CDHash=$(codesign -dvvv "$bin/PianoMonitor" 2>&1 | sed -n 's/^CDHash=//p' | head -1) archs: $(lipo -archs "$bin/PianoMonitor")"
