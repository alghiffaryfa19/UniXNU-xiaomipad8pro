#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host check of frontend 0011 (MTLGPUFamilyMac2 for the browsers' GPU images), 0015 (MTLGPUFamilyApple7 for the OpenGL-on-Metal
# renderer's images alone) and 0016 (MTLGPUFamilyMac2 for an app's own image, barycentric coordinates), on the build Mac over the hostsim:
#   tooling/metal/turnip-a830/test-family-host.sh BUNDLE SHIM [METALLIB]
# BUNDLE: a NativeAdrenoMetal.bundle (tooling/metal/build-turnip-a830.sh); SHIM: the hostsim's IOKit shim, the macOS kernel build
# (check-turnip-a830-host.py's out/turnip-a830/hostsim/macos/libhostiokit.dylib); METALLIB: optional, a .metallib to make as ANGLE makes
# its internal shaders (carved from a browser on this Mac; nothing of a browser is kept in this repository).
# Four runs of family_host on the bundle's own device:
#   as-angle:  asked through family_asker.m built as .../libGLESv2.dylib (ANGLE's image name): Mac2 = 1, ANGLE's gates PASS;
#   as-other:  the same asker built as .../libFamilyOther.dylib, an app's image (0016): Mac2 = 1, Blender's gate PASS;
#   as-off:    as-other with NMB_APP_MAC2=0: Mac2 = 0, the device's own answers (0016's A/B switch);
#   as-system: the asker under SYSROOT/System/Library/Frameworks/... with NMB_SYSTEM_IMAGE_ROOT=SYSROOT, a stand-in for the system's
#              own code: Mac2 = 0 (WindowServer, QuartzCore, RenderBox and the system apps keep the device's answer);
#   as-gld:    the asker built under an AppleMetalOpenGLRenderer.bundle path (Apple's OpenGL-on-Metal renderer, frontend 0015):
#              Apple7 = 1 (plus Apple5, Apple4), Mac2 = 0, the renderer's Unknown GPU gate PASS, the once-per-process
#              "metal: family Apple7 answered for AppleMetalOpenGLRenderer" line exactly once;
#   as-mps:    the asker built under a MetalPerformanceShaders.framework path (frontend 0022's machine-learning images: MPS,
#              MPSGraph, CoreML/Espresso, MetalFX, Vision): Apple4 = 1 and Apple5 = 1 (the ladder MPSGraph's bfloat16 matmul and
#              its newer ops gate at), Apple6+ and Metal3 stay 0, and Mac2 = 0 - the ML class is matched before 0016's app one,
#              so even at this app-image location the asker keeps the device's Mac2 answer, as the system's own ML code would;
#              the once-per-process "metal: family Apple5 answered for the machine-learning clients" line lands once;
#   as-mps-system: the ML-named asker under SYSROOT/System/Library/Frameworks with NMB_SYSTEM_IMAGE_ROOT=SYSROOT, a stand-in for
#              the system's own ML code: Apple4/Apple5 = 1 and Mac2 = 0 - the system's code keeps the device's Mac2 answer
#              through 0022 (0011's constraint);
#   self:      family_host's own calls (an app image): Mac2 = 1, and 0 with the switch off (--self-mac2 / --self-no-mac2).
# The Apple families stay as the device answers them for every caller but the browser, renderer and ML images (Apple1-3 = 1,
# Apple4+ = 0 for as-angle and as-other), checked here as well; a sampler of maxAnisotropy 64 is made everywhere (0015's clamp,
# one stderr line); the six SPI device properties MPS/MPSGraph/CoreML read are answered with their method-table types and this
# device's truthful values (0022's "spi ..." checks, printed in every run, wanted once).
# Exit 0 when all hold. Output: OUT (default /tmp/family-host-$$).
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}; METALLIB=${3:-}
OUT=${OUT:-/tmp/family-host-$$}
# The 0016 system-image stand-in prefix-matches the asker's dladdr path against NMB_SYSTEM_IMAGE_ROOT, and dyld reports
# images' canonical paths (/tmp is /private/tmp): the root has to be the canonical form, or as-system's asker reads as an app
# image again (dladdrtest: dlopen("/tmp/x") reports "/private/tmp/x").
OUT=$(python3 -c 'import os,sys;print(os.path.realpath(sys.argv[1]))' "$OUT")
mkdir -p "$OUT/as-angle" "$OUT/as-other" "$OUT/cache" "$OUT/as-gld/AppleMetalOpenGLRenderer.bundle/Contents/MacOS" \
  "$OUT/as-mps/MetalPerformanceShaders.framework/Versions/A"
