#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano-userland install.sh: puts the userland staged next to it (manifest.tsv, files/) in place on the tablet's macOS, as root
# (docs/userland.md section 5). tooling/userland/stage.py copies it into the Data seed with the files and adds
#   sh /private/var/piano/userland/install.sh --boot
# to the seed's boot job, so every boot from that seed runs it; a live update runs it with --live (docs/userland.md section 7).
#
#   install.sh [--boot|--live]   install what differs, load the jobs that are on, restart the loaded jobs whose files changed
#   install.sh --check           change nothing: every file against the manifest (sha256, owner, mode) and every job's state;
#                                exit status 1 on any difference
#
# Rules:
#   - A staged file whose sha256 is not the manifest's is not installed (a torn copy); its unit counts as failed.
#   - A file is replaced only when its bytes differ, by install -S (a new file renamed over the old one: a running program keeps
#     its pages). Owner and mode are set as the manifest says, also on an unchanged file.
#   - A job that is on (default_on in configs/userland.toml) is loaded (launchctl bootstrap) when it is not; when the owner turned
#     it off (launchctl disable), launchd refuses the bootstrap and it stays off. A job that is off has Disabled in its plist (written
#     by stage.py) and is never loaded here; `launchctl enable system/<label>` (an agent: gui/<uid>/<label>) turns it on for good.
#   - A loaded job whose files changed is restarted (kickstart -k; bootout, wait for exit, and bootstrap when its plist changed).
#   - Agents go to the console user's session; with nobody logged in, the next login window or login loads them.
#   - A missing directory is made one level at a time, every level 0755 root:wheel (install -d -m 755 a/b/c sets c only; a and b took the
#     caller's umask: the layer apply runs with 077, which left v13.1y7's PianoMicNS.driver/ at 0700 and the HAL plug-in unreadable for
#     coreaudiod's driver service). Every directory of a plugin bundle (/Library/GPUBundles/<x>.bundle/..., /Library/Audio/Plug-Ins/HAL/
#     <x>.driver/..., /Library/PreferencePanes/<x>.prefPane/..., /Applications/PianoTabletSettings.app/...: from the bundle root down to the
#     file) is made 0755 root:wheel when it is not, also on an unchanged file;
#     --check reports such a directory.
#   - A file this installer put in place earlier (the receipt) that the manifest no longer lists is removed, its job booted out,
#     when it is unchanged since; anything else is left alone.
#   - kind link (LT-B3, gpu/cryptex2): DEST is a symbolic link; the staged file holds its absolute target (no newline) and the
#     sha256 column is that target's. It is made as DEST.piano-link and renamed over DEST (mv -fh: a regular file there, ours or a
#     kept one, is replaced; a running program keeps its mapping); owner set with chown -h. --check and the receipt compare the
#     link's target, never the bytes behind it; a file row whose DEST is a symlink is replaced by the file, never adopted through it.
#   - A file already there that this installer did not put in place (not in its receipt: the base seed's Metal plugin, an owner's
#     own file) is copied to $STATE/prev/<its path> before it is taken over (replaced, or adopted with the same bytes), once; when the
#     manifest no longer lists it, that copy is put back instead of the file being removed (docs/data-store.md section 9). A file
#     whose copy cannot be made is not taken over.
# SIGHUP is ignored: run through the USB root shell, a restart of pianousb-shell ends that shell but not this script.
# Lines go to stdout (the boot job's: the kernel log with stderr-log=1), the system log (logger -t piano-userland) and
# /private/var/db/piano-userland/last.txt.
#
# Host tests (tooling/userland/test-stage.py): PIANO_USERLAND_ROOT is a directory standing for /, PIANO_USERLAND_NOCHOWN=1 leaves
# owners alone (a user cannot chown to root), launchctl and logger come from PATH.
set -u
trap '' HUP
MODE=${1:---boot}
case "$MODE" in --boot|--live|--check) ;; *) echo "usage: install.sh [--boot|--live|--check]" >&2; exit 2 ;; esac
R=${PIANO_USERLAND_ROOT:-}
HERE=$(cd "$(dirname "$0")" && pwd)
S=${PIANO_USERLAND_STAGE:-$HERE}
STATE=$R/private/var/db/piano-userland
NOCHOWN=${PIANO_USERLAND_NOCHOWN:-0}
TAB=$(printf '\t')
NL='
'
LOG=
FAILED=0
CHANGED=' '
PLIST_CHANGED=' '
PASSD_KEEP=0
PASSD=/usr/local/libexec/piano-passd-policy
LOGIN_JOB_DIR=/Applications/PianoMonitor.app/Contents/Library/LaunchAgents
PASSD_AGENT=$LOGIN_JOB_DIR/com.unixnu.piano-passd-policy.plist
FIRST_LOGIN=/usr/local/libexec/piano-first-login
BOOT_QUIET_KEEP=0
BOOT_QUIET_LABEL=com.unixnu.piano-boot-quiet
BOOT_QUIET=/usr/local/libexec/piano-boot-quiet.sh
BOOT_QUIET_DAEMON=/Library/LaunchDaemons/$BOOT_QUIET_LABEL.plist

# The passd policy changes persistent launchd state as well as files. Revert it
# BEFORE removing either of its files. A failed revert retains the whole unit
# and its receipt, including when gui/501 is absent, for a safe retry at login.
passd_revert() {
  [ -f "$STATE/receipt.tsv" ] || return 0
  want=$(awk -F '\t' -v p="$PASSD" '$9 == p {print $7}' "$STATE/receipt.tsv")
  [ -n "$want" ] || return 0
  if ! placed file "$R$PASSD" "$want"; then
    say 'passd policy: rollback helper missing or changed; unit and receipt kept'; return 1
  fi
  sh "$R$PASSD" --remove
}

