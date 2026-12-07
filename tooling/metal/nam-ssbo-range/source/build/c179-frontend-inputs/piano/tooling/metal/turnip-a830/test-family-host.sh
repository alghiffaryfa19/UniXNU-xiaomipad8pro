#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host A830 simulator check of the runtime family rows and the Apple GLD format-table selection.
# Usage: test-family-host.sh BUNDLE SHIM [METALLIB] [final18-sd]
# OUT selects the directory for the caller binaries and their output.
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}; METALLIB=${3:-}
baseline=${4:-}
[[ -z $baseline || $baseline == final18-sd ]] || exit 2
OUT=${OUT:-/tmp/family-host-$$}
OUT=$(python3 -c 'import os,sys;print(os.path.realpath(sys.argv[1]))' "$OUT")
mkdir -p "$OUT/cache"
S=$D/tooling/metal/turnip-a830
CC=(xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -O1)
"${CC[@]}" -std=c++17 -x objective-c++ "$S/family_host.mm" -o "$OUT/family_host" -framework Foundation -framework Metal
# The same non-tail-calling Objective-C fixture is loaded under each image path.
xcrun clang -target arm64e-apple-macos14.0 -fobjc-arc -O1 -dynamiclib "$S/family_asker.m" -o "$OUT/asker.dylib" -framework Metal
xcrun clang++ -std=c++17 -fobjc-arc -I "$S/frontend" -x objective-c++ -framework Foundation -o "$OUT/unknown-image" - <<'CPP'
#include "FamilyCallerPolicy.h"
int main() {
    for (bool enabled : {false,true})
        for (const char *path : {(const char *)nullptr,"","Google Chrome Framework"})
            if (familyImage(path,enabled) != FamilyImage::Other) return 1;
    return 0;
}
CPP
"$OUT/unknown-image"
M=$BUNDLE/Contents/MacOS
fail=0
run() {
  local label=$1 mac2=$2 executable=$3 status=0
  shift 3
  local expected=--expect-no-mac2
  if [[ $mac2 == 1 ]]; then expected=--expect-mac2; fi
  cases+=("$label|$mac2|$profile")
  env DYLD_INSERT_LIBRARIES="$SHIM" HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
    "$executable" "$@" "$expected" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" \
    ${METALLIB:+"$METALLIB"} > "$OUT/$label.txt" 2> "$OUT/$label.err" || status=$?
  echo "$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
}
# Columns encode final14 and policy answers independently of the matcher.
# Keep the original 28 labels and paths so saved final14 captures compare directly.
bundle_info() {
  mkdir -p "$OUT/$1/Contents"
  cat > "$OUT/$1/Contents/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict><key>CFBundleIdentifier</key><string>$2</string>
<key>CFBundlePackageType</key><string>APPL</string></dict></plist>
PLIST
}
bundle_info Applications/FamilyTest.app org.unixnu.test.family
bundle_info "Applications/Google Chrome.app" com.google.Chrome
bundle_info Applications/Code.app com.microsoft.VSCode
bundle_info Applications/Blender.app org.blenderfoundation.blender
bundle_info Applications/AppleTest.app com.apple.FamilyControl
bundle_info sysroot/System/Applications/FamilyTest.app org.unixnu.test.family
bundle_info sysroot/usr/lib/FamilyTest.app org.unixnu.test.family
bundle_info Applications/Maps.app org.unixnu.test.maps

applefw="$OUT/Applications/FamilyTest.app/Contents/Frameworks/AppleTest.framework"
mkdir -p "$applefw/Versions/A/Resources"
ln -sfn A "$applefw/Versions/Current"
ln -sfn Versions/Current/Resources "$applefw/Resources"
cp "$OUT/Applications/AppleTest.app/Contents/Info.plist" "$applefw/Resources/Info.plist"
/usr/libexec/PlistBuddy -c 'Set :CFBundlePackageType FMWK' "$applefw/Resources/Info.plist"
cases=()
enabled=1
if [[ ${NAM_TEST_FAMILY_POLICY:-1} == 0 ]]; then enabled=0; fi
while IFS='|' read -r label base policy image; do
  profile=$base
  if (( enabled )); then profile=$policy; fi
  mac2=0
  if [[ $profile == browser || $profile == app || $profile == webkit ]]; then mac2=1; fi
  mkdir -p "$OUT/${image%/*}"
  cp "$OUT/asker.dylib" "$OUT/$image"
  run "$label" "$mac2" "$OUT/family_host" --as "$OUT/$image" --self-no-mac2
