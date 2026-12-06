#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Root's defaults write com.unixnu.piano oskLegacyRestart -bool true restores
# the launchd retry on a rejected write. Preserve the old verified-success stamp.
set -eu
defaults=${PIANO_OSK_DEFAULTS_BIN:-/usr/bin/defaults}
watch=${PIANO_OSK_WATCH_BIN:-/usr/local/libexec/piano-osk-watch}
logger=${PIANO_OSK_LOGGER_BIN:-/usr/bin/logger}
domain=com.unixnu.piano
marked() { [ "$("$defaults" read "$domain" "$1" 2>/dev/null || true)" = 1 ]; }
marked oskLoginWindowProvisioned && exit 0
if marked oskLegacyRestart; then
  "$watch" --loginwindow on
  "$watch" --loginwindow status | /usr/bin/grep -qw virtualKeyboard
  exec "$defaults" write "$domain" oskLoginWindowProvisioned -bool true
fi
marked oskLoginWindowUnavailable && exit 0

# The void setter can return successfully even when writeconfig rejected the
# feature. Read it back in a fresh process before recording success.
read_feature() {
  features=$("$watch" --loginwindow status 2>/dev/null) || return $?
  if printf '%s\n' "$features" | /usr/bin/grep -qw virtualKeyboard; then present=1; else present=0; fi
}
rc=0
read_feature || rc=$?
if [ "$rc" = 0 ] && [ "$present" = 0 ]; then
  "$watch" --loginwindow on >/dev/null 2>&1 || rc=$?
  if [ "$rc" = 0 ]; then read_feature || rc=$?; fi
fi
case "$rc" in
  0) if [ "$present" = 1 ]; then
       stamp=oskLoginWindowProvisioned; result='reached (verified virtualKeyboard)'
     else
       stamp=oskLoginWindowUnavailable; result='unreachable (virtualKeyboard absent after write)'
     fi ;;
  69) stamp=oskLoginWindowUnavailable; result='unreachable (login-window feature store unavailable)' ;;
  *) stamp=''; result="deferred until next boot (helper exit $rc)" ;;
esac
if [ -n "$stamp" ] && ! "$defaults" write "$domain" "$stamp" -bool true; then
  result="$result; stamp write failed, retry next boot"
fi
"$logger" -s -t piano-osk-first-boot "loginwindow_feature=$result" || true
exit 0
