#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# Host tests of the c17-checks pane check (ISSUES-TRACKER K23): the unified-log verdict that install-combined17.sh c17-checks
# runs over ssh ("System Settings refuses the re-signed pane: mapped file is not [a platform binary]").
# K23 artefact: `log show` logs its OWN invocation ("log run noninteractively, ... args: ... '--predicate' 'eventMessage
# CONTAINS \"mapped file is not\" ...'"), the predicate matches that echo event, so every capture carried the literal text
# "mapped file is not" and the raw `grep -q 'mapped file is not'` verdict FAILED unconditionally — while the pane opens
# (owner-confirmed 2026-12-01; the real capture runs/20261201-222913-c17-checks holds ONLY the echo, no refusal).
# Fix: predicate adds `AND process != "log"` (kills the self-echo) and `--last 20m` becomes `--last boot` (the persisted
# store spans boots; a check at uptime 137 s must not sweep the previous boot's refusals), plus a CHECK verdict when the
# capture has no log-show header (ssh/log failure must not read as PASS). Fixtures below are the real captures.
set -euo pipefail
cd "$(dirname "$0")"
fail() { echo "FAIL: $*"; exit 1; }

# The fixed verdict, exactly what the patched install-combined17.sh c17-checks implements over ssh:
#   log show --last boot --style compact --predicate '<arms> AND process != "log"'
#   grep -q '^Timestamp' capture || CHECK;  grep 'mapped file is not' over non-log(1) lines -> FAIL else PASS
verdict() {
  grep -q '^Timestamp' "$1" || { echo CHECK; return; }
  if grep -v -E '(^|[[:space:]])log\[[0-9]+:[0-9a-f]+\][[:space:]]' "$1" | grep -q 'mapped file is not'; then
    echo FAIL
  else
    echo PASS
  fi
}
old_verdict() { grep -q 'mapped file is not' "$1" && echo FAIL || echo PASS; }   # the pre-K23-fix verdict

fx=$(mktemp -d /tmp/pane-check-host-XXXXXX)
trap 'rm -rf "$fx"' EXIT

# F1 = the real false-FAIL capture (runs/20261201-222913-c17-checks/c17-pane-log.txt): header + log(1)'s own echo, zero refusals.
cat > "$fx/f1" <<'EOF'
Timestamp               Ty Process[PID:TID]
2026-12-01 22:29:20.724 Df log[4272:41ac] [com.apple.log:] log run noninteractively, parent: 4271 (bash), args: 'log' 'show' '--last' '20m' '--style' 'compact' '--predicate' 'eventMessage CONTAINS "mapped file is not" OR eventMessage CONTAINS "PianoTablet.prefPane"'
EOF
# F2 = a true positive: a real refusal (20261130-verify13 settings-gui2/pane-log.txt, legacyLoader-arm64) + the same echo.
cat > "$fx/f2" <<'EOF'
Timestamp               Ty Process[PID:TID]
2026-11-30 04:43:27.393 E  legacyLoader-arm64[11363:8af9] [com.apple.CFBundle:loading] Error loading /Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet (72):  dlopen(/Library/PreferencePanes/PianoTablet.prefPane/Contents/MacOS/PianoTablet, 266): no suitable image found: code signature in <2CA57FBA-BD7E-193C-C73E-3FCCDFBC275A> not valid for use in process: mapping process is a platform binary, but mapped file is not
2026-11-30 10:29:13.876 Df log[4352:2835] [com.apple.log:] log run noninteractively, parent: 4351 (bash), args: 'log' 'show' '--last' '20m' '--style' 'compact' '--predicate' 'eventMessage CONTAINS "mapped file is not" OR eventMessage CONTAINS "PianoTablet.prefPane"'
EOF
# F3 = benign pane mentions only (the pane opens; other processes may still name the path).
cat > "$fx/f3" <<'EOF'
Timestamp               Ty Process[PID:TID]
2026-12-01 22:28:11.500 Df previewdeliveryd[1234:56ab] [com.apple.previewdeliveryd:] queueing pane PianoTablet.prefPane from /Library/PreferencePanes
EOF
# F4 = clean capture; F5 = ssh/log failure (no log-show header).
printf 'Timestamp               Ty Process[PID:TID]\n' > "$fx/f4"
printf 'ssh: Could not resolve hostname tablet: nodename nor servname provided\n' > "$fx/f5"

