#!/bin/sh
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Run as root even on auto-login systems. Record success only after reading
# virtualKeyboard back from the machine-wide UANVRAM store.
set -eu
defaults=${PIANO_OSK_DEFAULTS_BIN:-/usr/bin/defaults}
watch=${PIANO_OSK_WATCH_BIN:-/usr/local/libexec/piano-osk-watch}
[ "$("$defaults" read com.unixnu.piano oskLoginWindowProvisioned 2>/dev/null || true)" != 1 ] || exit 0
"$watch" --loginwindow on
"$watch" --loginwindow status | /usr/bin/grep -qw virtualKeyboard
"$defaults" write com.unixnu.piano oskLoginWindowProvisioned -bool 1
