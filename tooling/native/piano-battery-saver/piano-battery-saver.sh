#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# piano-battery-saver: on battery, quiet the background work the user does not see; on external power, put it back
# (owner 2026-11-29). Userland only, stock tools only (notifyutil, pmset, stat, id, dscl, plutil, cmp, install, launchctl,
# mdutil, pgrep, taskpolicy, logger), configuration through documented tools and the account's own wallpaper store; nothing of
# macOS is replaced or patched. It never touches the CPU/GPU performance mode (PianoPolicy / PianoThermal own that).
#
# The power source is macOS's own (pmset -g batt: 'Battery Power' / 'AC Power'), heard through powerd's notification
# com.apple.system.powersources.source. Battery is applied after DEBOUNCE s of a stable reading and never before MIN_UP s of
# uptime; external power at once. What battery does, each part with its own switch in battery-saver/conf (name=0 turns it off):
#   wallpaper=1  The console user's animated desktop (an Aerial choice: provider com.apple.wallpaper.choice.aerials in the
#                account's store Index.plist, played by WallpaperAerialsExtension) becomes the still picture of the
#                piano-still-wallpaper unit (/usr/local/share/piano/wallpaper/Index.plist: the system's stock picture). The
#                user's Index.plist is kept byte for byte beside our state and put back on external power, unless the user
#                chose another wallpaper meanwhile (then the user's stays and the copy is dropped). A still choice is never
#                touched. The wallpaper agent reads its store again through launchctl kickstart -k gui/UID/com.apple.wallpaper.agent.
#   spotlight=1  Pause indexing on /System/Volumes/Data when enabled, and restore it on external power.
#                The boot-volume store continues to index /System/Applications. Only piano-spotlight-index
#                initializes that volume. The saver can finish deferred initialization of Data on external power.
#   defer=1      Each process named in battery-saver/defer (one name a line; the file is absent by default: macOS's own
#                scheduler already defers its background tasks on battery, so a name goes there only with a measured saving)
#                gets "taskpolicy -b" (darwin background: CPU and I/O throttled, clients still answered) and "taskpolicy -B" back.
# The kill switch is the file battery-saver/off: everything is put back and nothing is applied while it exists. A start of this
# agent (every boot, every launchd restart) first puts back whatever an earlier run left applied, so a reboot or a crash on
# battery never leaves indexing off or the still picture in place by accident.
# State: /private/var/db/piano-userland/battery-saver/ (state, log, wallpaper.UID.plist + .home, spotlight.volumes, deferred.pids).
# Modes (root): no argument = the agent; --status; --restore (put everything back now); --apply [wallpaper|spotlight|defer]
# (battery's actions, or one of them, now, whatever the power source and the conf: the measurement's A/B; --restore undoes it);
# --event (one evaluation of the power source, no waiting).
# Installed by the userland pipeline (configs/userland.toml unit piano-battery-saver) as /usr/local/libexec/piano-battery-saver
# with /Library/LaunchDaemons/com.unixnu.piano-battery-saver.plist.
set -u
SRC=com.apple.system.powersources.source
R=${PIANO_USERLAND_ROOT:-}
D=$R/private/var/db/piano-userland/battery-saver
STILL=$R/usr/local/share/piano/wallpaper/Index.plist
AERIAL=com.apple.wallpaper.choice.aerials
WPAGENT=com.apple.wallpaper.agent
VOLUMES='/System/Volumes/Data'
DEBOUNCE=${PIANO_SAVER_DEBOUNCE:-30}
MIN_UP=${PIANO_SAVER_MIN_UP:-120}
notify_pid='' notify_dir=''