boot_quiet_revert() {
  # Block automatic apply across reboot while a failed retirement is pending.
  quiet_state=$STATE/boot-quiet
  if ! safe_parents /private/var/db/piano-userland/boot-quiet/retiring ||
     ! mkdir -p "$quiet_state" || ! chmod 700 "$quiet_state" ||
     [ -L "$quiet_state/retiring" ] || ! : > "$quiet_state/retiring"; then
    say 'boot quiet: could not record retirement; policy and files kept'
    return 1
  fi
  # Stop the waiter before reverting its policy, including a pre-login apply.
  if loaded system "$BOOT_QUIET_LABEL" && ! launchctl bootout "system/$BOOT_QUIET_LABEL" 2>/dev/null; then
    say 'boot quiet: could not unload the job; policy and files kept'
    return 1
  fi
  if [ ! -f "$quiet_state/receipt.tsv" ] && [ ! -f "$quiet_state/powernap.orig" ] &&
     [ ! -f "$quiet_state/policy.lock" ]; then return 0; fi
  if ! safe_parents "$BOOT_QUIET" || ! placed file "$R$BOOT_QUIET" "$1"; then
    say 'boot quiet: rollback helper missing or changed; policy and files kept'
    return 1
  fi
  sh "$R$BOOT_QUIET" --rollback
}

say() {
  echo "piano-userland: $*"
  logger -t piano-userland "$*" 2> /dev/null || true
  LOG="$LOG$*
"
}

sum() {
  if command -v shasum > /dev/null 2>&1; then shasum -a 256 "$1" | cut -d' ' -f1
  elif command -v openssl > /dev/null 2>&1; then openssl dgst -sha256 -r "$1" | cut -d' ' -f1
  else echo unknown; fi
}

# lsum LINK: the sha256 of a symbolic link's target string (what a link row's sha256 column holds); "none" when LINK is not a link
lsum() {
  [ -L "$1" ] || { echo none; return; }
  # Preserve trailing newlines in the target itself. Strip readlink's one output newline.
  lt=$(readlink "$1" && printf '.') || return 1
  lt=${lt%.}
  lt=${lt%"$NL"}
  if command -v shasum > /dev/null 2>&1; then printf '%s' "$lt" | shasum -a 256 | cut -d' ' -f1
  elif command -v openssl > /dev/null 2>&1; then printf '%s' "$lt" | openssl dgst -sha256 -r | cut -d' ' -f1
  else echo unknown; fi
}

# placed KIND DEST WANT: 0 when DEST is in place as the row says (a link with that target; a regular file, not a link, with those bytes)
placed() {
  if [ "$1" = link ]; then [ -L "$2" ] && [ "$(lsum "$2")" = "$3" ]
  else [ -f "$2" ] && [ ! -L "$2" ] && [ "$(sum "$2")" = "$3" ]; fi
}

valid_rows() {
  awk -F '\t' '
    function path(s) { return s ~ /^[A-Za-z0-9._+@\/-]+$/ && s !~ /(^|\/)\.{1,2}(\/|$)|\/\/|\/$/ }
    /^#/ || /^$/ { next }
    NF != 10 || $1 !~ /^[a-z0-9][a-z0-9-]*$/ || $2 !~ /^(file|link|daemon|agent)$/ || $3 !~ /^[01]$/ ||
      $4 !~ /^0[0-7][0145][0145]$/ || $5 !~ /^[a-z_][a-z0-9_]*$/ || $6 !~ /^[a-z_][a-z0-9_]*$/ ||
      length($7) != 64 || $7 ~ /[^0-9a-f]/ || !path($8) || (index($8, "files/" $1 "/") != 1 &&
        !(($2 == "agent" || $2 == "daemon") && $8 == "files/pad-install" $9 &&
          $9 == "/Library/" ($2 == "agent" ? "LaunchAgents/" : "LaunchDaemons/") $10 ".plist")) ||
      !path($9) || $9 !~ /^\/(usr\/local\/|Library\/|Applications\/|private\/var\/(piano\/bluetooth-path1|ngpu\/(addons|app-library))\/)/ ||
      $10 !~ /^[A-Za-z0-9._+-]+$/ || seen[tolower($9)]++ { bad = 1 }
    END { exit bad }' "$1"
}

fingerprint() {
  if [ -L "$1" ]; then printf 'link %s\n' "$(lsum "$1")"
  elif [ -f "$1" ]; then printf 'file %s\n' "$(sum "$1")"
  else return 1; fi
}

# The owner and mode a file has: "user:group mode" (mode in octal, as the manifest writes it, e.g. 0755).
has() {
  stat -f '%Su:%Sg 0%Lp' "$1" 2> /dev/null
}

domain_of() {   # domain_of KIND: system, gui/<uid> of the console user, or nothing (an agent with nobody logged in)
  if [ "$1" = daemon ]; then echo system; return; fi
  case "${2:-}" in
    com.unixnu.piano-osk-watch-loginwindow|com.unixnu.piano-rotated-loginwindow)
      if launchctl print gui/0 >/dev/null 2>&1; then echo gui/0; fi
      return ;;
  esac
  u=$(stat -f %u "$R/dev/console" 2> /dev/null || echo 0)
  if [ "$u" != 0 ]; then echo "gui/$u"
  elif [ "${2:-}" = com.unixnu.piano-osk-watch ] && launchctl print gui/0 >/dev/null 2>&1; then
    echo gui/0   # already at LoginWindow during first install
  fi
}

