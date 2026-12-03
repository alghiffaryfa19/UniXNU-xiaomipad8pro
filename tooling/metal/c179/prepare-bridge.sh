#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Reconstruct the release inputs using only the pinned Git objects and preserved patches.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../../.." && pwd)
if [ "$#" != 3 ]; then
    echo "usage: $0 RELEASE METAL2VULKAN-GIT-REPO NEW-DIRECTORY" >&2
    exit 2
fi
release=$1
upstream=$2
out=$3
inputs=$here/bridge-inputs
manifest=$inputs/$release.json
case $release in
    c178|c179) test -f "$manifest" ;;
    *) echo "unknown release: $release" >&2; exit 2 ;;
esac
mkdir "$out"
out=$(cd "$out" && pwd)
work=$out/work
translator=$work/translator
mkdir -p "$translator" "$work/frontend" "$work/piano"
cp -R "$inputs" "$out/bridge-inputs"
cp -R "$here/adapter" "$work/adapter"
cp -R "$here/adapter/." "$work/frontend"
# The archived upstream notes participate in both tree digests.
cp "$inputs/upstream-adapter-notes.md" "$work/adapter/AGENTS.md"
cp "$inputs/upstream-adapter-notes.md" "$work/frontend/AGENTS.md"
git -C "$upstream" archive 624bab3918de5b978e1101517abca2b4fa426565 | tar -xf - -C "$translator"
git -C "$repo" archive 5673e143 tooling/metal/turnip-a830 package/NativeSoftMetal/frameworks | tar -xf - -C "$work/piano"
git -C "$translator" init -q
# The recovered delta includes the effective app series and remaining local source edits.
for patch in "$inputs"/patches/bridge-*.patch "$inputs"/patches/fork-*.patch \
             "$inputs"/recover-c178.patch "$inputs"/patches/macos-0001-ycbcr-planes-only.patch; do
    git -C "$translator" apply --whitespace=nowarn "$patch"
done
if [ "$release" = c179 ]; then
    git -C "$translator" apply --whitespace=nowarn "$inputs/patches/macos-0003-gmark-deferred.patch"
fi
git -C "$work/frontend" init -q
git -C "$work/frontend" apply -p3 --whitespace=nowarn -R "$inputs/nmb-render-memory-barrier-recovery.patch"
python3 -B "$repo/tooling/metal/build-metal-bridge.py" "$out/bridge-inputs/$release.json" --check-inputs