done <<'IMAGES'
as-angle|browser|browser|as-angle/libGLESv2.dylib
as-angle-shared|browser|browser|standalone/libANGLE-shared.dylib
as-angle-lib|browser|browser|standalone/libANGLE.dylib
as-dawn|browser|browser|standalone/libwebgpu_dawn.dylib
as-chrome|browser|browser|app/Google Chrome Framework.framework/Versions/158/Google Chrome Framework
as-chromium|browser|browser|app/Chromium Framework.framework/Chromium Framework
as-cef|browser|browser|app/Chromium Embedded Framework.framework/Versions/A/Chromium Embedded Framework
as-edge|browser|browser|app/Microsoft Edge Framework.framework/Versions/A/Microsoft Edge Framework
as-brave|browser|browser|app/Brave Browser Framework.framework/Versions/A/Brave Browser Framework
as-electron|browser|browser|as-electron/Electron Framework.framework/Versions/A/Electron Framework
as-maps|device|device|Maps.app/Contents/MacOS/Maps
as-vector|device|device|VectorKit.framework/Versions/A/VectorKit
as-webkit|device|webkit|WebKit.framework/Versions/A/WebKit
as-webkit-angle|device|device|WebKit.framework/Versions/A/Frameworks/libANGLE-shared.dylib
as-system-angle|device|device|sysroot/System/Library/Frameworks/OpenGLES.framework/libGLESv2.dylib
as-maps-angle|device|device|Maps.app/Contents/Frameworks/libANGLE-shared.dylib
as-chrome-nested|device|device|app/Google Chrome Framework.framework/Versions/158/Libraries/libOther.dylib
as-near|device|device|app/Not Electron Framework.framework/Versions/A/Electron Framework
as-unknown|device|device|unknown/libGLESv2.dylib.old
as-other|device|device|as-other/libFamilyOther.dylib
as-opencl|device|device|sysroot/System/Library/Frameworks/OpenCL.framework/Versions/A/OpenCL
as-system|device|device|sysroot/System/Library/Frameworks/FamilySystem.framework/FamilySystem
as-gld|format|format|as-gld/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer
as-metal|format|format|sysroot/System/Library/Frameworks/Metal.framework/Versions/A/Metal
as-mps|device|device|as-mps/MetalPerformanceShaders.framework/Versions/A/MPSCore
as-mps-system|device|device|sysroot/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/MPSCore
as-chrome-app|browser|browser|Applications/Google Chrome.app/Contents/Frameworks/Google Chrome Framework.framework/Versions/158/Google Chrome Framework
as-electron-app|browser|browser|Applications/Code.app/Contents/Frameworks/Electron Framework.framework/Versions/A/Electron Framework
as-app-glesv2|browser|browser|Applications/Google Chrome.app/Contents/Frameworks/Google Chrome Framework.framework/Versions/158/Libraries/libGLESv2.dylib
as-app-angle|browser|browser|Applications/FamilyTest.app/Contents/Frameworks/libANGLE.dylib
as-app-dawn|browser|browser|Applications/FamilyTest.app/Contents/Frameworks/libwebgpu_dawn.dylib
as-gld-system|format|format|sysroot/System/Library/Extensions/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer
as-metal-cryptex|format|format|sysroot/System/Cryptexes/OS/System/Library/Frameworks/Metal.framework/Versions/A/Metal
as-other-system|device|device|sysroot/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation
as-library-apple|device|device|sysroot/Library/Apple/System/Library/Frameworks/Example.framework/Example
as-unknown-image|device|device|usr/local/lib/libFamilyProbe.dylib
as-webkit-system|device|webkit|sysroot/System/Library/Frameworks/WebKit.framework/Versions/A/WebKit
as-webcore|device|webkit|sysroot/System/Library/Frameworks/WebKit.framework/Versions/A/Frameworks/WebCore.framework/Versions/A/WebCore
as-webcore-angle|device|webkit|sysroot/System/Library/Frameworks/WebKit.framework/Versions/A/Frameworks/WebCore.framework/Versions/A/Frameworks/libANGLE-shared.dylib
as-webcore-ios-angle|device|webkit|sysroot/System/iOSSupport/System/Library/PrivateFrameworks/WebCore.framework/Versions/A/Frameworks/libANGLE-shared.dylib
as-webkit-xpc|device|webkit|sysroot/System/Library/Frameworks/WebKit.framework/Versions/A/XPCServices/com.apple.WebKit.GPU.xpc/Contents/MacOS/com.apple.WebKit.GPU
as-webkit-near|device|device|sysroot/System/Library/Frameworks/WebKit.framework/Versions/A/Libraries/WebKit
as-webcore-near|device|device|WebCore.framework/Versions/A/Other/libANGLE-shared.dylib
as-xpc-near|device|device|com.apple.WebKit.GPU.xpc/Contents/MacOS/Other
as-mapkit|device|device|Applications/FamilyTest.app/Contents/Frameworks/MapKit.framework/MapKit
as-renderbox|device|device|Applications/FamilyTest.app/Contents/Frameworks/RenderBox.framework/RenderBox
as-renderbox-angle|browser|device|Applications/FamilyTest.app/Contents/Frameworks/RenderBox.framework/libANGLE.dylib
as-vector-webcore|device|device|Applications/FamilyTest.app/Contents/Frameworks/VectorKit.framework/Frameworks/WebCore.framework/WebCore
as-maps-xpc|device|device|Applications/Maps.app/Contents/XPCServices/com.apple.WebKit.GPU.xpc/Contents/MacOS/com.apple.WebKit.GPU
as-maps-gld|format|device|Applications/Maps.app/Contents/PlugIns/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/GLD
as-app-framework|device|app|Applications/FamilyTest.app/Contents/Frameworks/SDL3.framework/Versions/A/SDL3
as-app-dylib|device|app|Applications/FamilyTest.app/Contents/Frameworks/libMoltenVK.dylib
as-apple-app|device|device|Applications/AppleTest.app/Contents/MacOS/AppleTest
as-apple-app-angle|browser|device|Applications/AppleTest.app/Contents/Frameworks/libANGLE-shared.dylib
as-apple-framework|device|device|Applications/FamilyTest.app/Contents/Frameworks/AppleTest.framework/Versions/A/AppleTest
as-system-app|device|device|sysroot/System/Applications/FamilyTest.app/Contents/MacOS/FamilyTest
as-usr-lib|device|device|sysroot/usr/lib/FamilyTest.app/Contents/Frameworks/libThirdParty.dylib
IMAGES
mkdir -p "$OUT/exe/as-angle" "$OUT/exe/WebGPU.framework"
cp "$OUT/family_host" "$OUT/exe/as-angle/libGLESv2.dylib"
cp "$OUT/family_host" "$OUT/exe/WebGPU.framework/WebGPU"
profile=browser
run exe-angle 1 "$OUT/exe/as-angle/libGLESv2.dylib"
profile=device
run exe-webgpu 0 "$OUT/exe/WebGPU.framework/WebGPU"
run exe-self 0 "$OUT/family_host"
mkdir -p "$OUT/Applications/Blender.app/Contents/MacOS"
cp "$OUT/family_host" "$OUT/Applications/Blender.app/Contents/MacOS/Blender"
profile=app
run exe-app "$enabled" "$OUT/Applications/Blender.app/Contents/MacOS/Blender"