loaded() { launchctl print "$1/$2" > /dev/null 2>&1; }

# launchd can keep the old instance registered after bootout returns.
wait_for_bootout() {
  elapsed=0
  while :; do
    if detail=$(LC_ALL=C launchctl print "$1" 2>&1 >/dev/null); then
      if [ "$elapsed" -eq 10 ]; then
        printf 'previous instance still present after waiting 10 s\n'
        return 1
      fi
    else
      status=$?
      case "$status:$detail" in
        3:*|113:*|*"Could not find service "*) return 0 ;;
      esac
      printf 'could not confirm the previous instance exited (launchctl print exit %s%s)\n' "$status" "${detail:+: $detail}"
      return 1
    fi
    sleep 1
    elapsed=$((elapsed + 1))
  done
}

# launchd may still be completing the removal when the label first disappears.
bootstrap_after_bootout() {
  retries=0
  while :; do
    detail=$(LC_ALL=C launchctl bootstrap "$@" 2>&1 >/dev/null) && return 0
    status=$?
    case "$status:$detail" in
      5:*|36:*|*"In progress"*|*"in progress"*|*"Input/output error"*|*EIO*)
        if [ "$retries" -lt 3 ]; then
          sleep 1
          retries=$((retries + 1))
          continue
        fi ;;
    esac
    printf 'launchctl bootstrap exit %s after %s retries%s\n' "$status" "$retries" "${detail:+: $detail}"
    return 1
  done
}

ours() { [ -f "$STATE/receipt.tsv" ] && cut -f9 "$STATE/receipt.tsv" | grep -qxF "$1"; }

safe_parents() {
  parent=${1%/*}
  while [ -n "$parent" ]; do
    [ ! -L "$R$parent" ] || return 1
    parent=${parent%/*}
  done
}

# keep DEST DST: before the first take-over of a file this installer did not put in place, a copy of it in $STATE/prev/DEST (cp -p:
# its owner, mode and times). Never replaced once made: it is the file of before.
keep() {
  [ -e "$2" ] || [ -L "$2" ] || return 0
  ! ours "$1" || return 0
  saved=$STATE/prev$1
  stamp=$STATE/prev-sha256$1
  before=$(fingerprint "$2") || return 1
  case "$before" in *unknown|*' ') return 1 ;; esac
  if [ -e "$saved" ] || [ -L "$saved" ]; then
    kept=$(fingerprint "$saved") || return 1
    if [ -f "$stamp" ]; then [ "$(cat "$stamp")" = "$kept" ] && return 0; return 1; fi
    [ "$kept" = "$before" ] || return 1
  else
    [ ! -e "$stamp" ] || return 1
    if [ -L "$2" ]; then cpflags=-pPR; else cpflags=-p; fi
    mkdir -p "$(dirname "$saved")" && cp $cpflags "$2" "$saved.new" &&
      [ "$(fingerprint "$saved.new")" = "$before" ] && mv -fh "$saved.new" "$saved" || return 1
  fi
  mkdir -p "$(dirname "$stamp")" && printf '%s\n' "$before" > "$stamp.new" && mv -fh "$stamp.new" "$stamp" || return 1
  say "$1: the file in place was not installed by this installer: kept as $STATE/prev$1 (back when the manifest drops it)"
}

disabled() { launchctl print-disabled "$1" 2> /dev/null | grep -Eq "\"$2\" => (disabled|true)"; }

# mkdirs DIR: DIR and every missing parent, one level at a time, each 0755 (root:wheel)
mkdirs() {
  [ -d "$1" ] && return 0
  mkdirs "$(dirname "$1")" || return 1
  if [ "$NOCHOWN" = 1 ]; then install -d -m 755 "$1"; else install -d -o root -g wheel -m 755 "$1"; fi
}

# bundle_dirs DEST: the directories of DEST's plugin bundle, from DEST's parent up to the bundle root (none outside a bundle)
bundle_dirs() {
  case "$1" in /Library/GPUBundles/*.bundle/*|/Library/Audio/Plug-Ins/HAL/*.driver/*|/Library/PreferencePanes/*.prefPane/*|/Applications/PianoTabletSettings.app/*|/Applications/PianoMonitor.app/*) ;; *) return 0 ;; esac
  bd=$(dirname "$1")
  while [ "$bd" != / ]; do
    echo "$bd"
    case "${bd##*/}" in *.bundle|*.driver|*.prefPane|PianoTabletSettings.app|PianoMonitor.app) return 0 ;; esac
    bd=$(dirname "$bd")
  done
}

# bundle_fix DEST: every directory of DEST's plugin bundle 0755 root:wheel (repaired and logged; --check: reported). 1 when one is not.
bundle_fix() {
  bf=0
  while IFS= read -r bdir; do
    [ -n "$bdir" ] && [ -d "$R$bdir" ] || continue
    if [ "$NOCHOWN" = 1 ]; then bnow=$(has "$R$bdir" | cut -d' ' -f2); bexp=0755
    else bnow=$(has "$R$bdir"); bexp='root:wheel 0755'; fi
    [ "$bnow" = "$bexp" ] && continue
    if [ "$MODE" = --check ]; then say "$bdir: $bnow, a plugin bundle directory is $bexp"; bf=1; continue; fi
    if [ "$NOCHOWN" = 1 ]; then chmod 755 "$R$bdir"; else chown root:wheel "$R$bdir" && chmod 755 "$R$bdir"; fi ||
      { say "$bdir: could not be made $bexp"; bf=1; continue; }
    say "$bdir: directory $bnow -> $bexp (a plugin bundle directory)"
  done <<EOF
$(bundle_dirs "$1")
EOF
  return "$bf"
}

