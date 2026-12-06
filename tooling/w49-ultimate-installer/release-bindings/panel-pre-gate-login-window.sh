#!/bin/sh
# Check login-window metadata over SSH. The installer verifies scanout separately.
set -eu
fail() { echo "panel pre-gate FAIL: $*" >&2; exit 1; }
identity() {
    boot=$(/usr/sbin/sysctl -n kern.bootsessionuuid) && ws=$(/usr/bin/pgrep -x WindowServer) || return 1
    case "$ws" in ''|*[!0-9]*) return 1 ;; esac
    [ "$boot" = "$1" ] && printf '%s/%s\n' "$boot" "$ws"
}
session=$(identity "$1") || fail 'expected boot or WindowServer unavailable'
echo "login-window boot/WindowServer $session"
mode=$(/usr/sbin/sysctl -n machdep.piano_dpu_initial_mode) || fail 'missing initial-mode counters'
[ -n "$mode" ] || fail 'missing initial-mode counters'
echo "machdep.piano_dpu_initial_mode $mode"
/usr/sbin/sysctl machdep.piano_dpu_idle_state || :
if pids=$(/usr/bin/pgrep -x loginwindow); then
    echo "loginwindow PID(s): $pids"
else
    case $? in
        1) fail 'loginwindow process missing' ;;
        *) echo 'loginwindow process check unavailable' ;;
    esac
fi

[ "$(identity "$1")" = "$session" ] || fail 'boot or WindowServer changed'
echo 'panel pre-gate PASS'
