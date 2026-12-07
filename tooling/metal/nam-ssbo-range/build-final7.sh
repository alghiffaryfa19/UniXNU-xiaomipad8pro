#!/bin/bash
set -euo pipefail

scope=$(cd "$(dirname "$0")" && pwd)
export PATH="$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export LLVM_AS=/opt/homebrew/opt/llvm/bin/llvm-as CARGO_NET_OFFLINE=true CARGO_INCREMENTAL=0
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
label=${1:-final7}
[[ "$label" =~ ^[a-zA-Z0-9_-]+$ ]]
export TMPDIR="$scope/temp"
mkdir -p "$TMPDIR" "$scope/build/$label"
archive="$scope/build/$label/libnative_metal_bridge.a"
translator="$scope/source/work/translator"
options_patch="$scope/source/bridge-inputs/patches/runtime-gl-shareable.patch"
if /usr/bin/patch -C -f -s -F 0 -p1 -d "$translator" < "$options_patch" >/dev/null 2>&1; then
    /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$translator" < "$options_patch"
fi
python3 -B "$scope/source/tooling/metal/build-metal-bridge.py" \
    "$scope/source/bridge-inputs/bridge-manifest.json" "$archive"
BRIDGE="$archive" EXE="$scope/build/$label/NativeAdrenoMetal" bash "$scope/source/relink-plugin.sh"