[ -f "$S/manifest.tsv" ] || { say "no manifest at $S/manifest.tsv"; exit 1; }
valid_rows "$S/manifest.tsv" || { say 'manifest has malformed or duplicate rows'; exit 1; }
# A persistent policy and its rollback require both files from one coherent unit.
policy_unit_on() {
  awk -F '\t' -v unit="$1" -v helper="$2" -v job="$3" -v kind="$4" '
  # An excluded passd service still has its inactive resource in the app seal.
  unit == "piano-passd-policy" && $1 == "piano-monitor-app" && $9 == job && $2 == "file" && $3 == 0 && $10 == "-" {next}
  $1 == unit || $9 == helper || $9 == job {
    if (NF != 10 || $1 != unit || $3 !~ /^[01]$/ || $5 != "root" || $6 != "wheel")
      bad = 1
    if ($9 == helper && $2 == "file" && $4 == "0755" && $10 == "-") {
      helpers++; on = $3
    } else if ($9 == job && $2 == kind && $4 == "0644" && ((kind == "file" && $10 == "-") || (kind != "file" && $10 == "com.unixnu." unit))) {
      jobs++; job_on = $3
    } else bad = 1
  }
  END {
    if (bad || ((helpers || jobs) && (helpers != 1 || jobs != 1 || on != job_on))) exit 1
    if (helpers) print on
  }' "$S/manifest.tsv"
}
passd_kind="file"
if awk -F '\t' '$9 == "/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist" {found=1} END {exit !found}' "$S/manifest.tsv"; then
  PASSD_AGENT=/Library/LaunchAgents/com.unixnu.piano-passd-policy.plist
  passd_kind=agent
fi
passd_on=$(policy_unit_on piano-passd-policy "$PASSD" "$PASSD_AGENT" "$passd_kind") ||
  { say 'passd policy: incomplete or invalid unit; hook refused'; exit 1; }
boot_quiet_on=$(policy_unit_on piano-boot-quiet "$BOOT_QUIET" "$BOOT_QUIET_DAEMON" daemon) ||
  { say 'boot quiet: incomplete or invalid unit; hook refused'; exit 1; }
if [ "$MODE" != --check ]; then
  safe_parents /private/var/db/piano-userland && [ ! -L "$STATE" ] || { say 'installer state has a symbolic link in its path'; exit 1; }
  mkdir -p "$STATE" || exit 1
  if [ "${PIANO_USERLAND_LOCK_HELD:-}" != "$STATE/install.lock" ]; then
    exec 9>> "$STATE/install.lock"
  fi
  # piano-first-login (RunAtLoad, every 15 s) and live updates briefly share this
  # lock. Wait for them as migrate.sh does instead of abandoning a boot pass.
  /usr/bin/lockf -s -t 30 9 || { say 'installer state is unavailable or another install is active'; exit 1; }
  for rows in receipt.tsv pending.tsv; do
    if [ -e "$STATE/$rows" ]; then
      valid_rows "$STATE/$rows" || { say "$rows has malformed or duplicate rows"; exit 1; }
    fi
  done
  : > "$STATE/receipt.tsv.new" || exit 1
  if [ -f "$STATE/pending.tsv" ]; then
    # Recover files from an interrupted pass before accepting a different manifest.
    while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
      case "$unit" in ''|'#'*) continue ;; esac
      safe_parents "$dest" || continue
      placed "$kind" "$R$dest" "$want" || continue
      printf '%s\n' "$unit$TAB$kind$TAB$on$TAB$mode$TAB$owner$TAB$group$TAB$want$TAB$staged$TAB$dest$TAB$label" >> "$STATE/receipt.tsv.new" || exit 1
    done < "$STATE/pending.tsv"
    if [ -f "$STATE/receipt.tsv" ]; then
      awk -F '\t' 'FILENAME == ARGV[1] {seen[tolower($9)]=1; next} !seen[tolower($9)]' \
        "$STATE/receipt.tsv.new" "$STATE/receipt.tsv" > "$STATE/previous.tsv.new" || exit 1
      cat "$STATE/previous.tsv.new" >> "$STATE/receipt.tsv.new" || exit 1
    fi
    mv -fh "$STATE/receipt.tsv.new" "$STATE/receipt.tsv" || exit 1
  fi
  : > "$STATE/pending.tsv" || exit 1
  : > "$STATE/receipt.tsv.new" || exit 1
fi

receipt_row() {
  printf '%s\n' "$unit$TAB$kind$TAB$on$TAB$mode$TAB$owner$TAB$group$TAB$want$TAB$staged$TAB$dest$TAB$label"
}

mark_pending() {
  receipt_row >> "$STATE/pending.tsv" || exit 1
}

