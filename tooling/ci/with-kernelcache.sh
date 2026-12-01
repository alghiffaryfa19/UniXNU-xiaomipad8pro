#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Fetch the pinned mac17j Apple KC for COMMAND, with vma2 as well for --both.
# Keep the kernelcache members under KC_DIR (default RUNNER_TEMP or /tmp) and remove
# the downloads and decoded collections when COMMAND exits.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
both=0
if [ "${1:-}" = --both ]; then both=1; shift; fi
[ $# -gt 0 ] || { echo "usage: with-kernelcache.sh [--both] COMMAND [ARGS...]" >&2; exit 2; }
BASE=${KC_DIR:-${RUNNER_TEMP:-/tmp}}
W=$(mktemp -d "$BASE/piano-kc.XXXXXX")
cleanup() {
  rm -rf "$W"
  [ ! -e "$W" ] && echo "with-kernelcache: removed the kernelcache and its download ($W)"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
if [ "$both" = 1 ]; then
  python3 "$D/tooling/repro/k27-inputs.py" fetch-k27 "$W/inputs/kc/kc27.bin"
  export K27_KC=$W/inputs/kc/kc27.bin
fi
python3 "$D/tooling/k273/ipsw-members.py" fetch --out "$W/ipsw" KernelCache
IM4P=$(find "$W/ipsw" -name 'kernelcache.release.mac17j' -type f -print -quit)
[ -n "$IM4P" ] || { echo "with-kernelcache: no kernelcache.release.mac17j fetched" >&2; exit 1; }
mkdir -p "$W/inputs/kc"
python3 "$D/tooling/k273/decompress-kernelcache.py" "$IM4P" "$W/inputs/kc/kc273-mac17j.bin"
rm -rf "$W/ipsw"
export K273_INPUTS=$W/inputs K273_KC=$W/inputs/kc/kc273-mac17j.bin
"$@"
