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
cp tooling/native/piano-monitor-app/Info-app.plist "$app/Contents/Info.plist"
printf 'APPL????' > "$app/Contents/PkgInfo"
# Ad hoc, but with a designated requirement pinned to the bundle identifier (not the default
# cdhash): backgroundtaskmanagementd stores that DR as each login item's lightweight requirement,
# so every release must carry the identical DR string to take the silent "updated item with same
# LWCR" branch instead of remove+add+notify at first login (Ledger 13). The CDHash still changes
# per build, which is what the boot trust cache wants. The codesign requirement flag here reads
# from stdin (-r-); the literal string form is not accepted by this codesign version.
printf 'designated => identifier "com.unixnu.piano-monitor"\n' | codesign --force --sign - -r- "$app" 2> /dev/null
codesign --verify --strict "$app" && echo "bundle seal: PianoMonitor.app verifies"
echo "linker signature: PianoMonitor CDHash=$(codesign -dvvv "$bin/PianoMonitor" 2>&1 | sed -n 's/^CDHash=//p' | head -1) archs: $(lipo -archs "$bin/PianoMonitor")"
