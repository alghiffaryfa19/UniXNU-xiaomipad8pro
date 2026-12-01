#!/bin/sh
# shellcheck disable=SC3043 # local is supported by macOS sh and dash.
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
#
# piano-boot-quiet: reversible, receipt-backed remediation for the macOS 27.3
# post-boot CPU/process/power startup storm on Xiaomi Pad 8 Pro (piano, SM8750).
#
# Follows the tooling/userland/piano-passd-policy.sh pattern:
#   - Uses only documented launchctl disable/enable/bootout/bootstrap and pmset.
#   - Never edits Apple binaries, system plists, or launchd databases directly.
#   - Records every prior override (true|false|default) once in a receipt before
#     changing anything, so repeated --apply is idempotent and --rollback restores
#     the exact prior effective state (with user/<uid> fallback when gui/<uid> is
#     absent).
#   - Explicitly skips force-enabled system jobs from persistent disable (trying
#     best-effort runtime bootout for com.apple.mobileactivationd only, which is
#     already disabled in disabled.plist yet loaded due to launchd force-enabled).
#   - Preserves Weather, desktop widgets, and core OS and hardware services.
#
# Usage:
#   piano-boot-quiet.sh [--profile recommended|minimal] [--include-home] [--uid 501]
#                       --dry-run | --apply | --status | --rollback
#   --boot applies once at launch, then waits for Aqua if the GUI policy is pending.
#
# Test seam (host unit tests only):
#   PIANO_USERLAND_ROOT=<dir>  prefix for state dir and /System/Library/Launch*
#   PIANO_BOOT_QUIET_NO_ROOT=1 skip root check in host tests
set -u
umask 077

R=${PIANO_USERLAND_ROOT:-}
STATE=$R/private/var/db/piano-userland/boot-quiet
RECEIPT=$STATE/receipt.tsv
POWERNAP_ORIG=$STATE/powernap.orig
LOCK=$STATE/policy.lock
POLICY_VER=bootquiet1
SESSION=com.unixnu.piano.slim.session
SYNC=com.unixnu.piano.boot-quiet.sync

MODE=''
PROFILE=recommended
INCLUDE_HOME=0
TARGET_UID=501
GUI_PENDING=0
NOTIFY_PID=''
NOTIFY_DIR=''

# ---------------------------------------------------------------------------
# Managed job lists (verified non-force-enabled on macOS 27.x; the 2026-12-01
# additions fairplayd and mediaanalysisd are checked with --dry-run/--status on the
# tablet: a force-enabled label shows as DRIFT loaded and moves to the bootout list)
#
# Audit note (2026-12-02, Gates 5/6 of the Apple-ecosystem REA): none of the safe
# desktop-UX jobs is ever listed in the buckets below — before and after that audit
# they stay enabled — and the daily desktop-UX unit (piano-desktop-ux) enables and
# loads them: com.apple.GameController.gamecontrollerd (system) and the gui/501 agents
# com.apple.GamePolicyAgent, com.apple.WindowManager.agent (its plist file is
# com.apple.WindowManager.plist), com.apple.usernoted and com.apple.chronod (owner
# policy keeps chronod and weatherd on in any case). Genuinely noisy/broken/useless jobs stay put:
# passd (piano-passd-policy), mobileactivationd (bootout), siriappintentsd, suggestd,
# duetexpertd, PerfPowerServices (k27-deny-exec + the desktop images' LOOPS),
# xprotectd's respawn loop (the images' LOOPS), fairplayd, mediaanalysisd (buckets).
# The Spotlight indexers (com.apple.metadata.mds, .index, .scan) are likewise never
# disabled here; piano-spotlight-index clears the VM-era seed's disable of them.
# ---------------------------------------------------------------------------

# Bucket 1: broken / SEP-less / hardware-absent on piano (system domain)
# com.apple.fairplayd (2026-12-01): no FairPlay kernel side on piano (FairPlayIOKit is
# not in the KC, no AvpFairPlay VirtIO device, no FairPlay keystore, mobileactivationd
# exec-denied), so it exits at start and launchd re-demands it every 10 s for a client
# message nobody receives (360 spawns/h). Disabled, its Mach services are not advertised
# and clients fail at once. FairPlay works neither before nor after.
SYS_BROKEN='
com.apple.prngseedd
com.apple.lskdd
com.apple.nfcd
com.apple.accessoryupdaterd
com.apple.fairplayd
'

