#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Engine host tests (tooling/ir/SPEC.md §6): builds the engine + the vendored irext
# decoder + the host test binary, ensures the mini irlib, then runs from the worktree
# root (the test opens out/ir/irlib-mini.bin by a root-relative path).
# Prints "engine-host: N/N passed"; exit 0 only when every check passes.
set -u

ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"   # tests -> piano-remote -> native -> tooling -> root
cd "$ROOT" || exit 1
BUILD="${TMPDIR:-/tmp}/piano-remote-engine-host.$$"
mkdir -p "$BUILD" || exit 1
trap 'rm -rf "$BUILD"' EXIT

CC="${CC:-cc}"
CFLAGS=(-O1 -Wall -Wextra -DPR_HOST_TX)          # no -Werror: vendored files compile as-is
INC=(-I third_party/irext/src/include -I tooling/native/piano-remote/engine -I package/PianoIR)

run_with_timeout() {                             # $1 = seconds, rest = command
  local secs="$1"; shift
  if command -v timeout  >/dev/null 2>&1; then timeout  "$secs" "$@"; return $?; fi
  if command -v gtimeout >/dev/null 2>&1; then gtimeout "$secs" "$@"; return $?; fi
  "$@" & local pid=$!
  ( sleep "$secs"; kill -TERM "$pid" 2>/dev/null ) & local watcher=$!
  wait "$pid"; local rc=$?
  kill "$watcher" 2>/dev/null; wait "$watcher" 2>/dev/null
  return $rc
}

# --- mini irlib (converter is work package A's tooling/ir/build-irlib.py) -----------
if [ ! -f out/ir/irlib-mini.bin ] || \
   [ -n "$(find tooling/ir/tests/fixtures -type f -newer out/ir/irlib-mini.bin 2>/dev/null | head -1)" ]; then
  if [ ! -f tooling/ir/build-irlib.py ]; then
    echo "run-engine-host: waiting for the converter (up to 40 min)..." >&2
    deadline=$(( $(date +%s) + 2400 ))
    while [ ! -f tooling/ir/build-irlib.py ] && [ "$(date +%s)" -lt "$deadline" ]; do sleep 10; done
  fi
  if [ -f tooling/ir/build-irlib.py ]; then
    python3 tooling/ir/build-irlib.py --mini || { echo "run-engine-host: mini build failed" >&2; exit 1; }
  else
    # throwaway fallback (not committed): SPEC §1 mini built straight from the fixtures
    if [ -f /tmp/mini_irlib_build.py ]; then
      echo "run-engine-host: converter absent; using the /tmp throwaway mini builder" >&2
      python3 /tmp/mini_irlib_build.py "$ROOT" || { echo "run-engine-host: mini build failed" >&2; exit 1; }
    else
      echo "run-engine-host: no converter and no mini irlib" >&2
      exit 1
    fi
  fi
fi

# --- compile (per file: the vendored decoder is compiled exactly as vendored) -------
srcs=(
  third_party/irext/src/ir_ac_apply.c
  third_party/irext/src/ir_ac_binary_parse.c
  third_party/irext/src/ir_ac_build_frame.c
  third_party/irext/src/ir_ac_control.c
  third_party/irext/src/ir_ac_parse_forbidden_info.c
  third_party/irext/src/ir_ac_parse_frame_info.c
  third_party/irext/src/ir_ac_parse_parameter.c
  third_party/irext/src/ir_decode.c
  third_party/irext/src/ir_tv_control.c
  third_party/irext/src/ir_utils.c
  tooling/native/piano-remote/engine/pr_irlib.c
  tooling/native/piano-remote/engine/pr_encode.c
  tooling/native/piano-remote/engine/pr_irx.c
  tooling/native/piano-remote/engine/pr_tx.c
  tooling/native/piano-remote/tests/engine_host.c
)
objs=()
for s in "${srcs[@]}"; do
  o="$BUILD/$(basename "$s").o"
  "$CC" "${CFLAGS[@]}" "${INC[@]}" -c "$s" -o "$o" || { echo "run-engine-host: compile $s failed" >&2; exit 1; }
  objs+=("$o")
done
"$CC" -o "$BUILD/engine_host" "${objs[@]}" -lpthread \
  || { echo "run-engine-host: link failed" >&2; exit 1; }

# --- run from the worktree root ------------------------------------------------------
run_with_timeout 300 "$BUILD/engine_host" \
  tooling/ir/tests/fixtures tooling/native/piano-remote/tests/golden
rc=$?
[ "$rc" = 124 ] && echo "run-engine-host: TIMEOUT" >&2
exit "$rc"
