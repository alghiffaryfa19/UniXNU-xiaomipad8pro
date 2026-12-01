#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build PianoRemote.app (tooling/ir/SPEC.md §5): engine C + the vendored irext decoder
# compiled with clang (device mode: no PR_HOST_TX, links IOKit), the SwiftUI app compiled
# with swiftc through the bridging header, the bundle assembled and ad-hoc signed.
# Location-independent: cd to the repo root from this script's own directory.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"   # piano-remote -> native -> tooling -> root
cd "$ROOT" || exit 1

APP="tooling/native/piano-remote"
OUT="out/userland-build/piano-remote/PianoRemote.app"
IR_LIB="${IR_LIB:-out/ir/irlib.bin}"
if [ ! -f "$IR_LIB" ]; then
  if [ -f out/ir/irlib-mini.bin ]; then
    echo "build-piano-remote: data: mini fixture library — run python3 tooling/ir/build-irlib.py --full for real data" >&2
    IR_LIB=out/ir/irlib-mini.bin
  else
    echo "build-piano-remote: no IR data (neither out/ir/irlib.bin nor out/ir/irlib-mini.bin; $IR_LIB absent)" >&2
    exit 1
  fi
fi

BUILD="${TMPDIR:-/tmp}/piano-remote-build.$$"
mkdir -p "$BUILD"
trap 'rm -rf "$BUILD"' EXIT

CFLAGS=(-arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra)
# -I package so pr_tx.c's device branch can resolve "PianoIR/PianoIrMsg.h"
INC=(-I "$APP/engine" -I third_party/irext/src/include -I package -I package/PianoIR)

# --- engine + vendored decoder (device mode: pr_tx.c WITHOUT PR_HOST_TX) ---------------
srcs=("$APP/engine/pr_irlib.c" "$APP/engine/pr_encode.c" "$APP/engine/pr_irx.c" "$APP/engine/pr_tx.c")
for s in third_party/irext/src/*.c; do srcs+=("$s"); done
objs=()
for s in "${srcs[@]}"; do
  o="$BUILD/$(basename "$s").o"
  xcrun clang "${CFLAGS[@]}" "${INC[@]}" -c "$s" -o "$o" \
    || { echo "build-piano-remote: clang failed on $s" >&2; exit 1; }
  objs+=("$o")
done

# --- Swift app linked against the engine objects ----------------------------------------
mkdir -p "$OUT/Contents/MacOS" "$OUT/Contents/Resources"
xcrun swiftc -O -swift-version 5 -target arm64-apple-macosx14.0 \
  -import-objc-header "$APP/app/Bridge.h" \
  "$APP"/app/*.swift "${objs[@]}" \
  -o "$OUT/Contents/MacOS/PianoRemote" \
  -framework SwiftUI -framework IOKit -framework CoreFoundation -framework AppKit \
  || { echo "build-piano-remote: swiftc failed" >&2; exit 1; }

# --- bundle assembly --------------------------------------------------------------------
cp "$APP/app/Info.plist" "$OUT/Contents/Info.plist"
cp "$IR_LIB" "$OUT/Contents/Resources/irlib.bin"
cat tooling/ir/licences/irext-LICENSE.txt tooling/ir/licences/flipper-IRDB-LICENSE \
    tooling/ir/licences/ATTRIBUTION.md > "$OUT/Contents/Resources/LICENCES.txt"

codesign --force --sign - "$OUT" \
  || { echo "build-piano-remote: codesign failed" >&2; exit 1; }
codesign -dvvv "$OUT/Contents/MacOS/PianoRemote" 2>&1 | grep CDHash \
  || { echo "build-piano-remote: no CDHash on the executable" >&2; exit 1; }
echo "build-piano-remote: built $OUT"
ls -lh "$OUT/Contents/MacOS/PianoRemote" "$OUT/Contents/Resources/irlib.bin" "$OUT/Contents/Resources/LICENCES.txt"
