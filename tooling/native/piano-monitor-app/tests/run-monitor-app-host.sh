#!/bin/bash
# run-monitor-app-host.sh - PianoMonitor.app host tests: build, the parser selftest against the
# captured fixture files (shared with piano-top: ../../piano-top/tests/fixtures), the bundle seal
# and the plist. No tablet, no kernel: the app binary runs its --selftest and exits.
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
set -euo pipefail
cd "$(dirname "$0")/.."
out=${OUT:-../../../out/piano-monitor-app}
fixtures=../piano-top/tests/fixtures

bash build-app.sh "$out"

echo "--- the parser selftest (the captured strings) ---"
"$out/PianoMonitor.app/Contents/MacOS/PianoMonitor" --selftest --fixtures "$fixtures"

echo "--- the bundle ---"
plutil -lint "$out/PianoMonitor.app/Contents/Info.plist" > /dev/null && echo "Info.plist: lint ok"
/usr/libexec/PlistBuddy -c 'Print :LSUIElement' "$out/PianoMonitor.app/Contents/Info.plist" | grep -q true \
  && echo "LSUIElement: true (menu bar only, no Dock icon)"
codesign --verify --strict "$out/PianoMonitor.app" && echo "codesign: verifies"
codesign -dvv "$out/PianoMonitor.app" 2>&1 | grep -E "Identifier|CDHash" | sed 's/^/  /'