restore_original() {
  case "$dest" in /Library/LaunchAgents/com.unixnu.piano-*.plist)
    if { [ "${dest##*/}" = com.unixnu.piano-monitor.plist ] && [ -f "$R$FIRST_LOGIN" ]; } ||
       [ -f "$R$LOGIN_JOB_DIR/${dest##*/}" ]; then
      # A taken-over copy may itself be the old login agent. Keep its original
      # snapshot for rollback without putting a second definition back in Aqua.
      rm -f "$dst" || return 1
      say "$dest: retired in favor of Piano Monitor"
      return 0
    fi ;;
  esac
  original=$STATE/prev$dest
  stamp=$STATE/prev-sha256$dest
  if [ -e "$original" ] || [ -L "$original" ] || [ -e "$stamp" ]; then
    sig=$(fingerprint "$original") || return 1
    case "$sig" in *unknown|*' ') return 1 ;; esac
    if [ -e "$stamp" ] && [ "$(cat "$stamp")" != "$sig" ]; then return 1; fi
    mkdirs "$(dirname "$dst")" && rm -f "$dst.piano-prev" &&
      cp -pPR "$original" "$dst.piano-prev" && [ "$(fingerprint "$dst.piano-prev")" = "$sig" ] &&
      mv -fh "$dst.piano-prev" "$dst" && [ "$(fingerprint "$dst")" = "$sig" ] || return 1
    printf '%s\n' "$dest" >> "$STATE/retired.tsv.new" || exit 1
    say "$dest: no longer in the manifest: the file it had replaced is back"
  else
    rm -f "$dst" || return 1
    say "$dest: removed (no longer in the manifest)"
  fi
}

# A smaller/older layer may retire the owner bundle. It must still exist when
# its per-user SM services are unregistered. Live revert performs the same step.
if [ "$MODE" != --check ] && ours "$FIRST_LOGIN" && ! cut -f9 "$S/manifest.tsv" | grep -qxF "$FIRST_LOGIN"; then
  first_want=$(awk -F '\t' -v file="$FIRST_LOGIN" '$9 == file {print $7}' "$STATE/receipt.tsv")
  if ! safe_parents "$FIRST_LOGIN" || ! placed file "$R$FIRST_LOGIN" "$first_want"; then
    say 'first-login rollback helper missing or changed; receipt kept'; exit 1
  fi
  "$R$FIRST_LOGIN" --revert || exit 1
fi