# Tier 2A: pure telemetry / periodic reporting bloat (system domain)
SYS_TELEMETRY='
com.apple.SubmitDiagInfo
com.apple.usbctelemetryd
com.apple.csrutil.report
com.apple.logkextloadsd
com.apple.systemstats.daily
com.apple.powerdatad
'

# Best-effort runtime bootout only: force-enabled in launchd (disabled.plist is
# ignored at boot, causing 10 s EPERM loop against kernel k27-deny-exec).
SYS_FORCE_ENABLED_BOOTOUT='
com.apple.mobileactivationd
'

# Bucket 1 (gui/<uid> domain): agents that crash on every use on piano, in both profiles.
# com.apple.mediaanalysisd (2026-12-01): with no ANE its models run on the GPU path
# (NativeAdrenoMetal on PianoA830) and the process dies by a signal within seconds of
# every GPU session (204 crash reports on 2026-11-29, about 27/h while apps are used,
# each with a ReportCrash run). Off until the GPU lane closes that crash; the Photos
# analysis it serves crashes today anyway. Rollback restores the recorded state.
GUI_BROKEN='
com.apple.mediaanalysisd
'

# Tier 2A: pure telemetry / ad-attribution bloat (gui/<uid> domain)
GUI_TELEMETRY='
com.apple.ap.adprivacyd
com.apple.pluginkit.pkreporter
com.apple.appleseed.seedusaged
com.apple.loginwindow.LWWeeklyMessageTracer
com.apple.parsec-fbf
'

# Tier 2B: ANE-less ML / Duet / Siri / Intelligence / bloat agents re-enabled in v13.1y7
# (Owner policy: keep com.apple.weatherd and chronod/desktop widgets enabled.)
# com.apple.siriactionsd left this list on 2026-12-01: it serves
# com.apple.siri.VoiceShortcuts.xpc, without which the Control Center Stage Manager
# control (WindowManagerControlsExtension) cannot serialize StageManagerToggleIntent and
# dies in WidgetKit/ControlAction.swift:70 at every login. retire_stale() gives an
# installed system its recorded state back.
GUI_BLOAT='
com.apple.duetexpertd
com.apple.amsengagementd
com.apple.tipsd
com.apple.newsd
com.apple.gamed
com.apple.peopled
com.apple.speech.speechdatainstallerd
com.apple.assistantd
com.apple.siriinferenced
com.apple.siriknowledged
com.apple.siriappintentsd
com.apple.suggestd
com.apple.SiriTTSTrainingAgent
com.apple.intelligencecontextd
com.apple.intelligenceflowd
com.apple.intelligenceplatformd
com.apple.intelligencetasksd
com.apple.visualintelligenced
com.apple.callintelligenced
com.apple.knowledgeconstructiond
com.apple.spotlightknowledged
com.apple.spotlightknowledged.importer
com.apple.spotlightknowledged.updater
'

say() {
  printf 'piano-boot-quiet: %s\n' "$*"
  logger -t piano-boot-quiet "$*" 2>/dev/null || true
}

usage() {
  cat >&2 <<'EOF'
Usage: piano-boot-quiet.sh [--profile recommended|minimal] [--include-home] [--uid N] --dry-run|--apply|--status|--rollback
EOF
  exit 2
}

while [ $# -gt 0 ]; do
  case "$1" in
    --dry-run|--apply|--status|--rollback|--boot)
      [ -z "$MODE" ] || usage
      MODE=$1
      ;;
    --profile)
      shift; [ $# -gt 0 ] || usage
      case "$1" in recommended|minimal) PROFILE=$1 ;; *) usage ;; esac
      ;;
    --include-home) INCLUDE_HOME=1 ;;
    --uid)
      shift; [ $# -gt 0 ] || usage
      case "$1" in ''|*[!0-9]*) usage ;; *) TARGET_UID=$1 ;; esac
      ;;
    -h|--help) usage ;;
    *) usage ;;
  esac
  shift
done
[ -n "$MODE" ] || usage

GUI_DOMAIN="gui/$TARGET_UID"

