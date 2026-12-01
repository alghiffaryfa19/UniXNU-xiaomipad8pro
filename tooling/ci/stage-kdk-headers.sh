#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Extract the KDK header subset from a verified Apple disk image.
set -euo pipefail
[ "$#" = 3 ] || { echo 'usage: stage-kdk-headers.sh DMG SHA256 NEW_HEADER_DIR' >&2; exit 2; }
DMG=$1 PIN=$2 DEST=$3
digest=$(shasum -a 256 "$DMG" | cut -d' ' -f1)
[ "$digest" = "$PIN" ] || { echo 'KDK DMG SHA-256 mismatch' >&2; exit 1; }
[ ! -e "$DEST" ] && [ ! -L "$DEST" ] || { echo "$DEST already exists" >&2; exit 1; }
mkdir -p "$(dirname "$DEST")"
W=$(mktemp -d "$(dirname "$DEST")/.kdk.XXXXXX")
attached=0
cleanup() {
  if [ "$attached" = 1 ]; then hdiutil detach -quiet "$W/mnt" || return; fi
  rm -rf "$W"
}
trap cleanup EXIT
trap 'exit 1' INT TERM
mkdir "$W/mnt" "$W/headers"
hdiutil attach -quiet -nobrowse -readonly -mountpoint "$W/mnt" "$DMG"
attached=1
pkgutil --expand-full "$W"/mnt/*.pkg "$W/pkg"
hdiutil detach -quiet "$W/mnt"
attached=0
payload=$(find "$W/pkg" -type d -path '*Payload/Library/Developer/KDKs/*.kdk' -print -quit)
[ -n "$payload" ] || { echo 'no KDK payload in the verified DMG' >&2; exit 1; }
rsync -a --include='*/' --include='*.h' --include='*.modulemap' --include='*.plist' --exclude='*' \
  "$payload/System" "$payload/usr" "$W/headers/"
find "$W/headers" -iname '*Tightbeam*' -prune -exec rm -rf {} +
mv "$W/headers" "$DEST"