# 1. Files.
while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
  case "$unit" in ''|'#'*) continue ;; esac
  src=$S/$staged
  dst=$R$dest
  safe_parents "$dest" || { say "$dest: symbolic link in destination directory"; FAILED=1; continue; }
  if [ "$MODE" = --check ] && [ "$kind" = link ]; then
    if [ ! -L "$dst" ]; then say "$dest: not a symbolic link ($unit)"; FAILED=1; continue; fi
    got=$(lsum "$dst")
    [ "$got" = "$want" ] || { say "$dest: link target SHA-256 $got differs from the manifest ($unit)"; FAILED=1; }
    if [ "$NOCHOWN" != 1 ]; then now=$(has "$dst" | cut -d' ' -f1); [ "$now" = "$owner:$group" ] || { say "$dest: link owner $now, the manifest's $owner:$group ($unit)"; FAILED=1; }; fi
    continue
  fi
  if [ "$MODE" = --check ]; then
    if [ -L "$dst" ]; then say "$dest: a symbolic link, the manifest's is a file ($unit)"; FAILED=1; continue; fi
    if [ ! -f "$dst" ]; then say "$dest: missing ($unit)"; FAILED=1; continue; fi
    got=$(sum "$dst")
    [ "$got" = "$want" ] || { say "$dest: sha256 $got, the manifest's $want ($unit)"; FAILED=1; }
    if [ "$NOCHOWN" = 1 ]; then now=$(has "$dst" | cut -d' ' -f2); exp=$mode
    else now=$(has "$dst"); exp="$owner:$group $mode"; fi
    [ "$now" = "$exp" ] || { say "$dest: $now, the manifest's $exp ($unit)"; FAILED=1; }
    bundle_fix "$dest" || FAILED=1
    continue
  fi
  if [ ! -f "$src" ]; then say "$dest: the staged file $staged is missing: $unit not installed"; FAILED=1; continue; fi
  got=$(sum "$src")
  if [ "$got" != "$want" ]; then
    say "$dest: the staged file's sha256 is $got, not the manifest's $want (a torn copy?): $unit not installed"
    FAILED=1
    continue
  fi
  dir=$(dirname "$dst")
  mkdirs "$dir" || { say "$dest: its directory could not be made: $unit not installed"; FAILED=1; continue; }
  if [ "$kind" = link ]; then
    target=$(cat "$src")
    case "$target" in /*) ;; *) say "$dest: link target $target is not absolute: $unit not installed"; FAILED=1; continue ;; esac
    if placed link "$dst" "$want"; then
      keep "$dest" "$dst" || { say "$dest: no verified copy of the existing link could be kept"; FAILED=1; continue; }
      mark_pending
      if [ "$NOCHOWN" != 1 ] && [ "$(has "$dst" | cut -d' ' -f1)" != "$owner:$group" ]; then
        if chown -h "$owner:$group" "$dst"; then say "$dest: link owner -> $owner:$group"; else FAILED=1; fi
      fi
      continue
    fi
    if [ -d "$dst" ] && [ ! -L "$dst" ]; then say "$dest: a directory is there: link not installed ($unit)"; FAILED=1; continue; fi
    keep "$dest" "$dst" || { say "$dest: no copy of what it replaces could be kept: link not installed ($unit)"; FAILED=1; continue; }
    mark_pending
    rm -f "$dst.piano-link"
    if ln -s "$target" "$dst.piano-link" && { [ "$NOCHOWN" = 1 ] || chown -h "$owner:$group" "$dst.piano-link"; } &&
       placed link "$dst.piano-link" "$want" && mv -fh "$dst.piano-link" "$dst"; then
      say "$dest: link -> $target"
      CHANGED="$CHANGED$unit "
    else
      rm -f "$dst.piano-link"; say "$dest: link install failed ($unit)"; FAILED=1
    fi
    continue
  fi
  bundle_fix "$dest" || FAILED=1
  if [ -f "$dst" ] && [ ! -L "$dst" ] && cmp -s "$src" "$dst"; then
    keep "$dest" "$dst" || { say "$dest: no copy of the file in place could be kept: not taken over ($unit)"; FAILED=1; continue; }
    mark_pending
    if [ "$NOCHOWN" = 1 ]; then now=$(has "$dst" | cut -d' ' -f2); exp=$mode
    else now=$(has "$dst"); exp="$owner:$group $mode"; fi
    if [ "$now" != "$exp" ]; then
      if [ "$NOCHOWN" = 1 ]; then chmod "$mode" "$dst"; else chown "$owner:$group" "$dst" && chmod "$mode" "$dst"; fi ||
        { say "$dest: could not set owner/mode"; FAILED=1; continue; }
      say "$dest: owner/mode $now -> $exp"
    fi
    continue
  fi
  keep "$dest" "$dst" || { say "$dest: no copy of the file it replaces could be kept: not installed ($unit)"; FAILED=1; continue; }
  mark_pending
  rm -f "$dst.piano-new" || { FAILED=1; continue; }
  # Installation, read-back and rename share the same failure cleanup.
  # shellcheck disable=SC2015
  if [ "$NOCHOWN" = 1 ]; then install -m "$mode" "$src" "$dst.piano-new"; else install -o "$owner" -g "$group" -m "$mode" "$src" "$dst.piano-new"; fi &&
    placed "$kind" "$dst.piano-new" "$want" && mv -fh "$dst.piano-new" "$dst" ||
    { rm -f "$dst.piano-new"; say "$dest: install failed ($unit)"; FAILED=1; continue; }
  say "$dest: installed (sha256 ${want%"${want#????????????????}"})"
  CHANGED="$CHANGED$unit "
  case "$kind" in daemon|agent) PLIST_CHANGED="$PLIST_CHANGED$unit " ;; esac
done < "$S/manifest.tsv"

# A removed policy must restore its persistent state before losing its files.
if [ -z "$passd_on" ] && [ "$MODE" != --check ]; then
  passd_revert || { FAILED=1; PASSD_KEEP=1; }
fi
if [ -z "$boot_quiet_on" ] && [ "$MODE" != --check ] && ours "$BOOT_QUIET"; then
  boot_quiet_want=$(awk -F '\t' -v p="$BOOT_QUIET" '$9 == p {print $7}' "$STATE/receipt.tsv")
  boot_quiet_revert "$boot_quiet_want" || { FAILED=1; BOOT_QUIET_KEEP=1; }
fi

# 2. Verify installed bytes, keeping earlier receipt rows for failed updates or restores.
if [ "$MODE" != --check ]; then
  : > "$STATE/retired.tsv.new" || exit 1
  while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
    case "$unit" in ''|'#'*) continue ;; esac
    if placed "$kind" "$R$dest" "$want"; then receipt_row >> "$STATE/receipt.tsv.new" || exit 1
    else FAILED=1; fi
  done < "$STATE/pending.tsv"

  if [ -f "$STATE/receipt.tsv" ]; then
    while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
      case "$unit" in ''|'#'*) continue ;; esac
      if cut -f9 "$STATE/receipt.tsv.new" | grep -qixF "$dest"; then continue; fi
      if cut -f9 "$S/manifest.tsv" | grep -qixF "$dest" ||
         { [ "$unit" = piano-passd-policy ] && [ "$PASSD_KEEP" = 1 ]; } ||
         { [ "$unit" = piano-boot-quiet ] && [ "$BOOT_QUIET_KEEP" = 1 ]; }; then
        receipt_row >> "$STATE/receipt.tsv.new" || exit 1
        continue
      fi
      dst=$R$dest
      if ! safe_parents "$dest"; then
        say "$dest: symbolic link in rollback directory; receipt kept"
        receipt_row >> "$STATE/receipt.tsv.new" || exit 1
        FAILED=1
        continue
      fi
      if [ -e "$dst" ] || [ -L "$dst" ]; then
        if ! placed "$kind" "$dst" "$want"; then
          say "$dest: no longer in the manifest, but changed since it was installed: left"
          continue
        fi
      fi
      d=
      case "$kind" in daemon|agent) d=$(domain_of "$kind" "$label") ;; esac
      # Some released overlay receipts described these legacy jobs as files.
      # A login-window instance can also still be loaded beside the Aqua instance.
      case "$dest" in /Library/LaunchAgents/com.unixnu.piano-*.plist)
        old_label=${dest##*/}; old_label=${old_label%.plist}
        domains="gui/501 $(domain_of agent "$old_label")"
        if [ -z "$R" ]; then
          domains="$domains $(dscl . -list /Users UniqueID | awk '$NF >= 501 && $NF < 60000 {print "gui/" $NF}')"
        fi
        for gui in gui/0 $domains; do
          if loaded "$gui" "$old_label"; then launchctl bootout "$gui/$old_label" || { receipt_row >> "$STATE/receipt.tsv.new"; FAILED=1; continue 2; }; fi
        done ;;
      esac
      if { [ -z "$d" ] || ! loaded "$d" "$label" || launchctl bootout "$d/$label" 2>/dev/null; } &&
         restore_original; then continue; fi
      say "$dest: rollback failed; receipt and saved original kept"
      receipt_row >> "$STATE/receipt.tsv.new" || exit 1
      FAILED=1
    done < "$STATE/receipt.tsv"
  fi
  mv -fh "$STATE/receipt.tsv.new" "$STATE/receipt.tsv" || exit 1
  rm -f "$STATE/pending.tsv" "$STATE/previous.tsv.new" || exit 1
  while IFS= read -r dest; do
    rm -f "$STATE/prev$dest" "$STATE/prev-sha256$dest" || FAILED=1
  done < "$STATE/retired.tsv.new"
  rm -f "$STATE/retired.tsv.new" || exit 1