# Emit "DOMAIN LABEL" lines for the selected profile.
target_list() {
  for l in $SYS_BROKEN $SYS_TELEMETRY; do
    [ -n "$l" ] && printf 'system %s\n' "$l"
  done
  for l in $GUI_BROKEN $GUI_TELEMETRY; do
    [ -n "$l" ] && printf '%s %s\n' "$GUI_DOMAIN" "$l"
  done
  if [ "$PROFILE" = recommended ]; then
    for l in $GUI_BLOAT; do
      [ -n "$l" ] && printf '%s %s\n' "$GUI_DOMAIN" "$l"
    done
  fi
  if [ "$INCLUDE_HOME" = 1 ]; then
    printf '%s %s\n' "$GUI_DOMAIN" "com.apple.homed"
  fi
}

# Every label any profile or option may apply ("DOMAIN LABEL"), whatever this run selected.
all_labels() {
  for l in $SYS_BROKEN $SYS_TELEMETRY; do
    [ -n "$l" ] && printf 'system %s\n' "$l"
  done
  for l in $GUI_BROKEN $GUI_TELEMETRY $GUI_BLOAT com.apple.homed; do
    [ -n "$l" ] && printf '%s %s\n' "$GUI_DOMAIN" "$l"
  done
}

# DOM LABEL: true when a list still names LABEL for DOM's kind (system or a user's GUI).
is_listed() {
  local sys=0
  [ "$1" = system ] && sys=1
  all_labels | awk -v s="$sys" -v l="$2" '(($1 == "system") == (s == 1)) && $2 == l { f=1 } END { exit !f }'
}

plist_path() {
  if [ "$1" = system ]; then
    printf '%s/System/Library/LaunchDaemons/%s.plist\n' "$R" "$2"
  else
    printf '%s/System/Library/LaunchAgents/%s.plist\n' "$R" "$2"
  fi
}

domain_present() { launchctl print "$1" >/dev/null 2>&1; }
job_loaded() { launchctl print "$1/$2" >/dev/null 2>&1; }

# Return normalized override state: true | false | default. Non-zero on launchctl error.
read_override() {
  local dom="$1" label="$2" values
  values=$(launchctl print-disabled "$dom" 2>/dev/null) || return 1
  printf '%s\n' "$values" | awk -v k="\"$label\"" '
    $1 == k && $2 == "=>" {
      v=$3
      if (v == "true" || v == "disabled") { print "true"; found=1; exit 0 }
      if (v == "false" || v == "enabled") { print "false"; found=1; exit 0 }
      print "unknown"; found=1; exit 0
    }
    END { if (!found) print "default" }
  '
}

read_ac_powernap() {
  pmset -g custom 2>/dev/null | awk '
    /^AC Power:/ { in_ac=1; next }
    /^[A-Za-z].*Power:/ { in_ac=0 }
    in_ac && $1 == "powernap" { print $2; found=1; exit 0 }
    END { if (!found) print "unknown" }
  '
}

require_root() {
  [ "${PIANO_BOOT_QUIET_NO_ROOT:-0}" = 1 ] && return 0
  if [ "$(id -u)" != 0 ]; then
    say "FAIL $MODE requires root (run with sudo)"
    exit 1
  fi
}

ensure_state_dir() {
  [ ! -L "$STATE" ] || { say "FAIL state directory is a symlink: $STATE"; exit 1; }
  mkdir -p "$STATE" && chmod 700 "$STATE" || { say "FAIL cannot create $STATE"; exit 1; }
}

acquire_lock() {
  ensure_state_dir
  [ ! -L "$LOCK" ] || exit 1
  exec 9>> "$LOCK"
  /usr/bin/lockf -s -t 5 9 || { say "FAIL state is locked ($LOCK)"; exit 1; }
}

cleanup() {
  if [ -n "$NOTIFY_PID" ]; then
    kill "$NOTIFY_PID" 2>/dev/null || true
    wait "$NOTIFY_PID" 2>/dev/null || true
  fi
  if [ -n "$NOTIFY_DIR" ]; then
    rm -f "$NOTIFY_DIR/events"
    rmdir "$NOTIFY_DIR"
  fi
}

trap cleanup EXIT
trap 'exit 1' HUP INT TERM

receipt_has() {
  [ -f "$RECEIPT" ] && awk -v d="$1" -v l="$2" '$1 == d && $2 == l { f=1; exit 0 } END { exit !f }' "$RECEIPT"
}

