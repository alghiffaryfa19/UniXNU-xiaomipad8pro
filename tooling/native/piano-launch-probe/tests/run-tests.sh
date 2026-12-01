#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host tests of piano-launch-probe: launchwatch's verdict machine on replayed 12-01 evidence (built for the host with the same
# build.sh the tablet binary uses), and loggaps.py. Usage: tests/run-tests.sh
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
tool=$(dirname "$here")
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
bash "$tool/build.sh" "$out/launchwatch"
fail=0
check() { # check FIXTURE EXPECTED_EXIT KEY=VALUE...
  local fx=$1 want=$2 rc=0 res kv
  shift 2
  "$out/launchwatch" -r "$here/fixtures/$fx" > "$out/res.txt" || rc=$?
  res=$(grep '^RESULT' "$out/res.txt" || true)
  if [ "$rc" != "$want" ]; then echo "FAIL $fx: exit $rc, want $want ($res)"; fail=1; return; fi
  for kv in "$@"; do
    if ! printf '%s\n' "$res" | tr '\t' '\n' | grep -qx "$kv"; then echo "FAIL $fx: no $kv in: $res"; fail=1; return; fi
  done
  echo "PASS $fx ($(printf '%s' "$res" | tr '\t' '\n' | grep -E '^(verdict|first_layer|t_first|t_normal)=' | tr '\n' ' '))"
}
check facetime-1201-24059.replay 1 verdict=modal-only first_layer=8 first_size=640x617 t_normal=-1.000
check notes-1201-19096-diag.replay 2 verdict=windowless pid=19096 t_first=-1.000
check notes-1201-19096-cmdn.replay 0 verdict=ok first_layer=0 t_normal=46.100 windows=1
check weather-1201-20771.replay 0 verdict=ok t_normal=1.904
check telegram-1201-36006.replay 3 verdict=exited gone=1.900
check voicememos-1201-noproc.replay 4 verdict=no-process pid=0
check floating-first.replay 0 verdict=ok first_layer=3 t_first=0.900 windows=1
check modal-then-normal.replay 0 verdict=ok first_layer=8 t_modal=1.200 t_normal=3.400 windows=2
check other-pid.replay 2 verdict=windowless windows=0
# usage errors
rc=0; "$out/launchwatch" > /dev/null 2>&1 || rc=$?
[ "$rc" = 64 ] && echo "PASS usage (64)" || { echo "FAIL usage: exit $rc"; fail=1; }
rc=0; "$out/launchwatch" -r /dev/null > /dev/null || rc=$?
[ "$rc" = 4 ] && echo "PASS empty replay = no-process (4), the run-launch-probe preflight" || { echo "FAIL empty replay: $rc"; fail=1; }
printf '0.1 pid 5\nbogus\n' > "$out/bad.replay"
rc=0; "$out/launchwatch" -r "$out/bad.replay" > /dev/null 2>&1 || rc=$?
[ "$rc" = 65 ] && echo "PASS bad replay line (65)" || { echo "FAIL bad replay: $rc"; fail=1; }
PYTHONDONTWRITEBYTECODE=1 python3 -I "$here/test_loggaps.py" || fail=1
bash -n "$tool/run-launch-probe.sh" && echo "PASS run-launch-probe.sh syntax" || fail=1
[ "$fail" = 0 ] && echo "ALL PASS" || { echo "SOME FAILED"; exit 1; }
