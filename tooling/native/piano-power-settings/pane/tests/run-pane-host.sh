#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Host tests of the settings pane and the fallback app: the model, the view against a stand-in transport, the bundles (build, plist, symbols,
# principal class), the app's --check against a live daemon of this user (a launchd job with its own Mach service name).
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d /tmp/pane-host-XXXXXX)
trap 'launchctl bootout "gui/$(id -u)/com.unixnu.test.panehost.$$" > /dev/null 2>&1 || true; rm -rf "$out"' EXIT
fail() { echo "FAIL: $*"; exit 1; }
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)

echo '1. model'
xcrun clang -std=c11 "${flags[@]}" pane_model_host.c -o "$out/model" && "$out/model"

echo '2. view'
xcrun clang -fobjc-arc "${flags[@]}" -I.. pane_view_host.m ../PianoSettingsController.m -framework Cocoa -o "$out/view"
"$out/view"

echo '3. bundles'
bash ../build-pane.sh "$out/b" | sed 's/^/  /'
plutil -lint "$out/b/PianoTablet.prefPane/Contents/Info.plist" "$out/b/PianoTabletSettings.app/Contents/Info.plist" > /dev/null || fail 'Info.plist'
[ "$(/usr/libexec/PlistBuddy -c 'Print :NSPrincipalClass' "$out/b/PianoTablet.prefPane/Contents/Info.plist")" = PianoTabletPane ] || fail 'principal class'
[ "$(/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' "$out/b/PianoTablet.prefPane/Contents/Info.plist")" = PianoTablet ] || fail 'executable name'
[ -n "$(/usr/libexec/PlistBuddy -c 'Print :NSPrefPaneIconLabel' "$out/b/PianoTablet.prefPane/Contents/Info.plist")" ] || fail 'pane label'
file "$out/b/PianoTablet.prefPane/Contents/MacOS/PianoTablet" | grep -q 'Mach-O 64-bit bundle arm64' || fail 'the pane is not an arm64 MH_BUNDLE'
nm -m "$out/b/PianoTablet.prefPane/Contents/MacOS/PianoTablet" > /dev/null 2>&1
strings "$out/b/PianoTablet.prefPane/Contents/MacOS/PianoTablet" | grep -qx 'PianoTabletPane' || fail 'the principal class is not in the pane'
if strings "$out/b/PianoTablet.prefPane/Contents/MacOS/PianoTablet" | grep -E 'machdep\.|sysctlbyname'; then fail 'the pane touches a sysctl'; fi
echo '  ok    pane and app build warning-free; the pane is an arm64 bundle with its class; it names no sysctl'

echo '4. the app against a live daemon'
xcrun clang -DPIANO_PS_HOST_TEST -O1 -g ../../piano-power-settings.c -framework IOKit -framework CoreFoundation -o "$out/pps"
mkdir -p "$out/sc"
for n in lid_sleep_batt lid_sleep_ac powerkey_action display_sleep_served; do echo 0 > "$out/sc/machdep.piano_policy_$n"; done
S=com.unixnu.test.panehost.svc.$$ L=com.unixnu.test.panehost.$$
cat > "$out/job.plist" << PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict><key>Label</key><string>$L</string>
<key>ProgramArguments</key><array><string>$out/pps</string><string>--run</string></array><key>RunAtLoad</key><true/>
<key>MachServices</key><dict><key>$S</key><true/></dict>
<key>EnvironmentVariables</key><dict><key>PIANO_PS_PLIST</key><string>$out/p.plist</string><key>PIANO_PS_SERVICE</key><string>$S</string>
<key>PIANO_PS_SYSCTL_DIR</key><string>$out/sc</string><key>PIANO_PS_REQUESTS_FILE</key><string>$out/req</string></dict></dict></plist>
PLIST
echo 0 > "$out/req"
launchctl bootstrap "gui/$(id -u)" "$out/job.plist" 2> /dev/null || launchctl bootstrap "user/$(id -u)" "$out/job.plist"
xcrun clang -fobjc-arc -O1 -Wall -Wextra -Werror -DPIANO_PS_HOST_TEST ../PianoTabletApp.m ../PianoSettingsController.m -framework Cocoa -o "$out/app"
xcrun clang -O1 -Wall -Wextra -Werror -DPIANO_PS_HOST_TEST ../../tests/xpc_client_host.c -o "$out/client"
for _ in $(seq 50); do PIANO_PS_SERVICE=$S "$out/app" --check > "$out/check1" 2>&1 && break; sleep 0.1; done
grep -q '^Applied' "$out/check1" || { cat "$out/check1"; fail 'app --check: not Applied'; }
for l in LidCloseOnBattery=sleep LidCloseOnPower=displayOff PowerKeyShortPress=displayOff AutomaticBrightness=on; do grep -qxF "$l" "$out/check1" || fail "app --check: no $l"; done
echo '  ok    PianoTabletSettings --check reads the daemon: Applied, the four defaults'
"$out/client" "$S" set PowerKeyShortPress sleep > /dev/null || fail 'client set'
PIANO_PS_SERVICE=$S "$out/app" --check | grep -qxF 'PowerKeyShortPress=sleep' || fail 'app --check: the set value'
echo '  ok    a set through the service shows in the app'
launchctl bootout "gui/$(id -u)/$L" 2> /dev/null || launchctl bootout "user/$(id -u)/$L"
if PIANO_PS_SERVICE=$S "$out/app" --check > "$out/check2" 2>&1; then fail 'app --check succeeded without the daemon'; fi
grep -q 'Cannot change these settings' "$out/check2" || { cat "$out/check2"; fail 'no reason without the daemon'; }
echo '  ok    without the daemon: "Cannot change these settings", exit 1'

echo '5. the c17-checks pane-log verdict (K23)'
bash ./run-pane-check-host.sh | sed 's/^/  /'
echo 'run-pane-host: ok'
