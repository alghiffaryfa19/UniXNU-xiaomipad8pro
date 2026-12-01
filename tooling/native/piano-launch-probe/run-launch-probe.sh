#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
#
# run-launch-probe.sh (host side, the Mac that holds the tablet's USB): time app launches on the tablet to their first window and
# record WHERE each launch spent its time, one app after the other, in one tablet hold. Part of piano-launch-probe
# (the release analysis, the Fix-image gate's live checks L2/L3).
#
#   run-launch-probe.sh OUTDIR 'App Name:ProcName' ['App Name:ProcName' ...]
#   env: PLP_TIMEOUT (25 s), PLP_SPIN (1: a whole-system spindump over the launch, 0: none), PLP_SPIN_S (12),
#        PLP_QUIT_FIRST (0: an app that already runs is skipped; 1: TERM it first), PLP_QUIT_AFTER (1: TERM it at the end),
#        PLP_TSSH (/tmp/tssh), PLP_TSUDO (/tmp/tsudo), PLP_LAUNCHWATCH (a built launchwatch; default: build.sh into OUTDIR).
#
# Per app, OUTDIR/<proc>/: state-before.txt / state-after.txt (cpufreq state, power source, skin, uptime), watch.tsv
# (launchwatch: every window of the new process with its CG layer, the verdict), front.txt (lsappinfo front after the window),
# log.ndjson (the process's unified log over the launch, root, --info --debug), gaps.txt (loggaps.py), spindump.txt (root,
# whole system, then cut to the app's pid by the reader). Nothing on the tablet is changed except: the app is launched and
# (PLP_QUIT_AFTER=1) TERMed, and /tmp/plp holds launchwatch and the spindumps (removed at the end).
#
# Rules it follows (CLAUDE.md "Run quality"): ssh answered is checked first; every capture has a known-positive (the RESULT line,
# the pid's own log lines, the spindump header naming the pid); a capture that fails makes the app's row VOID, not a result.
set -u
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
out=${1:?OUTDIR}
shift
[ $# -ge 1 ] || { echo "usage: $0 OUTDIR 'App Name:ProcName' ..." >&2; exit 64; }
TSSH=${PLP_TSSH:-/tmp/tssh}
TSUDO=${PLP_TSUDO:-/tmp/tsudo}
TMO=${PLP_TIMEOUT:-25}
SPIN=${PLP_SPIN:-1}
SPIN_S=${PLP_SPIN_S:-12}
QUIT_FIRST=${PLP_QUIT_FIRST:-0}
QUIT_AFTER=${PLP_QUIT_AFTER:-1}
mkdir -p "$out"
summary=$out/summary.tsv

lw=${PLP_LAUNCHWATCH:-}
if [ -z "$lw" ]; then
  lw=$out/launchwatch
  bash "$here/build.sh" "$lw" || { echo "FATAL: launchwatch build failed" >&2; exit 2; }
fi

"$TSSH" 'echo PLP-SSH-OK; mkdir -p /tmp/plp' | grep -q PLP-SSH-OK || { echo "FATAL: tablet ssh did not answer" >&2; exit 2; }
"$TSSH" 'cat > /tmp/plp/launchwatch && chmod +x /tmp/plp/launchwatch && /tmp/plp/launchwatch -r /dev/null >/dev/null; echo rc=$?' \
  < "$lw" | grep -q 'rc=4' || { echo "FATAL: launchwatch did not run on the tablet (replay of /dev/null must exit 4)" >&2; exit 2; }

state() {
  "$TSSH" 'date "+%Y-%m-%d %H:%M:%S"; uptime; pmset -g batt 2>/dev/null | head -2; sysctl machdep.piano_cpufreq_state machdep.piano_thermal_state 2>/dev/null | cut -c1-600; sysctl -n kern.cs_native4k_skipped_blobs 2>/dev/null' 2>&1
}

printf 'app\tproc\tverdict\tt_pid\tt_first\tfirst_layer\tt_normal\tt_modal\tlog_events\tspindump\n' > "$summary"
for spec in "$@"; do
  app=${spec%%:*}
  proc=${spec#*:}
  [ "$proc" != "$spec" ] || proc=$app
  d=$out/$(printf '%s' "$proc" | tr ' /' '__')
  mkdir -p "$d"
  echo "== $app ($proc)"
  running=$("$TSSH" "pgrep -f 'MacOS/$proc\$' | head -1")
  if [ -n "$running" ]; then
    if [ "$QUIT_FIRST" = 1 ]; then
      "$TSSH" "kill -TERM $running; for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 $running 2>/dev/null || break; sleep 0.5; done"
    else
      echo "  SKIP: $proc already runs (pid $running); PLP_QUIT_FIRST=1 quits it first"
      printf '%s\t%s\tSKIP-running\t\t\t\t\t\t\t\n' "$app" "$proc" >> "$summary"
      continue
    fi
  fi
  state > "$d/state-before.txt"
  spin_file=/tmp/plp/$(printf '%s' "$proc" | tr ' /' '__').spindump.txt
  if [ "$SPIN" = 1 ]; then
    # tsudo wraps the command in sh -c '...': no single quotes inside.
    "$TSUDO" "rm -f \"$spin_file\"; nohup spindump -noTarget $SPIN_S 10 -noBinary -o \"$spin_file\" >/dev/null 2>&1 & echo spin-started" > "$d/spin-start.txt"
    sleep 1
  fi
  "$TSSH" "/tmp/plp/launchwatch -s -t $TMO -a '$app' -p '$proc'" > "$d/watch.tsv" 2> "$d/watch.err"
  "$TSSH" 'a=$(lsappinfo front); echo "$a"; lsappinfo info "$a" | grep -E "bundleID|pid =|type ="' > "$d/front.txt" 2>&1
  res=$(grep '^RESULT' "$d/watch.tsv")
  epoch=$(awk -F'\t' '/^START/ {sub("epoch=", "", $2); print $2}' "$d/watch.tsv")
  pid=$(printf '%s' "$res" | tr '\t' '\n' | awk -F= '$1=="pid" {print $2}')
  verdict=$(printf '%s' "$res" | tr '\t' '\n' | awk -F= '$1=="verdict" {print $2}')
  field() { printf '%s' "$res" | tr '\t' '\n' | awk -F= -v k="$1" '$1==k {print $2}'; }
  nlog=VOID
  if [ -n "$pid" ] && [ "$pid" != 0 ] && [ -n "$epoch" ]; then
    start=$(date -r "${epoch%.*}" '+%Y-%m-%d %H:%M:%S')
    end=$(date -r $(( ${epoch%.*} + TMO + 2 )) '+%Y-%m-%d %H:%M:%S')
    "$TSUDO" "log show --start \"$start\" --end \"$end\" --predicate \"processID == $pid\" --style ndjson --info --debug" > "$d/log.ndjson"
    python3 -I "$here/loggaps.py" "$d/log.ndjson" --pid "$pid" > "$d/gaps.txt" 2>&1
    nlog=$(awk '/^events/ {print $2; exit}' "$d/gaps.txt")
  fi
  spin_ok=none
  if [ "$SPIN" = 1 ]; then
    sleep $(( SPIN_S + 2 ))
    for i in 1 2 3 4 5 6 7 8 9 10 11 12; do
      "$TSUDO" "test -s \"$spin_file\" && echo SPIN-READY" | grep -q SPIN-READY && break
      sleep 5
    done
    "$TSUDO" "cat \"$spin_file\"" > "$d/spindump.txt"
    if [ -n "$pid" ] && grep -q "\[$pid\]" "$d/spindump.txt"; then spin_ok=ok; else spin_ok=VOID; fi
  fi
  if [ "$QUIT_AFTER" = 1 ] && [ -n "$pid" ] && [ "$pid" != 0 ]; then
    "$TSSH" "kill -TERM $pid 2>/dev/null; for i in 1 2 3 4 5 6 7 8 9 10; do kill -0 $pid 2>/dev/null || break; sleep 0.5; done; kill -0 $pid 2>/dev/null && echo still-running"
  fi
  state > "$d/state-after.txt"
  printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' "$app" "$proc" "${verdict:-VOID}" "$(field t_pid)" "$(field t_first)" \
    "$(field first_layer)" "$(field t_normal)" "$(field t_modal)" "$nlog" "$spin_ok" >> "$summary"
  echo "  $res"
done
"$TSUDO" 'rm -rf /tmp/plp' >/dev/null 2>&1
column -t -s "$(printf '\t')" "$summary"
