#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build piano-cam-neg (thin arm64, ad hoc) into OUT (default: out/piano-cam-neg in the checkout):
#   piano-cam-neg      no entitlements: runs as ordinary code; needs a standing Camera grant for its responsible identity
#   piano-cam-neg-tcc  com.apple.private.tcc.allow [kTCCServiceCamera] (+ no-container, as piano-bt-probe): restricted, so it
#                      runs only with its CDHash in the boot trust cache; then no TCC grant or prompt is involved
# Prints sha256 and CDHash of each, then runs the host self-test.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${1:-$HERE/../../../out/piano-cam-neg}
mkdir -p "$OUT"
export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
work=$(mktemp -d "${TMPDIR:-/tmp}/piano-cam-neg.XXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -fobjc-arc -fblocks \
  -Wall -Wextra -Werror -Wno-unused-parameter -fstack-protector-strong \
  -Wl,-sectcreate,__TEXT,__info_plist,"$HERE/Info.plist" \
  "$HERE/piano-cam-neg.m" -o "$work/piano-cam-neg" \
  -framework Foundation -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework CoreMediaIO
plutil -convert xml1 -o "$work/tcc.plist" - <<'PLIST'
{"com.apple.private.security.no-container": true, "com.apple.private.tcc.allow": ["kTCCServiceCamera"]}
PLIST
cp "$work/piano-cam-neg" "$OUT/piano-cam-neg"
cp "$work/piano-cam-neg" "$OUT/piano-cam-neg-tcc"
codesign --force --sign - --pagesize 4096 --identifier com.unixnu.piano.cam-neg "$OUT/piano-cam-neg"
codesign --force --sign - --pagesize 4096 --identifier com.unixnu.piano.cam-neg --entitlements "$work/tcc.plist" "$OUT/piano-cam-neg-tcc"
for f in piano-cam-neg piano-cam-neg-tcc; do
  codesign --verify --strict "$OUT/$f"
  cd=$(codesign --display --verbose=4 "$OUT/$f" 2>&1 | sed -n 's/^CDHash=//p')
  echo "$f sha256=$(shasum -a 256 "$OUT/$f" | cut -d' ' -f1) cdhash=$cd arch=$(lipo -archs "$OUT/$f")"
done
"$OUT/piano-cam-neg" --selftest
