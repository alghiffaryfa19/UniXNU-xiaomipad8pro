#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host check of PianoCamera.app's two ways of starting (PianoCameraApp.m), built as package-camera.py builds it, unsigned:
#   tooling/camera/extension/tests/run-app-host.sh [OUT]
# - a command, or the binary started by a shell (no __CFBundleIdentifier, or another app's), prints and exits: no window;
# - opened as an app (LaunchServices names the bundle in __CFBundleIdentifier and passes no command) or `window`: the status
#   window, here with PIANO_CAMERA_WINDOW_TEST=1, which prints the window's size and the first state line and quits.
# Needs a logged-in graphical session for the window part (skipped, and said so, without one). No extension is installed or changed:
# only the properties request is sent.
set -euo pipefail
D=$(cd "$(dirname "$0")/../../../.." && pwd)
OUT=${1:-$(mktemp -d /tmp/piano-camera-app.XXXXXX)}
APP=$OUT/PianoCamera.app; BIN=$APP/Contents/MacOS/PianoCamera
mkdir -p "$APP/Contents/MacOS"
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror -Wno-unused-parameter -fobjc-arc \
  -o "$BIN" "$D/tooling/camera/extension/PianoCameraApp.m" -framework Foundation -framework SystemExtensions -framework AppKit
python3 - "$APP/Contents/Info.plist" <<'PY'
import plistlib, sys
open(sys.argv[1], 'wb').write(plistlib.dumps(dict(
    CFBundleExecutable='PianoCamera', CFBundleIdentifier='com.unixnu.PianoCamera', CFBundleName='PianoCamera',
    CFBundlePackageType='APPL', CFBundleShortVersionString='0', CFBundleVersion='0', LSMinimumSystemVersion='14.0', LSUIElement=True)))
PY
fail=0
check() {   # check LABEL PATTERN FILE: the line is there
  if grep -qE "$2" "$3"; then echo "PASS $1"; else echo "FAIL $1: no /$2/ in $3"; fail=1; fi
}
absent() {   # absent LABEL PATTERN FILE
  if grep -qE "$2" "$3"; then echo "FAIL $1: /$2/ in $3"; fail=1; else echo "PASS $1"; fi
}
"$BIN" bogus > "$OUT/usage.txt" 2>&1 && rc=0 || rc=$?
[ "$rc" = 2 ] && echo "PASS usage: exit 2" || { echo "FAIL usage: exit $rc"; fail=1; }
check "usage names the window command" 'properties \| window' "$OUT/usage.txt"
env -u __CFBundleIdentifier "$BIN" properties 5 > "$OUT/cli.txt" 2>&1 || true
check "command: the properties line" '^PianoCamera: properties com\.unixnu\.PianoCamera\.Extension from ' "$OUT/cli.txt"
absent "command: no window" 'PianoCamera: window ' "$OUT/cli.txt"
__CFBundleIdentifier=com.apple.Terminal "$BIN" properties 5 > "$OUT/shell.txt" 2>&1 || true
check "started by a shell inside another app: still the command" '^PianoCamera: properties ' "$OUT/shell.txt"
absent "started by a shell inside another app: no window" 'PianoCamera: window ' "$OUT/shell.txt"
if launchctl print "gui/$(id -u)" > /dev/null 2>&1; then
  for how in app command; do
    if [ $how = app ]; then PIANO_CAMERA_WINDOW_TEST=1 __CFBundleIdentifier=com.unixnu.PianoCamera "$BIN" > "$OUT/window-$how.txt" 2>&1 &
    else PIANO_CAMERA_WINDOW_TEST=1 "$BIN" window > "$OUT/window-$how.txt" 2>&1 & fi
    pid=$!
    for _ in $(seq 1 150); do kill -0 $pid 2> /dev/null || break; sleep 0.2; done
    if kill -0 $pid 2> /dev/null; then kill $pid; echo "FAIL window ($how): still running after 30 s"; fail=1; fi
    wait $pid 2> /dev/null || true
    check "window ($how): shown, at least 200x200" '^PianoCamera: window [2-9][0-9]{2,}x[2-9][0-9]{2,} visible 1$' "$OUT/window-$how.txt"
    check "window ($how): a state line" '^PianoCamera: (Camera extension |The camera extension |The request failed|The extension )' "$OUT/window-$how.txt"
    absent "window ($how): not the command's output" '^PianoCamera: properties ' "$OUT/window-$how.txt"
  done
else
  echo "SKIP window: no graphical session for uid $(id -u)"
fi
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
