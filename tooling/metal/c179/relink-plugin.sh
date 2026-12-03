#!/bin/bash
# Relink NativeAdrenoMetal (frontend 0001..0022) over a new bridge archive:
# an exact replication of build-turnip-a830.sh step 5 (wt-combined175 @ 5673e143),
# with the link going straight to the FINAL output name so the linker-signed
# identifier is clean (the script's $EXE.new staging leaks into the identifier).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
[ "$#" = 2 ] || { echo "usage: $0 PREPARED-DIR BRIDGE-ARCHIVE" >&2; exit 2; }
S=$(cd "$1" && pwd)
BRIDGE=$2
D=$S/work/piano
P=$D/tooling/metal/turnip-a830
U=$S/work/frontend
O=$S/build
EXE=$S/NativeAdrenoMetal

sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
apply_patch_file() {
  local input=$1; shift
  LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null "$@" < "$input" || {
    echo "patch did not apply: $(basename "$input")" >&2
    return 1
  }
}

FRONTEND_ID=$(python3 -B "$REPO/tooling/kernel/build-kernel.py" --hash-tree "$U")
FRONTEND_PIN=8a4ba45165a4899dac857d22336ce85cd42717145867116792fb7b4dcf08c718
[ "$FRONTEND_ID" = "$FRONTEND_PIN" ] || { echo "FRONTEND_DIR digest mismatch" >&2; exit 1; }
BRIDGE_ID=$(sha "$BRIDGE")
echo "bridge $BRIDGE_ID"

export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
SDK=$(xcrun --sdk macosx --show-sdk-path)
mkdir -p "$O/plugin"

CXX=(xcrun clang++ -target arm64e-apple-macos14.0 -isysroot "$SDK" -fobjc-arc -O2 -std=c++17 -Wno-deprecated-declarations -c
     -x objective-c++ -I "$U" -I "$P/frontend" "-ffile-prefix-map=$O/plugin=." "-ffile-prefix-map=$P=." "-ffile-prefix-map=$U=.")
CXX+=(-fno-objc-msgsend-selector-stubs)

# plugin.o: repo-owned plugin source + plugin/*.patch in order
PLUGIN_SRC=$P/plugin/NativeAdrenoMetalPlugin.mm
PLUGIN_PATCHES=()
for p in "$P"/plugin/*.patch; do [ -f "$p" ] && PLUGIN_PATCHES+=("$p"); done
if [ ${#PLUGIN_PATCHES[@]} -gt 0 ]; then
  cp "$PLUGIN_SRC" "$O/plugin/plugin.mm.new"
  for p in "${PLUGIN_PATCHES[@]}"; do apply_patch_file "$p" "$O/plugin/plugin.mm.new"; done
  cmp -s "$O/plugin/plugin.mm.new" "$O/plugin/plugin.mm" || cp "$O/plugin/plugin.mm.new" "$O/plugin/plugin.mm"
  rm -f "$O/plugin/plugin.mm.new"
  PLUGIN_SRC=$O/plugin/plugin.mm
fi
"${CXX[@]}" "$PLUGIN_SRC" -o "$O/plugin/plugin.o"
echo "plugin: $P/plugin/NativeAdrenoMetalPlugin.mm + ${#PLUGIN_PATCHES[@]} patch(es)"

# frontend.o: piano-frontend-patch.py + frontend/*.patch (0001..0022) in order
python3 "$P/frontend/piano-frontend-patch.py" "$U/NativeBridgeMetalFrontend.mm" "$O/plugin/frontend.mm.new" 2> "$O/plugin/frontend-patch.log"
FRONTEND_PATCHES=()
for p in "$P"/frontend/*.patch; do [ -f "$p" ] && FRONTEND_PATCHES+=("$p"); done
for p in "${FRONTEND_PATCHES[@]}"; do apply_patch_file "$p" "$O/plugin/frontend.mm.new"; done
cmp -s "$O/plugin/frontend.mm.new" "$O/plugin/frontend.mm" || cp "$O/plugin/frontend.mm.new" "$O/plugin/frontend.mm"
rm -f "$O/plugin/frontend.mm.new"
echo "frontend: $U/NativeBridgeMetalFrontend.mm + piano patch + ${#FRONTEND_PATCHES[@]} patch(es)"
"${CXX[@]}" "$O/plugin/frontend.mm" -o "$O/plugin/frontend.o"

# reporter.o: the abort reporter, always linked when present
if [ -f "$P/abort_reporter.mm" ]; then
  "${CXX[@]}" "$P/abort_reporter.mm" -o "$O/plugin/reporter.o"
  EXTRA_OBJECTS=("$O/plugin/reporter.o")
else
  EXTRA_OBJECTS=()
fi

# The link, over the new archive, to the FINAL output name (linker-signed identifier clean).
[ ! -e "$EXE" ] || { echo "output already exists: $EXE" >&2; exit 1; }
if ! xcrun ld -arch arm64e -platform_version macos 14.0 27.2 -syslibroot "$SDK" -F "$D/package/NativeSoftMetal/frameworks" \
  -bundle -dead_strip -S -o "$EXE" "$O/plugin/plugin.o" "$O/plugin/frontend.o" ${EXTRA_OBJECTS[@]+"${EXTRA_OBJECTS[@]}"} "$BRIDGE" \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -framework IOGPU \
  -lobjc -lc++ -lSystem -liconv > "$O/plugin/link.log" 2>&1; then
  cat "$O/plugin/link.log" >&2
  exit 1
fi
grep -v "was built for newer" "$O/plugin/link.log" || true
echo "$BRIDGE_ID" > "$O/plugin/bridge.src"
echo "linked $EXE"