receipt_add() {
  # Append domain<TAB>label<TAB>original once (atomic rewrite).
  receipt_has "$1" "$2" && return 0
  {
    [ -f "$RECEIPT" ] && cat "$RECEIPT"
    printf '%s\t%s\t%s\n' "$1" "$2" "$3"
  } > "$RECEIPT.new" && mv -f "$RECEIPT.new" "$RECEIPT"
}

write_status() {
  printf '%s\n' "$*" > "$STATE/status.new" && mv -f "$STATE/status.new" "$STATE/status"
}

# ---------------------------------------------------------------------------
# --dry-run
# ---------------------------------------------------------------------------
do_dry_run() {
  local dom label gui_up=0 cur ld pn
  domain_present "$GUI_DOMAIN" && gui_up=1
  say "DRY-RUN profile=$PROFILE uid=$TARGET_UID home=$INCLUDE_HOME gui_present=$gui_up"
  target_list | while read -r dom label; do
    if [ "$dom" != system ] && [ "$gui_up" = 0 ]; then
      printf '  PLAN  %-10s %-48s prior=PENDING (gui absent)\n' "$dom" "$label"
      continue
    fi
    cur=$(read_override "$dom" "$label" 2>/dev/null || echo "err")
    if job_loaded "$dom" "$label"; then ld=loaded; else ld=unloaded; fi
    printf '  PLAN  %-10s %-48s prior=%-7s state=%-8s -> disable%s\n' \
      "$dom" "$label" "$cur" "$ld" "$([ "$ld" = loaded ] && echo '+bootout' || echo '')"
  done
  for label in $SYS_FORCE_ENABLED_BOOTOUT; do
    [ -n "$label" ] || continue
    if job_loaded system "$label"; then ld=loaded; else ld=unloaded; fi
    printf '  BEST  %-10s %-48s force-enabled state=%-8s -> runtime bootout only\n' system "$label" "$ld"
  done
  if [ -f "$RECEIPT" ]; then
    while IFS='	' read -r dom label orig; do
      [ -n "$dom" ] || continue
      is_listed "$dom" "$label" ||
        printf '  RETIRE %-9s %-48s no list names it -> back to %s\n' "$dom" "$label" "$orig"
    done < "$RECEIPT"
  fi
  pn=$(read_ac_powernap)
  printf '  PMSET AC powernap=%s -> 0\n' "$pn"
  say "DRY-RUN complete (zero changes made)"
}