say() {
  logger -t piano-battery-saver "$*" 2>/dev/null
  [ -d "$D" ] && printf '%s %s\n' "$(date '+%Y-%m-%d %H:%M:%S')" "$*" >> "$D/log" 2>/dev/null
  return 0
}
conf() {   # name -> 0 when battery-saver/conf says name=0, else 1
  [ -f "$D/conf" ] && grep -Eq "^[[:space:]]*$1[[:space:]]*=[[:space:]]*0[[:space:]]*$" "$D/conf" && return 1
  return 0
}
source_now() {   # battery | ac | unknown
  first=$(pmset -g batt 2>/dev/null | head -n 1)
  case "$first" in
    *"'Battery Power'"*) echo battery ;;
    *"'AC Power'"*) echo ac ;;
    *) echo unknown ;;
  esac
}
uptime_s() {   # seconds since boot; a failed read counts as long enough
  boot=$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/.*{ sec = \([0-9][0-9]*\),.*/\1/p')
  now=$(date +%s)
  [ -n "$boot" ] && [ "$now" -ge "$boot" ] 2>/dev/null && echo $((now - boot)) || echo 999999
}
state() { cat "$D/state" 2>/dev/null || echo ac; }
set_state() { printf '%s\n' "$1" > "$D/state.new" && mv -f "$D/state.new" "$D/state"; }

# ---- wallpaper --------------------------------------------------------------------------------------------------------------
is_aerial() {   # the store's choice is an Aerial (the provider string, as plutil prints it; the raw bytes as a second look)
  plutil -p "$1" 2>/dev/null | grep -Fq "$AERIAL" && return 0
  grep -a -Fq "$AERIAL" "$1" 2>/dev/null
}
put_file() {   # source, destination, uid, gid: whole or not at all, the account's own
  t="$2.piano-saver.$$"
  cp "$1" "$t" 2>/dev/null && chmod 644 "$t" && { [ -n "${PIANO_SAVER_NOCHOWN:-}" ] || chown "$3:$4" "$t"; } && mv -f "$t" "$2" && return 0
  rm -f "$t"
  return 1
}
reload_wallpaper() { launchctl kickstart -k "gui/$1/$WPAGENT" > /dev/null 2>&1 || say "wallpaper: uid $1: the wallpaper agent did not restart (it reads the store at its next start)"; }
wallpaper_still() {
  u=$(stat -f %Su "$R/dev/console" 2>/dev/null) || return 0
  case "$u" in ''|root|loginwindow|_*) return 0 ;; esac
  uid=$(id -u "$u" 2>/dev/null) && gid=$(id -g "$u" 2>/dev/null) || return 0
  [ "$uid" -ge 501 ] 2>/dev/null || return 0
  [ -e "$D/wallpaper.$uid.plist" ] && return 0   # already still by us
  home=$(dscl . -read "/Users/$u" NFSHomeDirectory 2>/dev/null | sed -n 's/^NFSHomeDirectory: //p')
  [ -n "$home" ] || return 0
  i="$R$home/Library/Application Support/com.apple.wallpaper/Store/Index.plist"
  [ -f "$i" ] && [ -f "$STILL" ] || return 0
  is_aerial "$i" || return 0   # a still choice (the user's or ours): nothing to save
  if ! cp "$i" "$D/wallpaper.$uid.plist.new" || ! printf '%s\n' "$i" > "$D/wallpaper.$uid.home" ||
    ! mv -f "$D/wallpaper.$uid.plist.new" "$D/wallpaper.$uid.plist"; then
    rm -f "$D/wallpaper.$uid.plist.new" "$D/wallpaper.$uid.home"
    return 0
  fi
  if put_file "$STILL" "$i" "$uid" "$gid"; then
    reload_wallpaper "$uid"
    say "wallpaper: uid $uid: the animated desktop (Aerial) -> the still picture; the user's choice kept in $D/wallpaper.$uid.plist"
  else
    rm -f "$D/wallpaper.$uid.plist" "$D/wallpaper.$uid.home"
    say "wallpaper: uid $uid: the still choice could not be written; nothing changed"
  fi
}
wallpaper_back() {
  for s in "$D"/wallpaper.*.plist; do
    [ -f "$s" ] || continue
    uid=${s##*/wallpaper.}; uid=${uid%.plist}
    i=$(cat "$D/wallpaper.$uid.home" 2>/dev/null)
    if [ -n "$i" ] && [ -f "$i" ] && cmp -s "$i" "$STILL"; then
      gid=$(id -g "$uid" 2>/dev/null) || gid=20
      if put_file "$s" "$i" "$uid" "$gid"; then
        reload_wallpaper "$uid"
        say "wallpaper: uid $uid: the user's animated desktop is back"
      else
        say "wallpaper: uid $uid: the user's choice could not be put back; it stays in $s"
        continue
      fi
    else
      say "wallpaper: uid $uid: the wallpaper changed while on battery: the user's new choice stays"
    fi
    rm -f "$s" "$D/wallpaper.$uid.home"
  done
}

# ---- Spotlight --------------------------------------------------------------------------------------------------------------
spotlight_pause() {
  [ -e "$D/spotlight.volumes" ] && return 0
  : > "$D/spotlight.new"
  for v in $VOLUMES; do
    mdutil -s "$v" 2>/dev/null | grep -Fq 'Indexing enabled' || continue
    if mdutil -i off "$v" > /dev/null 2>&1; then
      printf '%s\n' "$v" >> "$D/spotlight.new"
      say "spotlight: indexing paused on $v (mdutil -i off)"
    else
      say "spotlight: $v: mdutil -i off failed; left as it is"
    fi
  done
  if [ -s "$D/spotlight.new" ]; then mv -f "$D/spotlight.new" "$D/spotlight.volumes"; else rm -f "$D/spotlight.new"; fi
}
spotlight_back() {
  [ -f "$D/spotlight.volumes" ] || return 0
  left=''
  while read -r v; do
    [ "$v" = "$VOLUMES" ] || continue  # discard old / and any unmanaged volume
    if mdutil -i on "$v" > /dev/null 2>&1; then say "spotlight: indexing back on $v (mdutil -i on)"; else
      say "spotlight: $v: mdutil -i on failed; tried again at the next change of the power source"
      left="$left$v
"
    fi
  done < "$D/spotlight.volumes"
  if [ -n "$left" ]; then printf '%s' "$left" > "$D/spotlight.volumes"; else rm -f "$D/spotlight.volumes"; fi
}
# The one-time init piano-spotlight-index deferred at a battery boot (its init.deferred marker in its own state directory:
# the volumes whose indexing flag it may not turn on while the tablet runs on battery). External power is when it finishes:
# a volume already indexing (ours restored above, or someone else's) is skipped, a volume that still fails keeps the marker
# for the next restore or the boot unit's next AC run, and a full pass removes the marker.
spotlight_init_back() {
  m=$R/private/var/db/piano-userland/spotlight-index/init.deferred
  [ -f "$m" ] || return 0
  root_pending=0
  while read -r v; do
    case "$v" in
      /) # Only piano-spotlight-index initializes the boot volume. Keep its outstanding request.
        mdutil -s / 2>/dev/null | grep -Fq 'Indexing enabled' || root_pending=1
        continue ;;
      "$VOLUMES") ;;
      *) continue ;;
    esac
    mdutil -s "$v" 2>/dev/null | grep -Fq 'Indexing enabled' && continue
    if mdutil -i on "$v" > /dev/null 2>&1; then
      say "spotlight: the deferred init finished on $v (mdutil -i on)"
    else
      say "spotlight: $v: the deferred init failed (mdutil -i on); piano-spotlight-index retries at its next AC run"
      return 0
    fi
  done < "$m"
  if [ "$root_pending" = 1 ]; then
    # Data is settled. A later owner change must not be replayed from this marker.
    if [ "$(cat "$m")" != / ]; then printf '/\n' > "$m.saver" && mv -f "$m.saver" "$m"; fi
    return 0
  fi
  rm -f "$m"
  say "spotlight: the one-time init deferred at the battery boot is complete (marker removed)"
}

