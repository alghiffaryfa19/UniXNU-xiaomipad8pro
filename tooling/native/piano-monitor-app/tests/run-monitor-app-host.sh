#!/bin/bash
# run-monitor-app-host.sh - build PianoMonitor.app, exercise the parsers and model using the
# piano-top fixtures, and verify the bundle seal and plist. The app runs --selftest with no UI.
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
set -euo pipefail
cd "$(dirname "$0")/.."
out=${OUT:-../../../out/piano-monitor-app}
mkdir -p "$out"
out=$(cd "$out" && pwd)
fixtures=../piano-top/tests/fixtures

bash build-app.sh "$out"

echo "--- parser fixtures and monitor model selftests ---"
"$out/PianoMonitor.app/Contents/MacOS/PianoMonitor" --selftest --fixtures "$fixtures"

echo "--- the bundle ---"
plutil -lint "$out/PianoMonitor.app/Contents/Info.plist" > /dev/null && echo "Info.plist: lint ok"
/usr/libexec/PlistBuddy -c 'Print :LSUIElement' "$out/PianoMonitor.app/Contents/Info.plist" | grep -q true \
  && echo "LSUIElement: true (menu bar only, no Dock icon)"
codesign --verify --strict "$out/PianoMonitor.app" && echo "codesign: verifies"
codesign -dvvv "$out/PianoMonitor.app" 2>&1 | grep -E '^(Identifier|CDHash)=' | sed 's/^/  /'

# ServiceManagement itself is never invoked by this host harness.
xcrun swiftc LoginItems.swift tests/LoginItemsTests.swift -o "$out/login-items-test"
"$out/login-items-test"