want() {
  if grep -qxF "$2" "$1"; then
    echo "PASS $(basename "$1" .txt): $2"
  else
    echo "FAIL $(basename "$1" .txt): expected '$2'"
    fail=1
  fi
}

capabilities=(supportsArrayOfTextures supportsWritableArrayOfTextures supportsSIMDShufflesAndBroadcast
              supportsQuadShufflesAndBroadcast supportsReadWriteTextureArgumentsTier2 supportsNorm16BCubicFiltering)
printf 'caller\tprofile\n' > "$OUT/profiles.tsv"
for entry in "${cases[@]}"; do
  IFS='|' read -r name mac2 profile <<< "$entry"
  file="$OUT/$name.txt"
  printf '%s\t%s\n' "$name" "$profile" >> "$OUT/profiles.tsv"
  capability=0
  self_capability=0
  if [[ $profile != device || -n $baseline ]]; then capability=1; fi
  if [[ -n $baseline ]]; then self_capability=1; fi
  for selector in "${capabilities[@]}"; do
    caller_value=$capability
    self_value=$self_capability
    if [[ $selector == supportsNorm16BCubicFiltering ]]; then caller_value=0; self_value=0; fi
    want "$file" "capability $selector = $caller_value"
    if [[ $name == as-* ]]; then want "$file" "self capability $selector = $self_value"; fi
  done
  want "$file" 'RESULT PASS'
  want "$file" "family Mac2 = $mac2"
  for family in Apple1 Apple2 Apple3 Common1 Common2; do want "$file" "family $family = 1"; done
  for family in Apple6 Apple7 Apple8 Apple9 Apple10 Metal3 Metal4 Common3 MacCatalyst1 MacCatalyst2; do
    want "$file" "family $family = 0"
  done
  case "$name" in
    as-electron|as-electron-app)
      mac1=1
      if [[ -n $baseline ]]; then mac1=0; fi
      want "$file" "family Mac1 = $mac1"
      want "$file" "self family Mac1 = $mac1"
      ;;
    *) want "$file" 'family Mac1 = 0' ;;
  esac
  if [[ $profile == format ]]; then
    want "$file" 'family Apple4 = 1'
    want "$file" 'family Apple5 = 1'
    want "$file" 'self family Apple5 = 0'
    want "$file" 'dawn limits row = Apple5'
    want "$file" 'gate gld-unknown-gpu (Apple7 or Apple5) = PASS'
  else
    apple4=0
    if [[ $profile == webkit ]]; then apple4=1; fi
    want "$file" "family Apple4 = $apple4"
    want "$file" 'family Apple5 = 0'
    if [[ $mac2 == 1 ]]; then
      want "$file" 'dawn limits row = Mac2'
      want "$file" 'gate angle-metal-renderer-available (default device in Mac2) = PASS'
    else
      want "$file" 'dawn limits row = Apple3'
    fi
    want "$file" 'gate gld-unknown-gpu (Apple7 or Apple5) = FAIL'
  fi
  want "$file" 'gate sampler-aniso64-clamped = PASS'
  want "$file" 'supportsShaderBarycentricCoordinates = 1'
  want "$file" 'barycentricCoordsSupported = 1'