# ---- named processes (battery-saver/defer) --------------------------------------------------------------------------------------
defer_apply() {
  [ -f "$D/defer" ] || return 0
  while read -r name _; do
    case "$name" in ''|'#'*) continue ;; esac
    for pid in $(pgrep -x "$name" 2>/dev/null); do
      grep -q "^$pid " "$D/deferred.pids" 2>/dev/null && continue
      if taskpolicy -b -p "$pid" > /dev/null 2>&1; then
        printf '%s %s\n' "$pid" "$name" >> "$D/deferred.pids"
        say "defer: $name (pid $pid) in the background band (taskpolicy -b)"
      fi
    done
  done < "$D/defer"
}
defer_back() {
  [ -f "$D/deferred.pids" ] || return 0
  while read -r pid name; do
    # only a process that is still the one we changed (the same name under that pid)
    [ -n "$pid" ] && pgrep -x "$name" 2>/dev/null | grep -qx "$pid" && taskpolicy -B -p "$pid" > /dev/null 2>&1 &&
      say "defer: $name (pid $pid) back (taskpolicy -B)"
  done < "$D/deferred.pids"
  rm -f "$D/deferred.pids"
}

# ---- the two states ---------------------------------------------------------------------------------------------------------
apply_battery() {
  if conf wallpaper; then wallpaper_still; fi
  if conf spotlight; then spotlight_pause; fi
  if conf defer; then defer_apply; fi
  set_state battery
}
restore_all() { wallpaper_back; spotlight_back; spotlight_init_back; defer_back; set_state ac; }
applied() { [ -e "$D/spotlight.volumes" ] || [ -e "$D/deferred.pids" ] || ls "$D"/wallpaper.*.plist > /dev/null 2>&1; }

