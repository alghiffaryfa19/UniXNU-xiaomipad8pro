#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang.
# piano-osk-setup: provision the on-screen keyboard for touch-only login (docs/attended-desktop.md "Login and the
# cover-aware on-screen keyboard"). The OSK is stock macOS's Assistive Control; com.apple.universalaccess
# virtualKeyboardOnOff=1 turns it on and the login-window session copies the enabled user's Universal Access
# preferences (UALoginWindowFeatureManager WillCopyUserPrefs), so PianoTouch taps can type at the cold-boot Login
# Window and the Lock Screen. Dwell stays off: single taps only, no hover misfires. The Aqua default alone is NOT the
# login-window gate (REA 1 Gate A): --enable therefore also attempts the login-window feature store through
# piano-osk-watch --loginwindow (UANVRAM in UniversalAccessCore); it degrades with a status line when the private
# store is absent or refuses a non-root write — System Settings' Login Window Accessibility Options toggle remains the
# supported fallback. Panel size is per-user state (the panel's +/- size buttons or Panel Editor.app, persisted via
# virtualKeyboardUserPanelCollectionURL): size it once in the session to Large for 3200x2136; this script cannot write
# that store, it prints the reminder instead.
#
# Idempotent: keys already at the wanted value are not rewritten. Run as the tablet's user.
#
#   piano-osk-setup.sh             enable (virtualKeyboardOnOff=1, dwellEnabled=0, then the login-window feature on)
#   piano-osk-setup.sh --enable    the same, explicit
#   piano-osk-setup.sh --disable   virtualKeyboardOnOff=0 (dwell untouched, then the login-window feature off)
#   piano-osk-setup.sh --check     read only: the keys and a verdict (exit 1 when not enabled)
#   piano-osk-setup.sh --dry-run   with --enable/--disable: print the commands instead of running them
#
#   piano-osk-setup.sh --watch-session   launchd entry point: provision once, then exec the watcher
#   defaults write com.unixnu.piano oskLegacyRestart -bool true
# restores the former session startup, unconditional apply and launchd retry behavior on next launch.
# Use the same command as root for the first-boot and LoginWindow jobs.
#
# Host-test hooks (leave unset otherwise): PIANO_OSK_DEFAULTS_BIN, PIANO_OSK_ACTIVATE_BIN and PIANO_OSK_WATCH_BIN
# override the binaries.
set -eu

UA_DOMAIN=com.apple.universalaccess
UA_KEY=virtualKeyboardOnOff
DWELL_KEY=dwellEnabled
DEFAULTS_BIN="${PIANO_OSK_DEFAULTS_BIN:-/usr/bin/defaults}"
ACTIVATE_BIN="${PIANO_OSK_ACTIVATE_BIN:-/System/Library/PrivateFrameworks/SystemAdministration.framework/Resources/activateSettings}"
WATCH_BIN="${PIANO_OSK_WATCH_BIN:-/usr/local/libexec/piano-osk-watch}"

MODE=enable
DRY_RUN=0
SESSION_PREFS=0
KEYBOARD_CHANGED=0

usage() {
  echo "usage: piano-osk-setup.sh [--enable | --disable | --check] [--dry-run]" >&2
  exit 64
}

[ $# -le 2 ] || usage
while [ $# -gt 0 ]; do
  case "$1" in
    --enable) MODE=enable ;;
    --watch-session) [ "$#" = 1 ] && [ "$DRY_RUN" = 0 ] || usage; MODE=watch-session ;;
    --session-prefs) SESSION_PREFS=1 ;;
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
    # defaults(1) rejects "-bool 1"/"-bool 0" (usage, exit 255): pass true/false (FIXLIST 60)
    case "$value" in 1) bval=true ;; 0) bval=false ;; *) bval=$value ;; esac
    run "$DEFAULTS_BIN" write "$domain" "$key" -bool "$bval"
    if [ "$domain" = "$UA_DOMAIN" ] && [ "$key" = "$UA_KEY" ]; then KEYBOARD_CHANGED=1; fi
  fi
}

activate_changes() {
  if [ "$KEYBOARD_CHANGED" = 0 ] && [ "$legacy" != 1 ]; then return 0; fi
  if [ "$DRY_RUN" = 1 ]; then
    echo "would: $ACTIVATE_BIN -u"
  elif [ -x "$ACTIVATE_BIN" ]; then
    "$ACTIVATE_BIN" -u >/dev/null 2>&1 || true
  fi
}

# the login-window feature store (best effort: the watcher prints its own degrade line and exits nonzero when the
# private store is absent or refuses the write; that must never fail the provisioning)
loginwindow_feature() {
  value=$1
  if [ "$DRY_RUN" = 1 ]; then
    echo "would: $WATCH_BIN --loginwindow $value"
  elif [ -x "$WATCH_BIN" ]; then
    "$WATCH_BIN" --loginwindow "$value" || echo "loginwindow_feature=skipped (see the watcher's status above)"
  else
    echo "loginwindow_feature=skipped ($WATCH_BIN not executable; use System Settings -> Users & Groups -> Login Window -> Accessibility Options)"
  fi
}

legacy=$(read_key com.unixnu.piano oskLegacyRestart)
case "$MODE" in
  watch-session)
    # In Aqua the watcher provisions at its first known physical state, so an
    # attached cover can start hidden without a temporary show and two applies.
    if [ "$legacy" = 1 ] && [ "$(read_key com.unixnu.piano oskSessionProvisioned)" != 1 ] &&
       [ "$(read_key com.unixnu.piano oskAutoToggle)" != 0 ]; then
      /bin/bash "$0" --enable --session-prefs && set_key com.unixnu.piano oskSessionProvisioned 1
    fi
    if [ "$EUID" != 0 ] && [ "$(read_key com.unixnu.piano oskPinyinProvisioned)" != 1 ]; then
      manager=Aqua
      if [ "$legacy" != 1 ]; then
        # A failed query is transient: exit nonzero so launchd (KeepAlive SuccessfulExit=false) retries. Background
        # has nothing to show; LoginWindow skips the per-user input method but still starts the watcher (FIXLIST 63).
        manager=$("${PIANO_OSK_LAUNCHCTL_BIN:-/bin/launchctl}" managername) || exit 75
        case "$manager" in Aqua | LoginWindow) ;; *) exit 0 ;; esac
      fi
      if [ "$manager" = Aqua ]; then
        "${PIANO_OSK_PINYIN_BIN:-/usr/local/libexec/piano-osk-pinyin}" && set_key com.unixnu.piano oskPinyinProvisioned 1
      fi
    fi
    # A missing input method must not keep the touch keyboard from starting.
    exec "$WATCH_BIN" --run
    ;;
  check)
    vk=$(read_key "$UA_DOMAIN" "$UA_KEY")
    dwell=$(read_key "$UA_DOMAIN" "$DWELL_KEY")
    echo "$UA_DOMAIN $UA_KEY=${vk:-unset}"
    echo "$UA_DOMAIN $DWELL_KEY=${dwell:-unset}"
    if [ -x "$WATCH_BIN" ] && [ "$DRY_RUN" != 1 ]; then
      "$WATCH_BIN" --loginwindow status || true
    fi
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
    activate_changes
    if [ "$SESSION_PREFS" = 0 ]; then
      loginwindow_feature on
    elif [ "$legacy" != 1 ]; then
      set_key com.unixnu.piano oskSessionProvisioned 1
    fi
    echo "enabled=1"
    ;;
  disable)
    set_key "$UA_DOMAIN" "$UA_KEY" 0
    activate_changes
    loginwindow_feature off
    echo "enabled=0"
    ;;
esac