# ---------------------------------------------------------------------------
# --apply
# ---------------------------------------------------------------------------
do_apply() {
  local scope=${1:-all} dom label gui_up=0 cur after errs=0 applied=0 pending=0 fe_note=''
  require_root
  acquire_lock
  if [ "$MODE" = --boot ] && [ -f "$STATE/retiring" ]; then
    say 'automatic apply paused for installer rollback'
    GUI_PENDING=0
    return 0
  fi

  domain_present "$GUI_DOMAIN" && gui_up=1

  retire_stale || { say "FAIL cannot rewrite the receipt for retired labels"; exit 1; }
  errs=$((errs + RETIRE_ERRS))
  pending=$((pending + RETIRE_WAIT))
  [ "$RETIRED" -gt 0 ] && fe_note="$fe_note retired=$RETIRED"

  # Use a temp file for list iteration so variable mutations stay in this shell.
  target_list > "$STATE/targets.tmp" || { say "FAIL cannot build target list"; exit 1; }

  while read -r dom label; do
    [ -n "$dom" ] || continue
    if [ "$dom" = system ] && [ "$scope" = gui ]; then continue; fi
    if [ "$dom" != system ] && [ "$gui_up" = 0 ]; then
      pending=$((pending + 1))
      continue
    fi
    cur=$(read_override "$dom" "$label") || {
      say "FAIL $dom/$label: cannot read current disabled override"
      errs=$((errs + 1))
      continue
    }
    case "$cur" in
      true|false|default) ;;
      *)
        say "FAIL $dom/$label: unrecognized override '$cur'"
        errs=$((errs + 1))
        continue
        ;;
    esac
    if ! receipt_add "$dom" "$label" "$cur"; then
      say "FAIL $dom/$label: cannot write receipt"
      errs=$((errs + 1))
      continue
    fi
    if [ "$cur" != true ]; then
      if ! launchctl disable "$dom/$label" >/dev/null 2>&1; then
        say "FAIL $dom/$label: launchctl disable failed"
        errs=$((errs + 1))
        continue
      fi
      after=$(read_override "$dom" "$label") || after=err
      if [ "$after" != true ]; then
        say "FAIL $dom/$label: disable did not persist (got '$after')"
        errs=$((errs + 1))
        continue
      fi
    fi
    if job_loaded "$dom" "$label"; then
      if ! launchctl bootout "$dom/$label" >/dev/null 2>&1; then
        # Check if it already exited/unloaded concurrently.
        if job_loaded "$dom" "$label"; then
          say "FAIL $dom/$label: bootout failed and job remains loaded"
          errs=$((errs + 1))
          continue
        fi
      fi
    fi
    applied=$((applied + 1))
  done < "$STATE/targets.tmp"
  rm -f "$STATE/targets.tmp"

  if [ "$scope" = all ]; then
    quiet_system_extras
    configure_powernap || errs=$((errs + 1))
  fi

  GUI_PENDING=$pending
  if [ "$errs" -gt 0 ]; then
    write_status "FAIL applied=$applied pending=$pending errors=$errs profile=$PROFILE policy=$POLICY_VER"
    say "FAIL applied=$applied pending=$pending errors=$errs (receipt retained for retry/rollback)"
    return 1
  fi
  if [ "$pending" -gt 0 ]; then
    write_status "PENDING applied=$applied pending=$pending profile=$PROFILE uid=$TARGET_UID policy=$POLICY_VER" || return 1
    say "PENDING applied=$applied gui_pending=$pending (needs UID $TARGET_UID login)$fe_note"
    return 0
  fi
  write_status "PASS applied=$applied pending=0 profile=$PROFILE uid=$TARGET_UID policy=$POLICY_VER" || return 1
  say "PASS applied=$applied profile=$PROFILE uid=$TARGET_UID$fe_note"
}

quiet_system_extras() {
  local label
  # Best-effort runtime bootout for force-enabled looping jobs.
  for label in $SYS_FORCE_ENABLED_BOOTOUT; do
    [ -n "$label" ] || continue
    if job_loaded system "$label"; then
      if launchctl bootout "system/$label" >/dev/null 2>&1 && ! job_loaded system "$label"; then
        fe_note="$fe_note $label=booted_out"
      else
        fe_note="$fe_note $label=force_enabled_kept"
      fi
    else
      fe_note="$fe_note $label=already_unloaded"
    fi
  done
}

configure_powernap() {
  local pn
  pn=$(read_ac_powernap)
  case "$pn" in
    0|1) ;;
    *) say 'AC Power Nap setting unavailable; left as is'; return 0 ;;
  esac
  if [ ! -f "$POWERNAP_ORIG" ]; then
    if ! { printf '%s\n' "$pn" > "$POWERNAP_ORIG.new" && mv -f "$POWERNAP_ORIG.new" "$POWERNAP_ORIG"; }; then
      say 'FAIL could not save AC Power Nap receipt'
      return 1
    fi
  fi
  [ "$pn" = 0 ] || pmset -c powernap 0 >/dev/null 2>&1 || { say 'FAIL pmset -c powernap 0 failed'; return 1; }
}

do_boot() {
  local key
  do_apply || return 1
  exec 9>&-
  [ "$GUI_PENDING" -gt 0 ] || return 0

  # The existing Aqua agent posts SESSION once per login. SYNC closes the
  # race between the first GUI check and registering the listener.
  NOTIFY_DIR=$(mktemp -d "${TMPDIR:-/tmp}/piano-boot-quiet.XXXXXXXX") || return 1
  mkfifo "$NOTIFY_DIR/events" || return 1
  notifyutil -w "$SESSION" -w "$SYNC" -p "$SYNC" > "$NOTIFY_DIR/events" &
  NOTIFY_PID=$!
  exec 3< "$NOTIFY_DIR/events"
  rm -f "$NOTIFY_DIR/events" && rmdir "$NOTIFY_DIR" && NOTIFY_DIR=''
  while read -r key _ <&3; do
    case "$key" in "$SESSION"|"$SYNC") ;; *) continue ;; esac
    domain_present "$GUI_DOMAIN" || continue
    do_apply gui || return 1
    exec 9>&-
    [ "$GUI_PENDING" = 0 ] && return 0
  done
  say "FAIL login notification listener ended with $GUI_DOMAIN pending"
  return 1
}

