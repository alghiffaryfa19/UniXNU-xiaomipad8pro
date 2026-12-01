#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# piano-osk-setup: provision the on-screen keyboard for touch-only login (docs/attended-desktop.md "Login and the
# cover-aware on-screen keyboard"; the private evidence notes). The OSK is stock macOS's
# Assistive Control; com.apple.universalaccess virtualKeyboardOnOff=1 turns it on and the login-window session copies
# the enabled user's Universal Access preferences (UALoginWindowFeatureManager WillCopyUserPrefs), so PianoTouch taps
# can type at the cold-boot Login Window and the Lock Screen. Dwell stays off: single taps only, no hover misfires.
# Panel size is per-user state (the panel's +/- size buttons or Panel Editor.app, persisted via
# virtualKeyboardUserPanelCollectionURL): size it once in the session to Large for 3200x2136; this script cannot write
# that store, it prints the reminder instead.
#
# Idempotent: keys already at the wanted value are not rewritten. Run as the tablet's user.
#
#   piano-osk-setup.sh             enable (virtualKeyboardOnOff=1, dwellEnabled=0)
#   piano-osk-setup.sh --enable    the same, explicit
#   piano-osk-setup.sh --disable   virtualKeyboardOnOff=0 (dwell untouched)
#   piano-osk-setup.sh --check     read only: the keys and a verdict (exit 1 when not enabled)
#   piano-osk-setup.sh --dry-run   with --enable/--disable: print the commands instead of running them
#
# Host-test hooks (leave unset otherwise): PIANO_OSK_DEFAULTS_BIN and PIANO_OSK_ACTIVATE_BIN override the binaries.
set -eu

UA_DOMAIN=com.apple.universalaccess
UA_KEY=virtualKeyboardOnOff
DWELL_KEY=dwellEnabled
DEFAULTS_BIN="${PIANO_OSK_DEFAULTS_BIN:-/usr/bin/defaults}"
ACTIVATE_BIN="${PIANO_OSK_ACTIVATE_BIN:-/System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings}"

MODE=enable
DRY_RUN=0

usage() {
  echo "usage: piano-osk-setup.sh [--enable | --disable | --check] [--dry-run]" >&2
  exit 64
}

[ $# -le 2 ] || usage
while [ $# -gt 0 ]; do
  case "$1" in
    --enable) MODE=enable ;;
    --disable) MODE=disable ;;
    --check) MODE=check ;;
    --dry-run) DRY_RUN=1 ;;
    *) usage ;;
  esac
  shift
done

run() {
  if [ "$DRY_RUN" = 1 ]; then echo "would: $*"; else "$@"; fi
}

# read the current boolean of a domain key: 0/1, or empty when unset/unreadable
read_key() {
  "$DEFAULTS_BIN" read "$1" "$2" 2>/dev/null | tr -d '[:space:]' || true
}

# idempotent write: report already-set keys, write only what differs
set_key() {
  domain=$1
  key=$2
  value=$3
  current=$(read_key "$domain" "$key")
  if [ "$current" = "$value" ]; then
    echo "$domain $key=$value (already set)"
  else
    echo "$domain $key=$value (was: ${current:-unset})"
    run "$DEFAULTS_BIN" write "$domain" "$key" -bool "$value"
  fi
}

case "$MODE" in
  check)
    vk=$(read_key "$UA_DOMAIN" "$UA_KEY")
    dwell=$(read_key "$UA_DOMAIN" "$DWELL_KEY")
    echo "$UA_DOMAIN $UA_KEY=${vk:-unset}"
    echo "$UA_DOMAIN $DWELL_KEY=${dwell:-unset}"
    if [ "$vk" = 1 ]; then
      echo "verdict=enabled (login window: the session copies these user prefs; System Settings -> Users & Groups ->"
      echo "Login Window -> Accessibility Options is the supported NVRAM-backed toggle, run it once for the pre-boot UI)"
      echo "panel: size once in the session (Large for 3200x2136): the panel's +/- buttons or Panel Editor.app"
      exit 0
    fi
    echo "verdict=disabled (run: piano-osk-setup.sh)"
    exit 1
    ;;
  enable)
    set_key "$UA_DOMAIN" "$UA_KEY" 1
    set_key "$UA_DOMAIN" "$DWELL_KEY" 0
    if [ "$DRY_RUN" != 1 ]; then
      # universalaccessd applies the change at once (ANALYSIS.md section 6); never fail the script over it
      if [ -x "$ACTIVATE_BIN" ]; then
        "$ACTIVATE_BIN" -u >/dev/null 2>&1 || true
      fi
    else
      echo "would: $ACTIVATE_BIN -u"
    fi
    echo "enabled=1"
    ;;
  disable)
    set_key "$UA_DOMAIN" "$UA_KEY" 0
    if [ "$DRY_RUN" != 1 ]; then
      if [ -x "$ACTIVATE_BIN" ]; then
        "$ACTIVATE_BIN" -u >/dev/null 2>&1 || true
      fi
    else
      echo "would: $ACTIVATE_BIN -u"
    fi
    echo "enabled=0"
    ;;
esac
