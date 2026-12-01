#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# App host tests (tooling/ir/SPEC.md §6): builds PianoRemote.app against the mini fixture
# irlib, then asserts the bundle layout, a thin arm64 Mach-O exe, the ad-hoc signature,
# the IOKit/SwiftUI links, the licence texts, Info.plist, and a headless self-test run of
# the exe (PianoRemoteSelfTest=1 — the GUI stays unlaunched).
# Prints "app-host: N/N passed"; exit 0 only when every check passes.
set -u

ROOT="$(cd "$(dirname "$0")/../../../.." && pwd)"   # tests -> piano-remote -> native -> tooling -> root
cd "$ROOT" || exit 1
OUT="out/userland-build/piano-remote/PianoRemote.app"
EXE="$OUT/Contents/MacOS/PianoRemote"
LICES="$OUT/Contents/Resources/LICENCES.txt"

pass=0; total=0
check() {   # $1 = label, $2 = shell predicate
  total=$((total + 1))
  if bash -c "$2" >/dev/null 2>&1; then
    pass=$((pass + 1)); echo "app-host: ok   $1"
  else
    echo "app-host: FAIL $1"
  fi
}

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

# --- build with the mini fixture library (idempotency: build twice) --------------------
echo "app-host: building with IR_LIB=out/ir/irlib-mini.bin (first pass)"
run_with_timeout 300 env IR_LIB=out/ir/irlib-mini.bin bash tooling/native/piano-remote/build-piano-remote.sh \
  || { echo "app-host: build failed" >&2; exit 1; }
echo "app-host: building with IR_LIB=out/ir/irlib-mini.bin (second pass, idempotency)"
run_with_timeout 300 env IR_LIB=out/ir/irlib-mini.bin bash tooling/native/piano-remote/build-piano-remote.sh \
  || { echo "app-host: rebuild (idempotency) failed" >&2; exit 1; }

# --- bundle layout ----------------------------------------------------------------------
check "Contents/Info.plist"                 "[ -f '$OUT/Contents/Info.plist' ]"
check "Contents/MacOS/PianoRemote"          "[ -f '$EXE' ]"
check "Contents/Resources/irlib.bin"        "[ -f '$OUT/Contents/Resources/irlib.bin' ]"
check "Contents/Resources/LICENCES.txt"     "[ -f '$LICES' ]"

# --- the exe is a thin arm64 Mach-O -----------------------------------------------------
check "Mach-O executable"                   "file '$EXE' | grep -q 'Mach-O.*executable'"
check "thin arm64 (no fat, no x86_64)"      "[ \"\$(lipo -archs '$EXE')\" = 'arm64' ]"

# --- ad-hoc signature -------------------------------------------------------------------
check "codesign --verify --deep"            "codesign --verify --deep '$OUT'"

# --- links -------------------------------------------------------------------------------
check "otool -L shows IOKit"                "otool -L '$EXE' | grep -q IOKit"
check "otool -L shows SwiftUI"              "otool -L '$EXE' | grep -q SwiftUI"

# --- licence texts -----------------------------------------------------------------------
check "LICENCES.txt contains MIT"           "grep -q MIT '$LICES'"
check "LICENCES.txt contains CC0"           "grep -q CC0 '$LICES'"

# --- Info.plist --------------------------------------------------------------------------
check "CFBundleExecutable=PianoRemote"      "/usr/libexec/PlistBuddy -c 'Print :CFBundleExecutable' '$OUT/Contents/Info.plist' | grep -qx PianoRemote"

# --- headless self-test run --------------------------------------------------------------
total=$((total + 1))
st_out="$(run_with_timeout 60 env PianoRemoteSelfTest=1 "$EXE" 2>&1)"
st_rc=$?
if [ "$st_rc" -eq 0 ] \
   && printf '%s' "$st_out" | grep -q 'selftest: categories=' \
   && printf '%s' "$st_out" | grep -q 'selftest: driver_ready='; then
  pass=$((pass + 1))
  echo "app-host: ok   self-test (exit $st_rc)"
  printf '%s\n' "$st_out" | sed 's/^/app-host:   | /'
else
  echo "app-host: FAIL self-test (rc=$st_rc)"
  printf '%s\n' "$st_out" | sed 's/^/app-host:   | /'
fi

echo "app-host: $pass/$total passed"
[ "$pass" -eq "$total" ] || exit 1
exit 0