evaluate() {   # $1 = wait: debounce and the first minutes of a boot; nowait: decide on this reading
  if [ -e "$D/off" ]; then
    if applied || [ "$(state)" != ac ]; then restore_all; say "kill switch ($D/off): everything put back, nothing applied"; fi
    return 0
  fi
  src=$(source_now)
  case "$src" in
    ac)
      if applied || [ "$(state)" != ac ]; then restore_all; say "external power: everything put back"; fi
      spotlight_init_back ;;   # a battery boot's deferred Spotlight init finishes on external power alone, marker or not
    battery)
      [ "$(state)" = battery ] && { if conf defer; then defer_apply; fi; return 0; }
      if [ "$1" = wait ]; then
        up=$(uptime_s); hold=$DEBOUNCE
        [ "$up" -lt "$MIN_UP" ] && [ $((MIN_UP - up)) -gt "$hold" ] && hold=$((MIN_UP - up))
        sleep "$hold"
        [ -e "$D/off" ] && return 0
        [ "$(source_now)" = battery ] || return 0   # it did not last: the queued notification decides
      fi
      apply_battery
      say "battery: the saver's actions applied (wallpaper $(conf wallpaper && echo 1 || echo 0), spotlight $(conf spotlight && echo 1 || echo 0), defer $(conf defer && echo 1 || echo 0))" ;;
    *) : ;;   # no reading: keep what is in force
  esac
}

cleanup() {
  [ -n "$notify_pid" ] && kill "$notify_pid" 2>/dev/null
  [ -n "$notify_dir" ] && { rm -f "$notify_dir/events"; rmdir "$notify_dir" 2>/dev/null; }
  return 0
}

mkdir -p "$D" 2>/dev/null || { echo "piano-battery-saver: cannot create $D" >&2; exit 1; }
case "${1:-}" in
  '') ;;
  --status)
    echo "state $(state); power source $(source_now); kill switch $([ -e "$D/off" ] && echo on || echo off)"
    echo "conf: wallpaper $(conf wallpaper && echo 1 || echo 0) spotlight $(conf spotlight && echo 1 || echo 0) defer $(conf defer && echo 1 || echo 0)"
    for f in spotlight.volumes deferred.pids; do [ -f "$D/$f" ] && { echo "== $f"; cat "$D/$f"; }; done
    for f in "$D"/wallpaper.*.plist; do [ ! -f "$f" ] || echo "saved wallpaper choice: $f"; done
    echo "== log"; tail -n "${2:-20}" "$D/log" 2>/dev/null; exit 0 ;;
  --restore) restore_all; say "restore by hand: everything put back"; exit 0 ;;
  --apply) [ -e "$D/off" ] && { echo "kill switch on: nothing applied" >&2; exit 1; }
    case "${2:-}" in
      '') apply_battery ;;
      wallpaper) wallpaper_still; set_state battery ;;
      spotlight) spotlight_pause; set_state battery ;;
      defer) defer_apply; set_state battery ;;
      *) echo 'usage: piano-battery-saver --apply [wallpaper|spotlight|defer]' >&2; exit 2 ;;
    esac
    say "apply by hand: ${2:-all} (whatever the power source; --restore undoes it)"; exit 0 ;;
  --event) evaluate nowait; exit 0 ;;
  *) echo 'usage: piano-battery-saver [--status [N] | --restore | --apply [wallpaper|spotlight|defer] | --event]' >&2; exit 2 ;;
esac

trap cleanup EXIT
trap 'exit 0' HUP INT TERM
# A start puts back what an earlier run left applied (a reboot or a crash on battery), then decides afresh.
if applied || [ "$(state)" != ac ]; then restore_all; say "start: an earlier run's actions put back"; fi
say "started (pid $$): battery -> still desktop, Spotlight indexing paused, named processes deferred; external power -> back ($D/off is the kill switch)"
notify_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-saver.XXXXXXXX") || exit 1
mkfifo "$notify_dir/events" || exit 1
notifyutil -w "$SRC" < /dev/null > "$notify_dir/events" & notify_pid=$!
exec 3< "$notify_dir/events"
rm -f "$notify_dir/events" && rmdir "$notify_dir" && notify_dir=''
evaluate wait
while read -r _key _rest <&3; do
  evaluate wait
done
say "notifyutil ended: exiting (launchd starts the agent again)"