done

want "$OUT/as-other.txt" 'spi gpuCoreCount = answered type Q value 8'
want "$OUT/as-other.txt" 'spi maxVertexAmplificationCount = answered type Q value 8'
want "$OUT/as-other.txt" 'spi maxComputeThreadgroupMemory = answered type Q value 65536'
want "$OUT/as-other.txt" 'spi isLargeMRTSupported = answered type B value 1'
want "$OUT/as-other.txt" 'spi supportsComputeCompressedTextureWrite = answered type B value 0'
want "$OUT/as-other.txt" 'spi supportsConditionalLoadStore = answered type B value 0'
if ! grep -q '^blocker 1007: Tile shaders' "$OUT/as-other.txt" ||
   grep -q '^blocker 1007: Barycentric' "$OUT/as-other.txt"; then
  echo 'FAIL Apple7 simulator blocker rows'
  fail=1
fi
if [[ $(grep -cF 'metal: family Apple5 answered for AppleMetalOpenGLRenderer' "$OUT/as-gld.err" || true) != 1 ]] ||
   grep -qF 'metal: family Apple5 answered for AppleMetalOpenGLRenderer' "$OUT/as-other.err"; then
  echo 'FAIL caller-attributed GLD log'
  fail=1
fi
if [[ -n $METALLIB ]]; then want "$OUT/as-angle.txt" 'gate angle-internal-shaders = PASS'; fi
echo "output: $OUT"
if (( fail )); then echo 'RESULT FAIL'; exit 1; fi
echo 'RESULT PASS'