mkdir -p "$OUT/sysroot/System/Library/Frameworks/FamilySystem.framework" \
  "$OUT/sysroot/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A"
S=$D/tooling/metal/turnip-a830
CC=(xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -O1)
"${CC[@]}" -std=c++17 -x objective-c++ "$S/family_host.mm" -o "$OUT/family_host" -framework Foundation -framework Metal
for n in as-angle/libGLESv2.dylib as-other/libFamilyOther.dylib as-gld/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer \
         sysroot/System/Library/Frameworks/FamilySystem.framework/FamilySystem \
         as-mps/MetalPerformanceShaders.framework/Versions/A/MPSCore \
         sysroot/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/MPSCore; do
  xcrun clang -target arm64e-apple-macos14.0 -fobjc-arc -O1 -dynamiclib -x objective-c "$S/family_asker.m" -o "$OUT/$n" -framework Metal
done
M=$BUNDLE/Contents/MacOS
EXTRA=()   # NAME=VALUE... for the next run or runexe only (frontend 0016's switches)
run() {   # run LABEL ARGS...: family_host over the hostsim, its output in OUT/LABEL.txt, the plugin's NBLOG lines in OUT/LABEL.err
  local label=$1 status=0; shift
  env ${EXTRA[@]+"${EXTRA[@]}"} DYLD_INSERT_LIBRARIES=$SHIM HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
    "$OUT/family_host" "$@" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" ${METALLIB:+"$METALLIB"} \
    > "$OUT/$label.txt" 2> "$OUT/$label.err" || status=$?
  echo "$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
  EXTRA=()
}
fail=0
# UniXNU-piano (0016): this program and its askers are built outside the system's paths, so they are app images: told Mac2 unless they
# ask as another class (ANGLE's name: Mac2 as before; the OpenGL renderer's: its own answers), stand in for a system image
# (as-system: the asker under SYSROOT/System/..., NMB_SYSTEM_IMAGE_ROOT=SYSROOT) or the switch is off (as-off, exe-self-off).
run as-angle --as "$OUT/as-angle/libGLESv2.dylib" --expect-mac2 --self-mac2
run as-other --as "$OUT/as-other/libFamilyOther.dylib" --expect-mac2 --self-mac2
EXTRA=(NMB_APP_MAC2=0); run as-off --as "$OUT/as-other/libFamilyOther.dylib" --expect-no-mac2 --self-no-mac2
EXTRA=("NMB_SYSTEM_IMAGE_ROOT=$OUT/sysroot")
run as-system --as "$OUT/sysroot/System/Library/Frameworks/FamilySystem.framework/FamilySystem" --expect-no-mac2 --self-mac2
run as-gld --as "$OUT/as-gld/AppleMetalOpenGLRenderer.bundle/Contents/MacOS/AppleMetalOpenGLRenderer" --expect-no-mac2 --self-mac2
# UniXNU-piano (0022): the machine-learning clients' images are told Apple4 and Apple5; the ML class is matched before 0016's app
# one (an app embedding its own MPS copy is told the ML answers), so both runs keep the device's Mac2 answer.
run as-mps --as "$OUT/as-mps/MetalPerformanceShaders.framework/Versions/A/MPSCore" --expect-no-mac2 --self-mac2
EXTRA=("NMB_SYSTEM_IMAGE_ROOT=$OUT/sysroot")
run as-mps-system --as "$OUT/sysroot/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/MPSCore" --expect-no-mac2 --self-mac2
# The executable itself under an image's path (no library: the pad's way): ANGLE's name gets Mac2, WebGPU.framework's Apple4 (the
# mechanism's known-positive, frontend familyForCaller before 0011).
mkdir -p "$OUT/exe/as-angle" "$OUT/exe/WebGPU.framework"
cp "$OUT/family_host" "$OUT/exe/as-angle/libGLESv2.dylib"; cp "$OUT/family_host" "$OUT/exe/WebGPU.framework/WebGPU"
runexe() {   # runexe LABEL EXE ARGS...
  local label=$1 exe=$2 status=0; shift 2
  env ${EXTRA[@]+"${EXTRA[@]}"} DYLD_INSERT_LIBRARIES=$SHIM HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
    "$exe" "$@" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" > "$OUT/$label.txt" 2> "$OUT/$label.err" \
    || status=$?
  echo "$label: rc $status"
  if [ "$status" -ne 0 ]; then fail=1; fi
  EXTRA=()
}
runexe exe-angle "$OUT/exe/as-angle/libGLESv2.dylib" --expect-mac2
runexe exe-webgpu "$OUT/exe/WebGPU.framework/WebGPU"
runexe exe-self "$OUT/family_host" --expect-mac2
EXTRA=(NMB_APP_MAC2=0); runexe exe-self-off "$OUT/family_host" --expect-no-mac2
want() {   # want FILE LINE: the exact line is in FILE
  if grep -qxF "$2" "$1"; then echo "PASS $(basename "$1" .txt): $2"; else echo "FAIL $(basename "$1" .txt): no '$2'"; fail=1; fi
}
for f in as-angle as-other as-off as-system; do
  want "$OUT/$f.txt" 'RESULT PASS'
  for fam in Apple1 Apple2 Apple3; do want "$OUT/$f.txt" "family $fam = 1"; want "$OUT/$f.txt" "self family $fam = 1"; done
  for fam in Apple4 Apple5 Apple7 Metal3; do want "$OUT/$f.txt" "family $fam = 0"; want "$OUT/$f.txt" "self family $fam = 0"; done
  want "$OUT/$f.txt" 'gate sampler-aniso64-clamped = PASS'
  # 0016: barycentric coordinates are the device's capability, the same for every caller.
  want "$OUT/$f.txt" 'supportsShaderBarycentricCoordinates = 1'
  want "$OUT/$f.txt" 'barycentricCoordsSupported = 1'