fi

# Install/check only after the file receipt is written in the installer tree:
# an interrupted first install must not leave an override with no file receipt.
# With a GUI this is synchronous; without one, prepare for the Aqua agent.
if [ -n "$passd_on" ]; then
  passd_valid=1
  while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
    [ "$unit" = piano-passd-policy ] || continue
    placed "$kind" "$R$dest" "$want" || passd_valid=0
  done < "$S/manifest.tsv"
  if [ "$passd_valid" != 1 ]; then say 'passd policy: incomplete unit; hook refused'; FAILED=1
  elif [ "$MODE" != --check ] && ! ours "$PASSD"; then say 'passd policy: file receipt missing; hook refused'; FAILED=1
  elif [ "$passd_on" = 0 ]; then
    if [ "$MODE" != --check ]; then sh "$R$PASSD" --remove || FAILED=1; fi
  elif [ "$MODE" = --check ]; then
    if ! sh "$R$PASSD" --check; then say 'passd policy: runtime verification failed'; FAILED=1; fi
  else
    # The policy drops to UID 501. The boot hook's umask can leave its
    # parent root-only even when the policy directory itself is owned by 501.
    if chmod a+x "$STATE"; then sh "$R$PASSD" --install || FAILED=1
    else say 'passd policy: state parent is not searchable; hook refused'; FAILED=1; fi
  fi
fi

# Older release overlays placed these jobs outside the installer's receipt.
# Retire only the verified final14/carried-layer bytes at their original paths.
retire_legacy_aqua_agents() {
  legacy_domains=
  while read -r suffix release_hash; do
    legacy_label=com.unixnu.piano-$suffix
    legacy_dest=/Library/LaunchAgents/$legacy_label.plist
    [ -e "$R$legacy_dest" ] || [ -L "$R$legacy_dest" ] || continue
    if [ "$suffix" != monitor ]; then
      cut -f9 "$S/manifest.tsv" | grep -qxF "$LOGIN_JOB_DIR/$legacy_label.plist" || continue
    fi
    if [ "$MODE" = --check ]; then
      say "$legacy_dest: legacy Aqua job still present"
      return 1
    fi
    if ! safe_parents "$legacy_dest" || ! placed file "$R$legacy_dest" "$release_hash"; then
      say "$legacy_dest: unrecognized legacy Aqua job kept"
      return 1
    fi
    if [ -z "$legacy_domains" ]; then
      legacy_domains="gui/0 gui/501 $(domain_of agent)"
      if [ -z "$R" ]; then
        legacy_users=$(dscl . -list /Users UniqueID) ||
          { say "$legacy_dest: could not enumerate local login accounts"; return 1; }
        legacy_domains="$legacy_domains $(printf '%s\n' "$legacy_users" |
          awk '$NF ~ /^[0-9]+$/ && $NF >= 501 && $NF < 60000 {print "gui/" $NF}')"
      fi
    fi
    for legacy_gui in $legacy_domains; do
      legacy_service=$legacy_gui/$legacy_label
      legacy_info=$(launchctl print "$legacy_service" 2>/dev/null) || continue
      legacy_path=$(printf '%s\n' "$legacy_info" | awk '$1 == "path" && $2 == "=" {print $3; exit}')
      # The same label can already be loaded from the bundle in another session.
      [ "$legacy_path" = "$legacy_dest" ] || continue
      launchctl bootout "$legacy_service" ||
        { say "$legacy_dest: bootout failed in $legacy_gui; will retry"; return 1; }
    done
    rm "$R$legacy_dest" || { say "$legacy_dest: retirement failed; will retry"; return 1; }
    say "$legacy_dest: retired in favor of Piano Monitor"
  done <<'EOF'
aerial-idle-still f76b5e5127db2a3d1ecae51dd9cde8c85f82be3924ea1ab006ced50495f17c63
camera-default 52c844d2d85e3c1f6df4441900993002f6e4b60643062de7e27383121a2a4eb0
coreimage-compat 5a6eb6d790401d0778a2aebf04719f0f68fe53cff69a75ddedc4e2e724a2661a
coreimage-restore b0b75d38a54f5ed03c7e7edfb4d2090980c251939ecbd02f14ce81f7db201c4c
login-front 82f8382a296bf75064f71ae6fe40d006f281cb0f9f4e454ad82e60bd3390f083
monitor 3d1c690fb907c961febdec1f626ef6e13f0b0d76ce3cda20d5ad06cab568c679
osk-watch 8c90e7878dd73b4a2e3d93d07579249f4d9ff3ccae9515de1ae823cd5a8a2419
passd-policy 2a92c2c91bdeaa493a6f707efadb9754af2ad2b5facdf2a21f777de5e9402cbd
rotated 075e4819e4d47048ea1a20c1dff46613298066d5bbcf3cebb47825fac168ec3a
slim-session f6c3b904e8d50b1f703ae534714c0c91202302669df28fa217bde0cd582d495e
EOF
}

