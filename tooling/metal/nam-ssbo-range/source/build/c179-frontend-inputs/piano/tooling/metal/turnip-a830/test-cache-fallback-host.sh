#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host check of plugin 0012 (tooling/metal/turnip-a830/plugin/0012-plugin-open-without-disk-cache.patch), on the build Mac over the
# hostsim, through the plugin's own deviceForPort (cache_fallback_host.mm):
#   tooling/metal/turnip-a830/test-cache-fallback-host.sh BUNDLE SHIM [BASELINE_BUNDLE]
# BUNDLE: the NativeAdrenoMetal.bundle with 0012 (tooling/metal/build-turnip-a830.sh); SHIM: the hostsim's macOS IOKit shim
# (check-turnip-a830-host.py's out/turnip-a830/hostsim/macos/libhostiokit.dylib); BASELINE_BUNDLE: optional, a plugin without 0012
# (the installed 0011 build ee106443) for the known-negative.
#   sandboxed:  sandbox-exec denies every file write in the user cache directory, the user temp directory and /private/var/tmp
#               (all five of the plugin's candidates, as Chrome's gpu.sb does for the GPU helper): the plugin says
#               "no writable cache directory: opening without the m2v disk cache", gets its device, makes the pipeline twice, the
#               dispatch completes, and nothing is written in its first candidate;
#   writable:   no sandbox: the plugin opens in its first candidate (<user cache>com.apple.metal/cache_fallback_host/m2v) without the
#               fallback line, and the runtime writes its entries there (the disk cache of every process that may write: unchanged);
#   baseline:   (with BASELINE_BUNDLE) the same sandbox on the plugin without 0012: "no device: " and no device (the gate 14.7 found).
#   halfmodes:  (A5, iconservicesagent) m2v writable 0755 with m2v/v1 read-only 0555, no profile: a shallow probe (m2v/.probe-<pid>)
#               would be accepted here -- a shell touch proves it -- while the plugin must refuse the candidate at the depth the
#               runtime writes, fall through to the next candidate, and leave the read-only directory as it found it;
#   halfdeny:   the same refusal from a profile (deny file-write* at m2v/v1 only) with nothing pre-made: the plugin makes m2v,
#               is refused at v1, removes the empty m2v it made, and opens on the next candidate.
# Exit 0 when all hold. Output: OUT (default /tmp/cache-fallback-host-$$).
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}; BASELINE=${3:-}
OUT=${OUT:-/tmp/cache-fallback-host-$$}; mkdir -p "$OUT"
SB=$OUT/deny-cache.sb
S=$D/tooling/metal/turnip-a830
xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -O1 -std=c++17 -x objective-c++ "$S/cache_fallback_host.mm" \
  -o "$OUT/cache_fallback_host" -framework Foundation -framework Metal
real() { python3 -c 'import os,sys; print(os.path.realpath(sys.argv[1]))' "$1"; }
CACHE=$(real "${C179_HOSTSIM_CACHE:?isolated cache path}"); TEMP=$(real "${C179_HOSTSIM_TEMP:?isolated temp path}")
FIRST=$CACHE/com.apple.metal/cache_fallback_host/m2v
printf '(version 1)\n(allow default)\n(deny file-write* (subpath "%s") (subpath "%s") (subpath "/private/var/tmp"))\n' \
  "$CACHE" "$TEMP" > "$SB"
run() {   # run LABEL SANDBOXED(0|1) BUNDLE ARGS...: the plugin's device path over the hostsim, stdout OUT/LABEL.txt, stderr OUT/LABEL.err
  local label=$1 boxed=$2 bundle=$3 status=0; shift 3
  # The environment is set by env(1) inside the sandbox: dyld drops DYLD_INSERT_LIBRARIES at sandbox-exec (a platform binary), and
  # without the shim the host's own AGXAccelerator answers (0xe00002c7).
  local cmd=(/usr/bin/env -u METAL2VULKAN_SHADER_CACHE_OPTIONAL DYLD_INSERT_LIBRARIES=$SHIM HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096
             HOSTSIM_VA=16 MESA_LOG= "$OUT/cache_fallback_host" "$bundle/Contents/MacOS/NativeAdrenoMetal" "$@")
  if [ "$boxed" = 1 ]; then cmd=(sandbox-exec -f "$SB" "${cmd[@]}"); fi
  "${cmd[@]}" > "$OUT/$label.txt" 2> "$OUT/$label.err" || status=$?
  echo "$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
}
fail=0
want() {   # want FILE TEXT: TEXT is in FILE
  if grep -qF -- "$2" "$1"; then echo "PASS $(basename "$1"): $2"; else echo "FAIL $(basename "$1"): no '$2'"; fail=1; fi
}
wantnot() {
  if grep -qF -- "$2" "$1"; then echo "FAIL $(basename "$1"): has '$2'"; fail=1; else echo "PASS $(basename "$1"): no '$2'"; fi
}
LINE='NativeAdrenoMetal: cache_fallback_host: no writable cache directory: opening without the m2v disk cache'
rm -rf "$CACHE/com.apple.metal/cache_fallback_host"
run sandboxed 1 "$BUNDLE"
want "$OUT/sandboxed.txt" 'RESULT PASS'
want "$OUT/sandboxed.txt" 'device: Adreno'
want "$OUT/sandboxed.err" "$LINE"
want "$OUT/sandboxed.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantnot "$OUT/sandboxed.err" 'without a disk cache refused'
if [ -e "$CACHE/com.apple.metal/cache_fallback_host" ]; then echo "FAIL sandboxed: wrote $CACHE/com.apple.metal/cache_fallback_host"; fail=1
else echo "PASS sandboxed: nothing written in the first candidate"; fi
run writable 0 "$BUNDLE"
want "$OUT/writable.txt" 'RESULT PASS'
want "$OUT/writable.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantnot "$OUT/writable.err" 'no writable cache directory'
entries=0
if [ -d "$FIRST/v1" ]; then entries=$(find "$FIRST/v1" -type f | wc -l | tr -d ' '); fi
if [ "${entries:-0}" -gt 0 ]; then echo "PASS writable: $entries entries in $FIRST/v1 (the disk cache)"; else echo "FAIL writable: no entries in $FIRST/v1"; fail=1; fi
if [ -n "$BASELINE" ]; then
  rm -rf "$CACHE/com.apple.metal/cache_fallback_host"
  run baseline 1 "$BASELINE" --expect-no-device
  want "$OUT/baseline.txt" 'no device'
  want "$OUT/baseline.txt" 'RESULT PASS'
  want "$OUT/baseline.err" 'NativeAdrenoMetal: cache_fallback_host: no device: '
  wantnot "$OUT/baseline.err" 'no writable cache directory'