done
for f in as-angle as-other as-system; do want "$OUT/$f.txt" 'self family Mac2 = 1'; done
want "$OUT/as-off.txt" 'self family Mac2 = 0'
# UniXNU-piano (0022): the six SPI device properties MPS/MPSGraph/CoreML read, answered since 0013 - the exact selectors of macOS
# 27.3's Metal.framework, the method-table types its readers use, this device's truthful values. Printed by every run, wanted once.
want "$OUT/as-other.txt" 'spi gpuCoreCount = answered type Q value 8'
want "$OUT/as-other.txt" 'spi maxVertexAmplificationCount = answered type Q value 8'
want "$OUT/as-other.txt" 'spi maxComputeThreadgroupMemory = answered type Q value 65536'
want "$OUT/as-other.txt" 'spi isLargeMRTSupported = answered type B value 1'
want "$OUT/as-other.txt" 'spi supportsComputeCompressedTextureWrite = answered type B value 0'
want "$OUT/as-other.txt" 'spi supportsConditionalLoadStore = answered type B value 0'
# 0016's known-positive for the barycentric answer: the Apple7 rows the answer is read from hold a row this device refuses and no
# barycentric row.
if grep -q '^blocker 1007: Tile shaders' "$OUT/as-other.txt" && ! grep -q '^blocker 1007: Barycentric' "$OUT/as-other.txt"; then
  echo "PASS as-other: the Apple7 rows refuse tile shaders and not barycentric coordinates"
else echo "FAIL as-other: the Apple7 rows are not as 0016 reads them"; fail=1; fi
# 0016: an app image passes Blender's gate; the system stand-in and the switched-off app keep the device's answers (the old ones).
want "$OUT/as-other.txt" 'gate blender-metal-supported (argument buffers tier 2 = 1, barycentrics = 1, Mac2 = 1) = PASS'
want "$OUT/exe-self.txt" 'gate blender-metal-supported (argument buffers tier 2 = 1, barycentrics = 1, Mac2 = 1) = PASS'
want "$OUT/as-system.txt" 'gate blender-metal-supported (argument buffers tier 2 = 1, barycentrics = 1, Mac2 = 0) = FAIL'
want "$OUT/as-off.txt" 'gate blender-metal-supported (argument buffers tier 2 = 1, barycentrics = 1, Mac2 = 0) = FAIL'
for f in as-system as-off; do
  want "$OUT/$f.txt" 'family Mac2 = 0'
  want "$OUT/$f.txt" 'gate angle-metal-renderer-available (default device in Mac2) = FAIL'
  want "$OUT/$f.txt" 'gate gld-unknown-gpu (Apple7 or Apple5) = FAIL'
  want "$OUT/$f.txt" 'dawn limits row = Apple3'
