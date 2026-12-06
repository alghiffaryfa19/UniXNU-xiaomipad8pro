#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The boot installer queues the factory owner (even before Setup Assistant) and
# existing local login accounts. The worker also discovers a new console user
# after installation. All ServiceManagement calls run in the user's GUI domain.
set -eu
umask 077
R=${PIANO_USERLAND_ROOT:-}
state=$R/private/var/db/piano-userland/login-items
app=$R/Applications/PianoMonitor.app
bin=$app/Contents/MacOS/PianoMonitor
jobs=$app/Contents/Library/LaunchAgents
fail() { echo "piano-first-login: $*" >&2; exit 1; }
mode=${1:---run}
case "$mode" in --queue|--run|--check|--revert) ;; *) fail 'unknown operation' ;; esac
if [ "$mode" = --revert ] && [ ! -d "$state" ]; then exit 0; fi
if [ "$mode" = --check ]; then
    [ -d "$state/pending" ] || fail 'first-login queue missing'
else
    mkdir -p "$state/pending" "$state/done" "$state/started"
fi
# Serialize a launchd activation with a live layer swap. The synchronous installer
# path already holds fd 9 and calls us with the same lock identity.
install_lock=${state%/*}/install.lock
if [ "$mode" = --run ] && [ "${PIANO_USERLAND_LOCK_HELD:-}" != "$install_lock" ]; then
    exec 9>>"$install_lock"
    lockf -s -t 30 9 || fail 'installer busy'
fi
exec 8<"$state"
lockf -t 30 8 || fail 'queue busy'
accounts() {
    if [ -z "$R" ]; then
        records=$(dscl . -list /Users UniqueID) || return 1
        printf '%s\n' "$records" | awk '$NF ~ /^[0-9]+$/ && $NF >= 501 && $NF < 60000 && $1 !~ /^_/ {print $NF}'
    fi
    echo 501
}
user_app() {
    launchctl asuser "$uid" sudo -H -u "#$uid" "$bin" "$@"
}
profile_from_manifest() {
    awk -F '\t' '$3 == 1 && $9 == "/Applications/PianoMonitor.app/Contents/MacOS/PianoMonitor" {print "main"}
      $3 == 1 && $9 ~ /^\/Applications\/PianoMonitor\.app\/Contents\/Library\/LaunchAgents\// {n=split($9,p,"/"); print p[n]}' "$1" | sort
}
ready() { launchctl print "gui/$uid" >/dev/null 2>&1; }
console_user() {
    uid=$(stat -f %u "$R/dev/console" 2>/dev/null) || return 1
    case "$uid" in ''|*[!0-9]*) return 1 ;; esac
    [ "$uid" -ge 501 ] && [ "$uid" -lt 60000 ] && ready
}
queue_user() {
    if [ -f "$state/done/$uid" ] && [ "$(cat "$state/done/$uid")" = "$desired" ] && [ ! -f "$state/started/$uid" ]; then
        rm -f "$state/pending/$uid"
    elif [ ! -f "$state/pending/$uid" ] || [ "$(cat "$state/pending/$uid")" != "$desired" ]; then
        printf '%s\n' "$desired" > "$state/request.new"
        mv -f "$state/request.new" "$state/pending/$uid"
    fi
}
case "$mode" in
--queue|--check)
    manifest=${2:?manifest required}
    # A legacy row can be typed "file" in an old overlay. Refuse coexistence
    # even if launchd would allow two definitions of the same service.
    [ ! -e "$R/Library/LaunchAgents/com.unixnu.piano-monitor.plist" ] || fail 'legacy Monitor wrapper still present'
    for f in "$jobs"/*.plist; do
        [ ! -e "$R/Library/LaunchAgents/${f##*/}" ] || fail "legacy job still present: ${f##*/}"
    done
    desired=$(profile_from_manifest "$manifest")
    if [ "$mode" = --check ]; then
        [ -f "$state/profile" ] && [ "$(cat "$state/profile")" = "$desired" ] || fail 'first-login profile missing or stale'
        for f in "$state/pending"/* "$state/done"/*; do
            [ -f "$f" ] || continue
            case "$f" in "$state/done/"*) [ ! -f "$state/pending/${f##*/}" ] || continue ;; esac
            [ "$(cat "$f")" = "$desired" ] || fail "stale profile: $f"
            case "$f" in "$state/pending/"*)
                uid=${f##*/}
                [ ! -f "$state/started/$uid" ] || fail "registration failed or interrupted for uid $uid"
                echo "Piano Monitor: queued for first login of uid $uid" ;;
            "$state/done/"*)
                uid=${f##*/}
                if ready; then
                    set -- --verify-login-items
                    while IFS= read -r name; do [ -z "$name" ] || set -- "$@" "$name"; done < "$f"
                    user_app "$@" || fail "registration check failed for uid $uid"
                fi ;;
            esac
        done
        if console_user && [ ! -f "$state/done/$uid" ] && [ ! -f "$state/pending/$uid" ]; then
            echo "Piano Monitor: uid $uid is awaiting first-login discovery"
        fi
        [ -f "$state/done/501" ] || [ -f "$state/pending/501" ] || fail 'owner has no registration or queued request'
        exit 0
    fi
    uids=$(accounts) || fail 'cannot enumerate login accounts'
    printf '%s\n' "$desired" > "$state/profile.new"
    mv -f "$state/profile.new" "$state/profile"
    for uid in $uids; do
        queue_user
    done ;;
--run)
    [ -f "$state/profile" ] || exit 0
    if console_user; then
        desired=$(cat "$state/profile")
        queue_user
    fi
    failed=0
    for f in "$state/pending"/*; do
        [ -f "$f" ] || continue
        uid=${f##*/}
        ready || continue
        set -- --configure-login-items
        while IFS= read -r name; do [ -z "$name" ] || set -- "$@" "$name"; done < "$f"
        : > "$state/started/$uid"
        if ! result=$(user_app "$@"); then
            echo "piano-first-login: registration failed for uid $uid" >&2
            failed=1
            continue
        fi
        # The bundle CLI has exited before Launch Services looks for a running
        # instance. The durable queue also retries a failed first open.
        if [ "$result" = main-enabled ] && ! grep -qx main "$state/done/$uid" 2>/dev/null; then
            launchctl asuser "$uid" sudo -H -u "#$uid" /usr/bin/open -g "$app" || fail "first open failed for uid $uid"
        fi
        mv -f "$f" "$state/done/$uid"
        rm -f "$state/started/$uid"
    done
    exit "$failed" ;;
--revert)
    prior=
    if [ -n "${2:-}" ]; then prior=$(profile_from_manifest "$2"); fi
    for f in "$state/started"/* "$state/done"/*; do
        [ -f "$f" ] || continue
        uid=${f##*/}
        if [ -n "$prior" ] && [ -f "$state/done/$uid" ] && [ "$(cat "$state/done/$uid")" = "$prior" ] &&
           [ ! -f "$state/started/$uid" ]; then continue; fi
        ready || fail "log in as uid $uid before reverting its registrations"
        if [ -n "$prior" ]; then
            set -- --configure-login-items
            while IFS= read -r name; do [ -z "$name" ] || set -- "$@" "$name"; done <<EOF
$prior
EOF
            user_app "$@" >/dev/null || fail "restoring the prior profile failed for uid $uid"
            printf '%s\n' "$prior" > "$state/request.new"
            mv -f "$state/request.new" "$state/done/$uid"
        else
            user_app --revert-login-items || fail "unregister failed for uid $uid"
            rm -f "$state/done/$uid"
        fi
        rm -f "$state/started/$uid"
    done
    rm -f "$state/pending/"* "$state/profile" ;;
esac
