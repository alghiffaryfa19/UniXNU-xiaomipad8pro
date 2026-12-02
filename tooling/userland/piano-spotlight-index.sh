#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-spotlight-index: Spotlight indexing on by default (owner 2026-12-02). Once per boot it undoes the VM-era seed's
# launchd disable of the Spotlight indexers (stage-piano.sh's --disable-job put com.apple.metadata.mds, .index and .scan in
# the seed's disabled.plist; docs/boot-time.md section 4) and turns the per-volume indexing flag on, so `mdutil -s /`
# reads "Indexing enabled." and `mdfind` answers. Userland only, stock tools only (launchctl, mdutil, pmset, stat, logger);
# nothing of macOS is replaced and no persistent override is ever written the other way (never a `launchctl disable`).
#
#   jobs   launchctl enable system/<label> for the three indexer labels, then launchctl bootstrap for one whose job file
#          exists in /System/Library/LaunchDaemons and which launchd has not loaded. enable persists in launchd's override
#          database (the seed's disable is cleared there); bootstrap starts it in the running system without a reboot.
#   volumes  mdutil -i on for each of / and /System/Volumes/Data whose "mdutil -s" does not already say "Indexing enabled".
#
# The battery-pause policy stays with piano-battery-saver (docs/policy.md section 4.2): its spotlight=1 pauses indexing
# (mdutil -i off) on battery and puts it back on external power, exactly on the volumes it saw enabled. Two guards here
# keep the two units out of each other's way: on battery power (pmset -g batt) the volume flag is left as it is, and
# while battery-saver's pause is in force (its spotlight.volumes state file exists) nothing is enabled either. The job
# enables stay unconditional: an idle indexer with indexing paused does not crawl.
# A battery boot never leaves the one-time init lost, though: the volumes whose indexing flag is still off are recorded
# in the deferred-init marker $D/init.deferred, and the saver's external-power restore finishes the initialization there
# (mdutil -i on, outside battery only) — or this unit's own next AC run does. The marker is dropped once every volume
# answers "Indexing enabled", so a battery-saver pause on battery is always respected and never made permanent.
# Kill switch: the file /private/var/db/piano-userland/spotlight-index/off makes a run change nothing.
# Modes (root): no argument = the boot run; --status (the labels', jobs' and volumes' states, no change).
# Installed by the userland pipeline (configs/userland.toml unit piano-spotlight-index) as
# /usr/local/libexec/piano-spotlight-index with /Library/LaunchDaemons/com.unixnu.piano-spotlight-index.plist.
set -u
R=${PIANO_USERLAND_ROOT:-}
D=$R/private/var/db/piano-userland/spotlight-index
DAEMONS=$R/System/Library/LaunchDaemons
LABELS='com.apple.metadata.mds com.apple.metadata.mds.index com.apple.metadata.mds.scan'
VOLUMES='/ /System/Volumes/Data'
SAVER=$R/private/var/db/piano-userland/battery-saver

say() {
  logger -t piano-spotlight-index "$*" 2>/dev/null
  [ -d "$D" ] && printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$D/log" 2>/dev/null
  return 0
}

on_battery() {   # best effort: a failed read counts as not on battery (the saver's own reading decides)
  pmset -g batt 2>/dev/null | head -n 1 | grep -q "'Battery Power'"
}

saver_paused() { [ -f "$SAVER/spotlight.volumes" ]; }

enable_jobs() {
  for l in $LABELS; do
    if launchctl enable "system/$l" > /dev/null 2>&1; then
      say "jobs: $l enabled in launchd's override database"
    else
      say "jobs: $l: launchctl enable failed; left as it is"
      continue
    fi
    [ -f "$DAEMONS/$l.plist" ] || { say "jobs: $l: no job file in /System/Library/LaunchDaemons; nothing to load"; continue; }
    if launchctl print "system/$l" > /dev/null 2>&1; then
      say "jobs: $l already loaded"
    elif launchctl bootstrap system "$DAEMONS/$l.plist" > /dev/null 2>&1; then
      say "jobs: $l bootstrapped into the running system"
    else
      say "jobs: $l: bootstrap failed; it loads at the next boot (enabled)"
    fi
  done
}

defer_init() {   # the volumes the one-time init has not turned on yet -> the deferred-init marker; none -> drop a stale one
  left=''
  for v in $VOLUMES; do
    mdutil -s "$v" 2>/dev/null | grep -Fq 'Indexing enabled' || left="$left$v
"
  done
  if [ -n "$left" ]; then
    if printf '%s' "$left" > "$D/init.deferred.new" && mv -f "$D/init.deferred.new" "$D/init.deferred"; then
      say "volumes: the one-time init deferred on battery ($D/init.deferred); the saver's external-power restore or the next AC run finishes it"
    fi
  else
    rm -f "$D/init.deferred" 2>/dev/null
  fi
  return 0
}

enable_volumes() {
  if on_battery; then
    say "volumes: on battery: the volume flags left to piano-battery-saver"
    defer_init
    return 0
  fi
  if saver_paused; then say "volumes: battery-saver's pause is in force: nothing enabled"; return 0; fi
  left=''
  for v in $VOLUMES; do
    mdutil -s "$v" 2>/dev/null | grep -Fq 'Indexing enabled' && continue
    if mdutil -i on "$v" > /dev/null 2>&1; then
      say "volumes: indexing on $v (mdutil -i on)"
    else
      say "volumes: $v: mdutil -i on failed; tried again at the next boot or on external power"
      left="$left$v
"
    fi
  done
  if [ -n "$left" ]; then
    printf '%s' "$left" > "$D/init.deferred.new" 2>/dev/null && mv -f "$D/init.deferred.new" "$D/init.deferred" 2>/dev/null
  else
    rm -f "$D/init.deferred" 2>/dev/null   # an AC run that finds everything enabled completes a deferred init too
  fi
}

case "${1:-}" in
  '') ;;
  --status)
    saver_paused && pause=in-force || pause=absent
    echo "kill switch $([ -e "$D/off" ] && echo on || echo off); battery-saver pause $pause"
    for l in $LABELS; do
      launchctl print "system/$l" > /dev/null 2>&1 && state=loaded || state=not-loaded
      echo "$l $state"
    done
    for v in $VOLUMES; do echo "$v: $(mdutil -s "$v" 2>/dev/null | head -n 1)"; done
    [ -f "$D/init.deferred" ] && { echo "deferred init waiting for external power or the next AC run:"; cat "$D/init.deferred"; }
    echo "== log"; tail -n "${2:-20}" "$D/log" 2>/dev/null
    exit 0 ;;
  *) echo 'usage: piano-spotlight-index [--status [N]]' >&2; exit 2 ;;
esac

if [ -e "$D/off" ]; then
  say "kill switch ($D/off): nothing changed"
  exit 0
fi
mkdir -p "$D" 2>/dev/null || { echo "piano-spotlight-index: cannot create $D" >&2; exit 1; }
enable_jobs
enable_volumes
say "done (pid $$): the Spotlight indexers enabled, the volume flags on where they were not (battery and battery-saver respected)"