done
appline() {   # appline FILE EXPECTED_COUNT: the once-per-process line of 0016's app answer
  local n; n=$(grep -cF 'metal: family Mac2 answered for an app image (' "$1" || true)
  if [ "$n" = "$2" ]; then echo "PASS $(basename "$1"): app Mac2 line x$n"; else echo "FAIL $(basename "$1"): app Mac2 line x$n (want $2)"; fail=1; fi
}
appline "$OUT/exe-self.err" 1
appline "$OUT/as-other.err" 1
appline "$OUT/exe-self-off.err" 0
appline "$OUT/as-off.err" 0
appline "$OUT/exe-angle.err" 0
appline "$OUT/exe-webgpu.err" 0
# UniXNU-piano (0015): the renderer's image is told Apple7 (its Unknown GPU gate), Apple5 and Apple4 with it; Mac2 stays NO (a browser
# answer only), Apple6/Apple8/Metal3 stay the device's NO, and this program's own answers (self) are untouched. The once-per-process
# line lands exactly once in stderr; a normal app (as-other) gets no line and keeps the gate at the device's FAIL.
for fam in Apple1 Apple2 Apple3 Apple4 Apple5 Apple7; do want "$OUT/as-gld.txt" "family $fam = 1"; done
for fam in Apple1 Apple2 Apple3; do want "$OUT/as-gld.txt" "self family $fam = 1"; done
for fam in Apple4 Apple5 Apple7; do want "$OUT/as-gld.txt" "self family $fam = 0"; done
for fam in Apple6 Apple8 Metal3; do want "$OUT/as-gld.txt" "family $fam = 0"; want "$OUT/as-gld.txt" "self family $fam = 0"; done
want "$OUT/as-gld.txt" 'family Mac2 = 0'
want "$OUT/as-gld.txt" 'self family Mac2 = 1'
want "$OUT/as-gld.txt" 'RESULT PASS'
want "$OUT/as-gld.txt" 'gate gld-unknown-gpu (Apple7 or Apple5) = PASS'
want "$OUT/as-gld.txt" 'gate sampler-aniso64-clamped = PASS'
clampline() {   # clampline FILE: the sampler clamp line (NBLOG prefixes the progname)
  if grep -qF 'native-metal: sampler maxAnisotropy 64 clamped to 16' "$1"; then echo "PASS $(basename "$1"): sampler maxAnisotropy 64 clamped to 16"; else echo "FAIL $(basename "$1"): no clamp line"; fail=1; fi
}
clampline "$OUT/as-gld.err"
clampline "$OUT/as-other.err"
gldline() {   # gldline FILE EXPECTED_COUNT: the once-per-process Apple7 line's count
  local n; n=$(grep -cF 'metal: family Apple7 answered for AppleMetalOpenGLRenderer' "$1" || true)
  if [ "$n" = "$2" ]; then echo "PASS $(basename "$1") : Apple7 line x$n"; else echo "FAIL $(basename "$1"): Apple7 line x$n (want $2)"; fail=1; fi
}
gldline "$OUT/as-gld.err" 1
gldline "$OUT/as-other.err" 0
# UniXNU-piano (0022): the machine-learning images are told Apple4 and Apple5 (the ladder MPSGraph's bfloat16 matmul and its newer
# ops gate at); Apple6+, Apple7 included, and Metal3 stay the device's NO, and so does Mac2 - the ML class is matched before 0016's
# app one, both at the app-image location (as-mps) and under the system stand-in (as-mps-system), so the angle and blender gates
# stay at their device FAIL and family_host's informational dawn row reads Apple5 (Mac2's NO, then the highest Apple family told YES).
for fam in Apple1 Apple2 Apple3 Apple4 Apple5; do want "$OUT/as-mps.txt" "family $fam = 1"; done
for fam in Apple1 Apple2 Apple3; do want "$OUT/as-mps.txt" "self family $fam = 1"; done
for fam in Apple4 Apple5 Apple7; do want "$OUT/as-mps.txt" "self family $fam = 0"; done
for fam in Apple6 Apple7 Apple8 Metal3; do want "$OUT/as-mps.txt" "family $fam = 0"; want "$OUT/as-mps.txt" "self family $fam = 0"; done
want "$OUT/as-mps.txt" 'family Mac2 = 0'
want "$OUT/as-mps.txt" 'dawn limits row = Apple5'
want "$OUT/as-mps.txt" 'gate gld-unknown-gpu (Apple7 or Apple5) = PASS'
want "$OUT/as-mps.txt" 'gate blender-metal-supported (argument buffers tier 2 = 1, barycentrics = 1, Mac2 = 0) = FAIL'
want "$OUT/as-mps.txt" 'RESULT PASS'
for fam in Apple1 Apple2 Apple3 Apple4 Apple5; do want "$OUT/as-mps-system.txt" "family $fam = 1"; done
for fam in Apple6 Apple7 Apple8 Metal3; do want "$OUT/as-mps-system.txt" "family $fam = 0"; done
want "$OUT/as-mps-system.txt" 'family Mac2 = 0'
want "$OUT/as-mps-system.txt" 'self family Mac2 = 1'
want "$OUT/as-mps-system.txt" 'dawn limits row = Apple5'
want "$OUT/as-mps-system.txt" 'gate gld-unknown-gpu (Apple7 or Apple5) = PASS'
want "$OUT/as-mps-system.txt" 'gate blender-metal-supported (argument buffers tier 2 = 1, barycentrics = 1, Mac2 = 0) = FAIL'
want "$OUT/as-mps-system.txt" 'gate angle-metal-renderer-available (default device in Mac2) = FAIL'
want "$OUT/as-mps-system.txt" 'RESULT PASS'
mlline() {   # mlline FILE EXPECTED_COUNT: the once-per-process Apple5 line of 0022's ML answer
  local n; n=$(grep -cF 'metal: family Apple5 answered for the machine-learning clients' "$1" || true)
  if [ "$n" = "$2" ]; then echo "PASS $(basename "$1"): ML Apple5 line x$n"; else echo "FAIL $(basename "$1"): ML Apple5 line x$n (want $2)"; fail=1; fi
}
mlline "$OUT/as-mps.err" 1
mlline "$OUT/as-mps-system.err" 1
mlline "$OUT/as-other.err" 0
mlline "$OUT/as-system.err" 0
mlline "$OUT/as-gld.err" 0
# The asker's Mac2 asks take the ML path (no app line for it), but family_host's own family sweep is an app image asking Mac2: 0016's
# once-per-process line fires from there, once, in every --as run (as-off switched it off; the exe runs have no --as sweep).
appline "$OUT/as-mps.err" 1
want "$OUT/as-angle.txt" 'family Mac2 = 1'
want "$OUT/as-angle.txt" 'gate angle-metal-renderer-available (default device in Mac2) = PASS'
want "$OUT/as-angle.txt" 'gate angle-require-gpu-family2 (Apple1 or Mac2) = PASS'
want "$OUT/as-angle.txt" 'angle es version = 3.0 (WebGL2)'
want "$OUT/as-angle.txt" 'dawn limits row = Mac2'
want "$OUT/exe-angle.txt" 'family Mac2 = 1'
want "$OUT/exe-angle.txt" 'family Apple4 = 0'
want "$OUT/exe-angle.txt" 'RESULT PASS'
want "$OUT/exe-webgpu.txt" 'family Apple4 = 1'
want "$OUT/exe-webgpu.txt" 'family Mac2 = 0'
want "$OUT/exe-webgpu.txt" 'RESULT PASS'
want "$OUT/exe-self.txt" 'family Mac2 = 1'
want "$OUT/exe-self.txt" 'RESULT PASS'
want "$OUT/exe-self-off.txt" 'family Mac2 = 0'
want "$OUT/exe-self-off.txt" 'RESULT PASS'
want "$OUT/as-other.txt" 'family Mac2 = 1'
want "$OUT/as-other.txt" 'gate gld-unknown-gpu (Apple7 or Apple5) = FAIL'
want "$OUT/as-other.txt" 'dawn limits row = Mac2'
[ -n "$METALLIB" ] && want "$OUT/as-angle.txt" 'gate angle-internal-shaders = PASS'
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