fi
rm -rf "$CACHE/m2v" "$CACHE/com.apple.metal/cache_fallback_host"; mkdir -p "$FIRST/v1"
chmod 0755 "$FIRST"; chmod 0555 "$FIRST/v1"   # $FIRST is the first candidate's m2v: v1 (the runtime's depth) read-only
if (umask 077; touch "$FIRST/.probe-shallow") 2>/dev/null; then
  rm -f "$FIRST/.probe-shallow"
  echo "PASS halfmodes: the shallow m2v/.probe would be accepted here (the old false-accept, A5)"
else echo "FAIL halfmodes: m2v 0755 refused a shallow probe file"; fail=1; fi
run halfmodes 0 "$BUNDLE"
want "$OUT/halfmodes.txt" 'RESULT PASS'
want "$OUT/halfmodes.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantnot "$OUT/halfmodes.err" ' refused: '   # the rejected candidate never reaches the runtime's open (the shallow probe handed it over)
hentries=0
if [ -d "$CACHE/m2v/v1" ]; then hentries=$(find "$CACHE/m2v/v1" -type f | wc -l | tr -d ' '); fi
if [ "${hentries:-0}" -gt 0 ]; then echo "PASS halfmodes: fell through to $CACHE/m2v ($hentries entries)"
else echo "FAIL halfmodes: no entries in $CACHE/m2v/v1 (no fall-through)"; fail=1; fi
if find "$FIRST/v1" -type f 2>/dev/null | grep -q .; then echo "FAIL halfmodes: entries in the read-only v1"; fail=1
else echo "PASS halfmodes: nothing written in the read-only v1"; fi
if [ "$(find "$FIRST" "$CACHE/m2v" -name '.probe-*' 2>/dev/null | wc -l | tr -d ' ')" = 0 ]
then echo "PASS halfmodes: no probe files left behind"
else echo "FAIL halfmodes: probe files left behind"; fail=1; fi
chmod -R u+w "$FIRST" 2>/dev/null; rm -rf "$FIRST" "$CACHE/m2v"
# halfdeny: the refusal from a profile with nothing pre-made -- the plugin's own fresh m2v must be removed after the
# rejected attempt, then the device opens on the next candidate (iconservicesagent's expected shape, one level allowed).
rm -rf "$CACHE/m2v" "$CACHE/com.apple.metal/cache_fallback_host"
printf '(version 1)\n(allow default)\n(deny file-write* (subpath "%s/v1"))\n' "$FIRST" > "$OUT/deny-v1.sb"
SB=$OUT/deny-v1.sb
run halfdeny 1 "$BUNDLE"
SB=$OUT/deny-cache.sb
want "$OUT/halfdeny.txt" 'RESULT PASS'
want "$OUT/halfdeny.err" 'NativeAdrenoMetal: cache_fallback_host: device Adreno'
wantnot "$OUT/halfdeny.err" ' refused: '
if [ -e "$FIRST/m2v" ]; then echo "FAIL halfdeny: the rejected attempt left $FIRST/m2v behind"; fail=1
else echo "PASS halfdeny: the rejected attempt left no stale empty dir"; fi
dentries=0
if [ -d "$CACHE/m2v/v1" ]; then dentries=$(find "$CACHE/m2v/v1" -type f | wc -l | tr -d ' '); fi
if [ "${dentries:-0}" -gt 0 ]; then echo "PASS halfdeny: fell through to $CACHE/m2v ($dentries entries)"
else echo "FAIL halfdeny: no entries in $CACHE/m2v/v1 (no fall-through)"; fail=1; fi
rm -rf "$CACHE/m2v" "$CACHE/com.apple.metal/cache_fallback_host"
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || echo "RESULT FAIL"
exit $fail
