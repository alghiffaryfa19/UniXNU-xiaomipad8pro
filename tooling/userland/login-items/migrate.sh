#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Prepared directory contains the full forward archive and both stage identities.
# Keep the exact prior boot staging until rollback has passed its installer check.
set -eu
umask 077
trap '' HUP
here=$(cd "$(dirname "$0")" && pwd)
R=${PIANO_USERLAND_ROOT:-}
[ "$(id -u)" = 0 ] || [ -n "$R" ] || { echo 'run as root' >&2; exit 1; }
stage=$R/private/var/piano/userland
state=$R/private/var/db/piano-userland
before=$stage.btm-before
after=$stage.btm-after
job=com.unixnu.piano-first-login
die() { echo "Piano login migration: $*" >&2; exit 1; }
digest() { shasum -a 256 "$1" | cut -d' ' -f1; }
verify() {
    [ -d "$1" ] && [ ! -L "$1" ] && [ "$(digest "$1/SHA256SUMS")" = "$2" ] &&
        (cd "$1" && shasum -a 256 -c -s SHA256SUMS)
}
old=$(sed -n '1p' "$here/migration.sha256")
new=$(sed -n '2p' "$here/migration.sha256")
reverted=$(sed -n '4p' "$here/migration.sha256")
archive=$(sed -n '3p' "$here/migration.sha256")
mkdir -p "$state"
exec 9>>"$state/install.lock"
lockf -s -t 30 9 || die 'another install is active'
export PIANO_USERLAND_LOCK_HELD="$state/install.lock"
run_installer() {
    sh "$stage/install.sh" --live
    if [ -x "$R/usr/local/libexec/piano-first-login" ]; then "$R/usr/local/libexec/piano-first-login"; fi
    sh "$stage/install.sh" --check
}
# Older deployment overlays could place a job before the installer had a receipt
# for it. Only remove a regular file whose installed bytes match the saved layer.
retire_unreceipted() {
    awk -F '\t' '$9 ~ /^\/Library\/LaunchAgents\/com\.unixnu\.piano-/ {print $7, $9}' "$before/manifest.tsv" |
    while read -r hash dest; do
        name=${dest##*/}
        [ "$name" = com.unixnu.piano-monitor.plist ] ||
            awk -F '\t' -v p="/Applications/PianoMonitor.app/Contents/Library/LaunchAgents/$name" '$9 == p {seen=1} END {exit !seen}' "$stage/manifest.tsv" || continue
        if [ -f "$state/receipt.tsv" ] && cut -f9 "$state/receipt.tsv" | grep -qxF "$dest"; then continue; fi
        [ -e "$R$dest" ] || [ -L "$R$dest" ] || continue
        [ ! -L "$R$dest" ] && [ "$(digest "$R$dest")" = "$hash" ] || die "unrecognized legacy file $dest"
        label=${name%.plist}
        ids=501
        if [ -z "$R" ]; then ids=$(dscl . -list /Users UniqueID | awk '$NF >= 501 && $NF < 60000 {print $NF}'); fi
        for uid in 0 $ids; do
            if launchctl print "gui/$uid/$label" >/dev/null 2>&1; then launchctl bootout "gui/$uid/$label" || exit 1; fi
        done
        rm "$R$dest"
    done
}
case "$1" in
apply)
    if [ ! -e "$before" ]; then verify "$stage" "$old" || die 'installed staging differs from prepared baseline'; fi
    if [ -e "$before" ]; then verify "$before" "$old" || die 'saved staging differs'; fi
    if ! verify "$stage" "$new" 2>/dev/null; then
        [ ! -e "$stage" ] || verify "$stage" "$old" || verify "$stage" "$reverted" || die 'unexpected active staging'
        [ "$(digest "$here/userland-update.tar")" = "$archive" ] || die 'archive checksum mismatch'
        work=$(mktemp -d "$(dirname "$stage")/.login-items.XXXXXXXX")
        trap 'rm -rf "$work"' EXIT
        tar -xpf "$here/userland-update.tar" -C "$work"
        verify "$work/userland" "$new" || die 'forward staging damaged'
        if [ -d "$stage" ]; then
            if [ -e "$before" ]; then mv "$stage" "$work/previous"; else mv "$stage" "$before"; fi
        fi
        mv "$work/userland" "$stage"
    fi
    retire_unreceipted
    sh "$stage/install.sh" --live
    # Run synchronously when already logged in. The queued launchd instance
    # shares this helper's lock, so it can observe only a pending or a done request.
    "$R/usr/local/libexec/piano-first-login"
    sh "$stage/install.sh" --check
    ;;
revert)
    if [ ! -e "$before" ] && verify "$stage" "$old" 2>/dev/null; then
        echo 'Original staging is active; no migration to revert.'
        exit 0
    fi
    if ! verify "$stage" "$reverted" 2>/dev/null; then
        verify "$before" "$old" || die 'no matching saved baseline'
        if [ -e "$stage" ]; then
            verify "$stage" "$new" || die 'active staging changed since apply'
            [ ! -e "$after" ] || die 'unexpected rollback directory'
            if [ -d "$state/login-items" ]; then
                set -- --revert
                if awk -F '\t' '$9 == "/usr/local/libexec/piano-first-login" && $3 == 1 {seen=1} END {exit !seen}' "$before/manifest.tsv"; then
                    set -- "$@" "$before/manifest.tsv"
                fi
                sh "$stage/files/piano-first-login/piano-first-login" "$@"
            fi
            for service in "system/$job" gui/0/com.unixnu.piano-osk-watch-loginwindow gui/0/com.unixnu.piano-rotated-loginwindow; do
                if launchctl print "$service" >/dev/null 2>&1; then launchctl bootout "$service"; fi
            done
            mv "$stage" "$after"
        fi
        work=$(mktemp -d "$(dirname "$stage")/.login-revert.XXXXXXXX")
        trap 'rm -rf "$work"' EXIT
        cp -Rp "$before" "$work/userland"
        install -m 755 "$here/rollback.install.sh" "$work/userland/install.sh"
        cp "$here/rollback.SHA256SUMS" "$work/userland/SHA256SUMS"
        verify "$work/userland" "$reverted" || die 'rollback staging damaged'
        mv "$work/userland" "$stage"
    fi
    run_installer
    if [ -e "$after" ]; then verify "$after" "$new" || die 'unexpected rollback directory'; rm -rf "$after"; fi
    ;;
*) die 'expected apply or revert' ;;
esac
