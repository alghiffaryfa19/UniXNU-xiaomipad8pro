#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-desktop-ux: the safe desktop-UX daemons and agents, enabled and loaded (owner 2026-12-02, Gates 5/6 of the
# 2026-12-02 Apple-ecosystem audit). On piano none of the jobs below is ever disabled by our policy — piano-boot-quiet's
# buckets do not list them, install.sh does not turn them off, no k27-deny-exec entry names them — they are simply never
# launched (absent from the pad2 daemon list). This unit gives them the stock-Mac treatment: launchctl enable (the
# override database), then launchctl bootstrap for one whose job file exists and which launchd has not loaded.
#
#   system (Game Mode + gamepads, REA Gate 5):
#     com.apple.GamePolicyAgent                 Game Mode's policy agent
#     com.apple.GameController.gamecontrollerd  USB/BT gamepads (GCController); BT pads wait for Bluetooth bring-up
#   gui/UID (Stage Manager / Notification Center / Focus, REA Gate 6):
#     com.apple.windowmanager                   Stage Manager / Spaces
#     com.apple.usernoted                       Notification Center
#     com.apple.chronod                         Focus modes and the widgets core (owner policy: kept on, like weatherd)
#
# All five are event-driven user-facing services with no idle timer of their own; the genuinely noisy or broken jobs
# (passd, mobileactivationd, siriappintentsd, suggestd, duetexpertd, PerfPowerServices, xprotectd, fairplayd,
# mediaanalysisd and the rest) stay exactly where the quiet policy has them (docs/userland.md, the boot quiet policy).
# A job whose plist is missing is skipped with a log line, never an error: the label list is what a stock macOS 27.x
# ships, and a system update that renames one must not fail the boot run.
# Kill switch: the file /private/var/db/piano-userland/desktop-ux/off makes a run change nothing.
# The GUI labels are enabled for UID (the tablet account, 501) so the agents load at its next login; they are
# bootstrapped at once only when that GUI domain already exists (a run while the owner is logged in).
# Modes (root): no argument = the boot run; --status (the labels' states, no change).
# Installed by the userland pipeline (configs/userland.toml unit piano-desktop-ux) as
# /usr/local/libexec/piano-desktop-ux with /Library/LaunchDaemons/com.unixnu.piano-desktop-ux.plist.
set -u
R=${PIANO_USERLAND_ROOT:-}
D=$R/private/var/db/piano-userland/desktop-ux
SYSLABELS='com.apple.GamePolicyAgent com.apple.GameController.gamecontrollerd'
GUILABELS='com.apple.windowmanager com.apple.usernoted com.apple.chronod'
UXUID=${PIANO_DESKTOP_UX_UID:-501}

say() {
  logger -t piano-desktop-ux "$*" 2>/dev/null
  [ -d "$D" ] && printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$D/log" 2>/dev/null
  return 0
}

load_one() {   # domain, label, job-file-directory
  [ -f "$3/$2.plist" ] || { say "$2: no job file in $3; skipped"; return 0; }
  launchctl print "$1/$2" > /dev/null 2>&1 && { say "$2 already loaded in $1"; return 0; }
  if launchctl bootstrap "$1" "$3/$2.plist" > /dev/null 2>&1; then
    say "$2 bootstrapped into $1"
  else
    say "$2: bootstrap into $1 failed; it loads when its domain next starts (enabled)"
  fi
}

enable_one() {   # domain, label
  if launchctl enable "$1/$2" > /dev/null 2>&1; then
    say "$2 enabled ($1)"
  else
    say "$2: launchctl enable $1 failed; left as it is"
  fi
}

apply() {
  for l in $SYSLABELS; do
    enable_one system "$l"
    load_one system "$l" "$R/System/Library/LaunchDaemons"
  done
  for l in $GUILABELS; do
    enable_one "gui/$UXUID" "$l"
    if launchctl print "gui/$UXUID" > /dev/null 2>&1; then
      load_one "gui/$UXUID" "$l" "$R/System/Library/LaunchAgents"
    else
      say "$l: no gui/$UXUID session; it loads at the next login (enabled)"
    fi
  done
}

case "${1:-}" in
  '') ;;
  --status)
    echo "kill switch $( [ -e "$D/off" ] && echo on || echo off); gui uid $UXUID"
    for l in $SYSLABELS; do
      launchctl print "system/$l" > /dev/null 2>&1 && state=loaded || state=not-loaded
      echo "$l $state (system)"
    done
    for l in $GUILABELS; do
      launchctl print "gui/$UXUID/$l" > /dev/null 2>&1 && state=loaded || state=not-loaded
      echo "$l $state (gui/$UXUID)"
    done
    echo "== log"; tail -n "${2:-20}" "$D/log" 2>/dev/null
    exit 0 ;;
  *) echo 'usage: piano-desktop-ux [--status [N]]' >&2; exit 2 ;;
esac

if [ -e "$D/off" ]; then
  say "kill switch ($D/off): nothing changed"
  exit 0
fi
mkdir -p "$D" 2>/dev/null || { echo "piano-desktop-ux: cannot create $D" >&2; exit 1; }
apply
say "done (pid $$): the desktop UX daemons and agents enabled (Game Mode, gamepads, Stage Manager, Notification Center, Focus)"
