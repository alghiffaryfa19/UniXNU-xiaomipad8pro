#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Host tests of piano-keepawake (docs/userland.md section 6a); nothing outside a temporary directory is written:
#   1. KeepAwakePolicy.h: the rule for every input combination, IOLinkStatus and IOPS decoding, the reconcile transitions
#   2. LegacyJob.h: retiring the hand-installed com.unixnu.piano.keepawake job against a launchctl stand-in
#   3. the installed build (configs/userland.toml's flags) compiles warning-free and carries none of the host-test hooks
#   4. the daemon itself, built with its host hooks (a scratch root, simulated power and link, a 200 ms period), with real IOPM
#      assertions on this Mac checked in `pmset -g assertions`: battery, external power with the link, the display file, the
#      link down, the force file, unknown power, --check, the legacy job retired at start, SIGTERM releasing everything
set -euo pipefail
cd "$(dirname "$0")"
out=$(mktemp -d)
pid=
cleanup() {
  if [ -n "$pid" ]; then kill "$pid" 2> /dev/null || true; fi
  rm -rf "$out"
}
trap cleanup EXIT
fail() {
  echo "FAIL: $*"
  exit 1
}
flags=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all)

echo '1. policy'
xcrun clang -std=c11 "${flags[@]}" keepawake_policy_host.c -o "$out/keepawake_policy_host"
"$out/keepawake_policy_host"

echo '2. legacy job'
xcrun clang -std=c11 "${flags[@]}" keepawake_legacy_host.c -framework CoreFoundation -o "$out/keepawake_legacy_host"
TMPDIR=$out "$out/keepawake_legacy_host"

echo '3. the installed build'
mkdir -p "$out/installed" "$out/bin"
xcrun clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror ../piano-keepawake.c -framework IOKit \
  -framework CoreFoundation -o "$out/installed/piano-keepawake"
if strings "$out/installed/piano-keepawake" | grep -E 'PIANO_KEEPAWAKE_|sim-power|sim-link'; then
  fail 'the installed build carries a host-test hook'
fi
strings "$out/installed/piano-keepawake" | grep -q '^/private/var/piano/keepawake.force$' || fail 'no force path in the installed build'
echo '  ok    warning-free, no host hooks'

echo '4. the daemon'
xcrun clang "${flags[@]}" -DPIANO_KEEPAWAKE_HOST_TEST ../piano-keepawake.c -framework IOKit -framework CoreFoundation \
  -o "$out/bin/piano-keepawake"
R=$out/root
mkdir -p "$R/Library/LaunchDaemons" "$R/private/var/db" "$R/private/var/piano"
cat > "$out/launchctl" << EOF
#!/bin/sh
echo "\$*" >> '$out/calls'
case "\$1" in
  print) [ -e '$out/loaded' ] && exit 0; exit 113 ;;
  bootout) rm -f '$out/loaded'; exit 0 ;;
esac
exit 64
EOF
chmod 755 "$out/launchctl"
export PIANO_KEEPAWAKE_ROOT=$R PIANO_KEEPAWAKE_LAUNCHCTL=$out/launchctl PIANO_KEEPAWAKE_PERIOD_MS=200
STATUS=$R/private/var/db/piano-keepawake/status
cat > "$R/Library/LaunchDaemons/com.unixnu.piano.keepawake.plist" << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>com.unixnu.piano.keepawake</string>
<key>ProgramArguments</key><array><string>/usr/bin/caffeinate</string><string>-dims</string></array>
<key>RunAtLoad</key><true/>
<key>KeepAlive</key><true/>
</dict></plist>
EOF
cp "$R/Library/LaunchDaemons/com.unixnu.piano.keepawake.plist" "$out/legacy.plist"
touch "$out/loaded"
pmset_ok=0
if command -v pmset > /dev/null && pmset -g assertions > /dev/null 2>&1; then pmset_ok=1; fi

sim() { printf '%s\n' "$2" > "$R/sim-$1"; }
wait_status() {   # wait_status LINE...: within 5 s the status file holds every LINE
  for _ in $(seq 50); do
    local all=1
    for line in "$@"; do grep -qxF "$line" "$STATUS" 2> /dev/null || all=0; done
    [ "$all" = 1 ] && { echo "  ok    status: $*"; return 0; }
    sleep 0.1
  done
  cat "$STATUS" 2> /dev/null || true
  fail "the status file never showed: $*"
}
ours() { pmset -g assertions | grep -F "pid $pid(piano-keepawake)" || true; }
wait_pmset() {   # wait_pmset COUNT [TEXT]: within 5 s powerd lists COUNT assertions of this daemon, each line with TEXT
  [ "$pmset_ok" = 1 ] || { echo '  skip  pmset -g assertions (not available)'; return 0; }
  local lines
  for _ in $(seq 50); do
    lines=$(ours)
    if [ "$(printf '%s' "$lines" | grep -c .)" = "$1" ] && { [ -z "${2:-}" ] || [ "$1" = 0 ] ||
       [ "$(printf '%s\n' "$lines" | grep -cF "$2")" = "$1" ]; }; then
      echo "  ok    pmset: $1 assertion(s) of pid $pid${2:+ ($2)}"
      return 0
    fi
    sleep 0.1
  done
  printf '%s\n' "$lines"
  fail "pmset -g assertions does not list $1 of pid $pid${2:+ with $2}"
}