if { [ "$FAILED" = 0 ] || [ "$MODE" = --check ]; } &&
   awk -F '\t' -v file="$FIRST_LOGIN" '$9 == file && $3 == 1 {seen=1} END {exit !seen}' "$S/manifest.tsv"; then
  if [ "$MODE" = --check ]; then first_mode=--check; else first_mode=--queue; fi
  if /usr/bin/codesign --verify --deep --strict "$R/Applications/PianoMonitor.app"; then
    if ! retire_legacy_aqua_agents; then
      FAILED=1
    elif ! detail=$("$R$FIRST_LOGIN" "$first_mode" "$S/manifest.tsv" 2>&1); then
      say "Piano Monitor $first_mode: $detail"
      FAILED=1
    elif [ -n "$detail" ]; then
      say "$detail"
    fi
  else say 'Piano Monitor seal failed; first-login registration refused'; FAILED=1; fi
fi

# 3. Jobs. Both reads of the manifest below are read-only.
# shellcheck disable=SC2094
while IFS=$TAB read -r unit kind on mode owner group want staged dest label; do
  case "$kind" in daemon|agent) ;; *) continue ;; esac
  d=$(domain_of "$kind" "$label")
  if [ -z "$d" ]; then
    [ "$on" = 1 ] && say "$label: an agent; nobody is logged in: the next login window or login loads it"
    continue
  fi
  if [ "$MODE" = --check ]; then
    if loaded "$d" "$label"; then say "$label: loaded in $d"
    elif [ "$on" = 1 ] && disabled "$d" "$label"; then say "$label: on in the manifest, turned off by the owner (launchctl disable)"
    # launchd removes a LaunchOnlyOnce job after its one run of the boot (launchctl print then fails), so "not loaded" is its normal state
    elif [ "$on" = 1 ] && [ "$(/usr/bin/plutil -extract LaunchOnlyOnce raw -o - "$R$dest" 2>/dev/null)" = true ]; then say "$label: a run-once job (LaunchOnlyOnce): launchd drops it after its run"
    elif [ "$on" = 1 ]; then say "$label: on in the manifest but not loaded in $d"; FAILED=1
    else say "$label: off (launchctl enable $d/$label turns it on)"; fi
    continue
  fi
  if ! safe_parents "$dest" || ! placed "$kind" "$R$dest" "$want"; then
    say "$label: job file failed read-back"; FAILED=1; continue
  fi
  if [ "$unit" = piano-boot-quiet ]; then
    boot_quiet_want=$(awk -F '\t' -v p="$BOOT_QUIET" '$9 == p {print $7}' "$S/manifest.tsv")
    if ! safe_parents "$BOOT_QUIET" || ! placed file "$R$BOOT_QUIET" "$boot_quiet_want" || ! ours "$BOOT_QUIET" || ! ours "$dest"; then
      say 'boot quiet: incomplete install; job refused'
      FAILED=1
      continue
    fi
    if [ "$boot_quiet_on" = 0 ]; then
      boot_quiet_revert "$boot_quiet_want" || FAILED=1
      continue
    fi
    if [ -f "$STATE/boot-quiet/retiring" ]; then
      if ! rm -f "$STATE/boot-quiet/retiring"; then
        say 'boot quiet: could not clear retirement; job refused'
        FAILED=1
        continue
      fi
      CHANGED="$CHANGED$unit " # reapply if launchd loaded the disabled waiter before the install
    fi
  fi
  case "$CHANGED" in *" $unit "*) changed=1 ;; *) changed=0 ;; esac
  if loaded "$d" "$label"; then
    [ "$changed" = 1 ] || continue
    case "$PLIST_CHANGED" in
      *" $unit "*)
        launchctl bootout "$d/$label" 2>/dev/null
        if ! detail=$(wait_for_bootout "$d/$label"); then
          say "$label: bootout in $d incomplete: $detail"; FAILED=1
        elif detail=$(bootstrap_after_bootout "$d" "$R$dest"); then say "$label: reloaded in $d (its job file changed)"
        elif [ "$on" = 0 ] || disabled "$d" "$label"; then say "$label: off now: booted out of $d"
        else say "$label: bootstrap in $d failed after the bootout: $detail"; FAILED=1; fi ;;
      *) if launchctl kickstart -k "$d/$label" > /dev/null 2>&1; then say "$label: restarted in $d (its files changed)"
         else say "$label: kickstart -k in $d failed"; FAILED=1; fi ;;
    esac
    continue
  fi
  [ "$on" = 1 ] || continue
  if disabled "$d" "$label"; then say "$label: turned off by the owner (launchctl disable): left off"; continue; fi
  if launchctl bootstrap "$d" "$R$dest" 2> /dev/null; then say "$label: loaded in $d"
  else say "$label: launchctl bootstrap $d failed"; FAILED=1; fi
done < "$S/manifest.tsv"

result=ok
[ "$FAILED" = 0 ] || result=failed
say "$MODE done: $result (changed:${CHANGED% })"
if [ "$MODE" != --check ]; then
  { date -u '+%Y-%m-%dT%H:%M:%SZ' 2> /dev/null; printf '%s' "$LOG"; } > "$STATE/last.txt.new" && mv -f "$STATE/last.txt.new" "$STATE/last.txt"
fi
exit "$FAILED"
