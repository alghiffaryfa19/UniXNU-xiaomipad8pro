#!/bin/bash
# build.sh [OUTDIR]: builds PianoGpuBench.app (arm64, macOS 15+, ARC, ad hoc signed) into OUTDIR (default: ./out beside this script),
# then OUTDIR/SHA256SUMS (every file of the bundle) and OUTDIR/piano-gpubench.tgz (the bundle + SHA256SUMS, the tablet payload).
# Shaders: Contents/Resources/PianoGpuBench.metal always (runtime newLibraryWithSource:); Contents/Resources/default.metallib too when
# this host's `xcrun metal` works (the app prefers it unless --runtime-shaders). The build log says which.
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
out=${1:-$here/out}
mkdir -p "$out"; out=$(cd "$out" && pwd)
app=$out/PianoGpuBench.app
rm -rf "$app" "$out/SHA256SUMS" "$out/piano-gpubench.tgz"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources"
sdk=$(xcrun --sdk macosx --show-sdk-path)
xcrun clang -x objective-c -fobjc-arc -O2 -g0 -arch arm64 -mmacosx-version-min=15.0 -isysroot "$sdk" -Wall -Wextra -Wno-unused-parameter \
  -framework AppKit -framework Metal -framework QuartzCore -framework CoreVideo -framework CoreGraphics \
  -o "$app/Contents/MacOS/PianoGpuBench" "$here/PianoGpuBench.m"
cp "$here/Info.plist" "$app/Contents/Info.plist"
cp "$here/PianoGpuBench.metal" "$app/Contents/Resources/PianoGpuBench.metal"
if xcrun --sdk macosx metal --version >/dev/null 2>&1; then
  tmp=$(mktemp -d)
  xcrun --sdk macosx metal -c -mmacosx-version-min=15.0 -o "$tmp/PianoGpuBench.air" "$here/PianoGpuBench.metal"
  xcrun --sdk macosx metallib -o "$app/Contents/Resources/default.metallib" "$tmp/PianoGpuBench.air"
  rm -rf "$tmp"
  echo "build: shaders precompiled (Contents/Resources/default.metallib) + source"
else
  echo "build: shaders source only (xcrun metal unavailable on this host): the app compiles them at run time (shaders=runtime)"
fi
xattr -cr "$app"
codesign -f -s - --timestamp=none "$app"
codesign --verify --strict --verbose=1 "$app"
(cd "$out" && find PianoGpuBench.app -type f | LC_ALL=C sort | xargs shasum -a 256 > SHA256SUMS)
(cd "$out" && COPYFILE_DISABLE=1 tar czf piano-gpubench.tgz PianoGpuBench.app SHA256SUMS)
echo "build: $app"
(cd "$out" && shasum -a 256 piano-gpubench.tgz)