sim power battery
sim link up
"$out/bin/piano-keepawake" --run &
pid=$!
wait_status 'state=running' 'power=battery' 'usb_link=up' 'held=none' 'mode=none' 'legacy=retired'
wait_pmset 0
[ ! -e "$R/Library/LaunchDaemons/com.unixnu.piano.keepawake.plist" ] || fail 'the legacy job file is still there'
cmp -s "$out/legacy.plist" "$R/private/var/db/piano-keepawake/legacy/com.unixnu.piano.keepawake.plist" ||
  fail 'the legacy copy differs from the job file'
grep -qx 'bootout system/com.unixnu.piano.keepawake' "$out/calls" || fail 'no bootout of the legacy job'
grep -q 'booted out and its job file removed' "$R/private/var/db/piano-keepawake/legacy.txt" || fail 'no legacy.txt line'
echo '  ok    the legacy job: copied, booted out, removed'

sim power ac   # the Mac's cable: external power and the NCM link
wait_status 'power=external' 'usb_link=up' 'mode=debug' 'held=PreventUserIdleSystemSleep'
wait_pmset 1 'PreventUserIdleSystemSleep named: "piano-keepawake: USB debug link on external power"'

touch "$R/private/var/piano/keepawake.display"
wait_status 'display=1' 'held=PreventUserIdleSystemSleep,PreventUserIdleDisplaySleep'
wait_pmset 2 'piano-keepawake: USB debug link on external power'
rm "$R/private/var/piano/keepawake.display"

sim link down   # the Mac left the NCM data interface (asleep, unplugged at its end)
wait_status 'usb_link=down' 'held=none' 'mode=none'
wait_pmset 0

sim link absent   # a boot without piano-usb-net
touch "$R/private/var/piano/keepawake.force"
wait_status 'force=1' 'mode=force' 'held=PreventUserIdleSystemSleep,PreventUserIdleDisplaySleep,PreventSystemSleep,PreventDiskIdle'
wait_pmset 4 'piano-keepawake: forced on by /private/var/piano/keepawake.force'
if [ "$pmset_ok" = 1 ]; then
  for t in PreventUserIdleSystemSleep PreventUserIdleDisplaySleep PreventSystemSleep PreventDiskIdle; do
    ours | grep -q " $t named:" || fail "force: no $t"
  done
  echo '  ok    force: the four assertions of caffeinate -dims'
fi
sim power battery
wait_status 'power=battery' 'mode=force'   # force holds on battery too
rm "$R/private/var/piano/keepawake.force"
wait_status 'force=0' 'held=none'
wait_pmset 0

sim power ac
sim link up
wait_status 'mode=debug' 'held=PreventUserIdleSystemSleep'
wait_pmset 1 'USB debug link on external power'
sim power unknown   # powerd does not answer: nothing held
wait_status 'power=unknown' 'held=none'
wait_pmset 0
sim power ac
wait_status 'held=PreventUserIdleSystemSleep'

check=$("$out/bin/piano-keepawake" --check)
for line in power=external usb_link=up force=0 decision=debug want=PreventUserIdleSystemSleep legacy_plist=absent \
            legacy_loaded=no legacy_copy=present daemon_state=running "daemon_pid=$pid" daemon_held=PreventUserIdleSystemSleep; do
  printf '%s\n' "$check" | grep -qxF "$line" || { printf '%s\n' "$check"; fail "--check: no $line"; }
done
echo '  ok    --check'

kill -TERM "$pid"
rc=0
wait "$pid" || rc=$?
[ "$rc" = 0 ] || fail "SIGTERM: exit status $rc"
wait_status 'state=stopped' 'held=none'
if [ "$pmset_ok" = 1 ]; then
  [ -z "$(ours)" ] || fail 'assertions left after SIGTERM'
  echo '  ok    SIGTERM: exit 0, nothing left in pmset'
fi
pid=

# A second start: nothing to retire, nothing new in the calls but the print
: > "$out/calls"
"$out/bin/piano-keepawake" --run &
pid=$!
wait_status 'state=running' 'legacy=none' 'held=PreventUserIdleSystemSleep'
[ "$(cat "$out/calls")" = 'print system/com.unixnu.piano.keepawake' ] || fail "second start: launchctl calls $(cat "$out/calls")"
echo '  ok    second start: nothing to retire'
kill -TERM "$pid"
wait "$pid" || true
pid=

# The real inputs of this Mac (no simulation): no PianoUsbNet here, so nothing is wanted whatever the power source
rm -f "$R/sim-power" "$R/sim-link"
check=$("$out/bin/piano-keepawake" --check)
printf '%s\n' "$check" | grep -qx 'usb_link=absent' || { printf '%s\n' "$check"; fail 'host: a USB debug link on a Mac?'; }
printf '%s\n' "$check" | grep -qx 'decision=none' || { printf '%s\n' "$check"; fail 'host: a decision without the link'; }
echo "  ok    real inputs on this host: $(printf '%s\n' "$check" | grep -E '^(power|usb_link|decision)=' | tr '\n' ' ')"

rc=0
"$out/bin/piano-keepawake" > /dev/null 2>&1 || rc=$?
[ "$rc" = 2 ] || fail "no argument: exit status $rc, not 2"
echo 'run-keepawake-host: ok'