# ---------------------------------------------------------------------------
# --status
# ---------------------------------------------------------------------------
do_status() {
  local dom label cur ld ok=0 drift=0 pending=0 pn last=''
  if [ ! -f "$RECEIPT" ]; then
    say "NOT_APPLIED no receipt at $RECEIPT"
    exit 1
  fi
  while IFS='	' read -r dom label orig; do
    [ -n "$dom" ] || continue
    if ! is_listed "$dom" "$label"; then
      say "RETIRE pending $dom/$label: no list names it; the next apply restores '$orig'"
      pending=$((pending + 1))
      continue
    fi
    if [ "$dom" != system ] && ! domain_present "$dom"; then
      pending=$((pending + 1))
      continue
    fi
    cur=$(read_override "$dom" "$label" 2>/dev/null || echo err)
    if job_loaded "$dom" "$label"; then ld=loaded; else ld=unloaded; fi
    if [ "$cur" = true ] && [ "$ld" = unloaded ]; then
      ok=$((ok + 1))
    else
      say "DRIFT $dom/$label override=$cur state=$ld (expected true/unloaded)"
      drift=$((drift + 1))
    fi
  done < "$RECEIPT"
  pn=$(read_ac_powernap)
  if [ -f "$POWERNAP_ORIG" ] && [ "$pn" != 0 ]; then
    say "DRIFT AC powernap=$pn (expected 0)"
    drift=$((drift + 1))
  fi
  if [ "$drift" -gt 0 ]; then
    say "FAIL ok=$ok drift=$drift pending=$pending ac_powernap=$pn"
    exit 1
  fi
  if [ -f "$STATE/status" ]; then read -r last _ < "$STATE/status" || :; fi
  if [ "$last" = FAIL ]; then
    say "FAIL last policy run failed; inspect $STATE/status"
    exit 1
  fi
  if [ "$pending" -gt 0 ] || [ "$last" = PENDING ]; then
    say "PENDING ok=$ok ac_powernap=$pn (GUI policy waiting for login or apply)"
    exit 0
  fi
  say "PASS ok=$ok drift=0 ac_powernap=$pn receipt=$RECEIPT"
}

# ---------------------------------------------------------------------------
# Restoring one receipt entry (--rollback, and retire_stale during --apply/--boot)
# ---------------------------------------------------------------------------
# DOM LABEL ORIG: put the job's override back to ORIG (true|false|default) and, for an
# enabled original in a live domain, load it again. 0 restored; 1 failed (said why);
# 2 neither DOM nor user/<uid> exists yet (silent: the caller decides).
restore_entry() {
  local dom="$1" label="$2" orig="$3" eff_dom="$1" after plist
  if [ "$dom" != system ] && ! domain_present "$dom"; then
    eff_dom=user/${dom#gui/}
    domain_present "$eff_dom" || return 2
  fi
  case "$orig" in
    true)
      if ! launchctl disable "$eff_dom/$label" >/dev/null 2>&1; then
        say "FAIL $eff_dom/$label: restoring original disabled state failed"
        return 1
      fi
      after=$(read_override "$eff_dom" "$label" 2>/dev/null || echo err)
      if [ "$after" != true ]; then
        say "FAIL $eff_dom/$label: original disabled state did not verify (got '$after')"
        return 1
      fi
      ;;
    false|default)
      if ! launchctl enable "$eff_dom/$label" >/dev/null 2>&1; then
        say "FAIL $eff_dom/$label: launchctl enable failed"
        return 1
      fi
      after=$(read_override "$eff_dom" "$label" 2>/dev/null || echo err)
      if [ "$after" != false ]; then
        say "FAIL $eff_dom/$label: restored enabled state did not verify (got '$after')"
        return 1
      fi
      # Re-bootstrap into live domain when plist exists and domain is active (system or gui).
      plist=$(plist_path "$dom" "$label")
      if [ "$eff_dom" = "$dom" ] && [ -f "$plist" ] && ! job_loaded "$eff_dom" "$label"; then
        if ! launchctl bootstrap "$eff_dom" "$plist" >/dev/null 2>&1; then
          say "FAIL $eff_dom/$label: bootstrap of $plist failed"
          return 1
        fi
      fi
      ;;
    *)
      say "FAIL $dom/$label: corrupt receipt original='$orig'"
      return 1
      ;;
  esac
  return 0
}