echo '1. fixtures'
[ "$(verdict "$fx/f1")" = PASS ] || fail 'F1 (the K23 false-FAIL capture: only the log self-echo) must PASS'
[ "$(old_verdict "$fx/f1")" = FAIL ] || fail 'the pre-fix verdict must reproduce K23 on F1'
[ "$(verdict "$fx/f2")" = FAIL ] || fail 'F2 (a real refusal this boot) must FAIL'
[ "$(verdict "$fx/f3")" = PASS ] || fail 'F3 (benign pane mentions) must PASS'
[ "$(verdict "$fx/f4")" = PASS ] || fail 'F4 (clean capture) must PASS'
[ "$(verdict "$fx/f5")" = CHECK ] || fail 'F5 (no log-show header: ssh/log failed) must CHECK, not PASS'
echo '  ok    verdict: self-echo ignored (K23 fixed), real refusal FAILs, benign PASSes, failed capture CHECKs'

echo '2. live store smoke (this host)'
# log(1) over the store of a long-lived host can take minutes: each scan is capped at 300 s. The cap is a background job and a
# watchdog, not timeout(1): macOS 27 ships that, the macOS 26 CI image has neither it nor GNU coreutils, and there the bare
# `timeout 300 log ...` ended this script at exit 127 without a word (CI run 47739358377). log(1)'s own stderr is kept and shown
# when a scan fails.
logshow() {
  local scan rc=0 watchdog
  /usr/bin/log show --last boot --style compact --predicate "$1" > "$fx/s-raw" 2> "$fx/s-err" &
  scan=$!
  # The watchdog stops by itself once the scan is gone (a killed job would make bash print a "Terminated" notice).
  ( for ((t = 0; t < 600; t++)); do sleep 0.5; kill -0 "$scan" 2>/dev/null || exit; done; kill "$scan" 2>/dev/null ) &
  watchdog=$!
  wait "$scan" || rc=$?
  wait "$watchdog" 2>/dev/null || true
  sed -n '1,200p' "$fx/s-raw"
  return "$rc"
}
P_OLD='eventMessage CONTAINS "mapped file is not" OR eventMessage CONTAINS "PianoTablet.prefPane"'
P_FIX="(eventMessage CONTAINS \"mapped file is not\" OR eventMessage CONTAINS \"PianoTablet.prefPane\") AND process != \"log\""
rc=0; logshow "$P_OLD" > "$fx/s-old" || rc=$?
[ "$rc" = 0 ] || { cat "$fx/s-err" >&2; fail "log show --last boot failed (the old predicate): exit $rc"; }
grep -q '^Timestamp' "$fx/s-old" || fail 'the old predicate returned no log-show header'
grep -q -E '(^|[[:space:]])log\[[0-9]+:[0-9a-f]+\][[:space:]].*log run noninteractively' "$fx/s-old" || fail 'the old predicate did not surface log(1) self-echo on this host (artefact not reproduced live)'
rc=0; logshow "$P_FIX" > "$fx/s-fix" || rc=$?
[ "$rc" = 0 ] || { cat "$fx/s-err" >&2; fail "log show --last boot failed (the fixed predicate): exit $rc"; }
grep -q -E '(^|[[:space:]])log\[[0-9]+:[0-9a-f]+\][[:space:]]' "$fx/s-fix" && fail 'the fixed predicate still returned a log(1) line'
verdict "$fx/s-fix" > "$fx/s-verdict"
[ "$(cat "$fx/s-verdict")" = PASS ] || fail "the fixed verdict on this host's own store must PASS (got $(cat "$fx/s-verdict"))"
bt=$(sysctl -n kern.boottime | sed -n 's/.*sec = \([0-9][0-9]*\).*/\1/p')
[ -n "$bt" ] || fail 'no kern.boottime'
d=$(awk 'NR>1 && $1 ~ /^[0-9][0-9][0-9][0-9]-/ {print $1; exit}' "$fx/s-fix")
if [ -n "$d" ]; then
  t=$(awk 'NR>1 && $1 ~ /^[0-9][0-9][0-9][0-9]-/ {print $2; exit}' "$fx/s-fix" | cut -d. -f1)
  ts=$(date -j -f '%Y-%m-%d %H:%M:%S' "$d $t" +%s)
  [ "$ts" -ge "$bt" ] || fail "--last boot returned a pre-boot entry ($d $t)"
fi
echo '  ok    live: old predicate self-echoes (the K23 mechanism), fixed one is echo-free and boot-scoped; verdict PASS'
echo 'run-pane-check-host: ok'