# A receipt entry whose label no list names any more (taken out of this script, as
# com.apple.siriactionsd on 2026-12-01) is given its recorded original back and leaves
# the receipt, so removing a label from a list undoes it on installed systems too. An
# entry whose user domain does not exist yet waits for the login pass (RETIRE_WAIT).
RETIRED=0
RETIRE_WAIT=0
RETIRE_ERRS=0
retire_stale() {
  local dom label orig rc
  RETIRED=0; RETIRE_WAIT=0; RETIRE_ERRS=0
  [ -f "$RECEIPT" ] || return 0
  : > "$RECEIPT.keep" || return 1
  while IFS='	' read -r dom label orig; do
    [ -n "$dom" ] || continue
    if is_listed "$dom" "$label"; then
      printf '%s\t%s\t%s\n' "$dom" "$label" "$orig" >> "$RECEIPT.keep" || return 1
      continue
    fi
    restore_entry "$dom" "$label" "$orig"
    rc=$?
    case "$rc" in
      0)
        RETIRED=$((RETIRED + 1))
        say "retired $dom/$label: no list names it any more; restored its recorded state '$orig'"
        continue
        ;;
      2) RETIRE_WAIT=$((RETIRE_WAIT + 1)) ;;
      *) RETIRE_ERRS=$((RETIRE_ERRS + 1)) ;;
    esac
    printf '%s\t%s\t%s\n' "$dom" "$label" "$orig" >> "$RECEIPT.keep" || return 1
  done < "$RECEIPT"
  mv -f "$RECEIPT.keep" "$RECEIPT"
}

# ---------------------------------------------------------------------------
# --rollback
# ---------------------------------------------------------------------------
do_rollback() {
  local dom label orig restored=0 errs=0 orig_pn rc
  require_root
  acquire_lock

  if [ ! -f "$RECEIPT" ] && [ ! -f "$POWERNAP_ORIG" ]; then
    say "RESTORED no prior policy receipt found"
    exit 0
  fi

  if [ -f "$RECEIPT" ]; then
    : > "$STATE/pending-rollback.tsv" || return 1
    while IFS='	' read -r dom label orig; do
      [ -n "$dom" ] || continue
      restore_entry "$dom" "$label" "$orig"
      rc=$?
      if [ "$rc" != 0 ]; then
        [ "$rc" = 2 ] && say "FAIL $dom/$label: neither $dom nor user/${dom#gui/} available; keeping receipt"
        printf '%s\t%s\t%s\n' "$dom" "$label" "$orig" >> "$STATE/pending-rollback.tsv" || return 1
        errs=$((errs + 1))
        continue
      fi
      restored=$((restored + 1))
    done < "$RECEIPT"

    if [ -s "$STATE/pending-rollback.tsv" ]; then
      mv -f "$STATE/pending-rollback.tsv" "$RECEIPT" || return 1
    else
      rm -f "$STATE/pending-rollback.tsv" "$RECEIPT" || return 1
    fi
  fi

  if [ -f "$POWERNAP_ORIG" ]; then
    orig_pn=$(cat "$POWERNAP_ORIG")
    case "$orig_pn" in
      0|1)
        if pmset -c powernap "$orig_pn" >/dev/null 2>&1; then
          rm -f "$POWERNAP_ORIG" || return 1
        else
          say "FAIL pmset -c powernap $orig_pn restore failed"
          errs=$((errs + 1))
        fi
        ;;
      *)
        say "FAIL invalid powernap receipt '$orig_pn'"
        errs=$((errs + 1))
        ;;
    esac
  fi

  if [ "$errs" -gt 0 ]; then
    write_status "FAIL rollback restored=$restored errors=$errs"
    say "FAIL rollback restored=$restored errors=$errs (unrestored entries kept in receipt)"
    exit 1
  fi
  write_status "RESTORED count=$restored policy=$POLICY_VER"
  say "RESTORED count=$restored"
}

case "$MODE" in
  --boot)     do_boot ;;
  --dry-run)  do_dry_run ;;
  --apply)    do_apply ;;
  --status)   do_status ;;
  --rollback) do_rollback ;;
esac
