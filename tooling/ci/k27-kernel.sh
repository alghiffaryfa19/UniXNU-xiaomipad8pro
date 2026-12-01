#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Native build entry point. See docs/ci.md for standalone inputs and deprecated overrides.
# The stages below describe the deprecated legacy invocation.
# The k27 native kernel from public sources on a macOS host with Xcode (a GitHub macos-26 runner or a desk Mac): the stages the
# local build has under the k27 tree's out/, made from their sources instead of copied from the maintainer's tree.
#
#   tooling/ci/k27-kernel.sh [STAGE...]      stages, default all, in this order (fakeroot after kdk: installhdrs reads the KDK):
#     xnu       out/k27/xnu: apple-oss-distributions/xnu xnu-12377.121.6 + the tree's patches/xnu-12377 0001-0054 + patches/k27
#               0055-$K27_TREE_TOP (git am)
#     fakeroot  out/x12377/fakeroot (KERNEL_SDKROOT): AvailabilityVersions, libplatform and libdispatch headers, libfirehose_kernel.a
#               BUILT FROM libdispatch's source (UniXNU scripts/build-firehose.sh's xcodebuild target); the kernel's own installhdrs
#               are added by build-k27-piano.sh
#     ld        out/x12377/ldc/ld: Apple's ld-classic (ld64), which links -threaded_starts_section; from $LD_CLASSIC or the toolchain
#     kdk       out/k27/kdk-notb: the headers of a Kernel Debug Kit, from $KDK_DMG (a local .dmg; Apple's download needs an Apple
#               Account, docs/ci.md "Open items"); Tightbeam left out as the local tree does; nothing of it is ever uploaded
#     platform  out/x12377/un/build/platform-12377-arm64e: ArmDTPlatform and ArmCpu at their unixnu.lock pins, compiled with the
#               kernel's own recipes (a first kernel pass gives the recipes, the libraries go into the second)
#     kernel    build-k27-piano.sh with K27_VARIANT=native -> $OUT/kernel-k27-native.macho and its sha256
#   verify checks that the Apple OSS source pins still exist upstream.
#   Environment: WORK (default $PWD/out/ci), OUT (default $WORK/out), JOBS, K27_TREE_TOP (default 0066), KDK_DMG, LD_CLASSIC.
#   K27_INPUT_PLAN records the finished kernel build against a standalone input plan (docs/ci.md).
#   PIANO_K27_ARMDT_OPTIONS=1 selects the BH-2 platform patch and a separate default WORK ($PWD/out/ci-armdt-options).
#
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
if [ "$#" = 1 ] && [ "$1" = verify ]; then
  exec python3 -B "$D/scripts/fetch-pins.py" --verify --only xnu,AvailabilityVersions,libplatform,libdispatch
fi
if [ -n "${K27_BUILD_ROOT:-}" ] || [ -z "${K27_DIR:-}" ]; then
  export K27_BUILD_ROOT=${K27_BUILD_ROOT:-$D/out/kernel-build}
  case $#:${1:-} in
    0:|1:kernel) exec python3 -B "$D/tooling/kernel/build-kernel.py" ;;
    1:xnu) exec python3 -B "$D/tooling/kernel/build-kernel.py" --source-only ;;
    1:--dry-run) exec python3 -B "$D/tooling/kernel/build-kernel.py" --dry-run ;;
    *) echo 'standalone kernel stages are xnu, kernel and --dry-run' >&2; exit 2 ;;
  esac
fi
ARMDT=${PIANO_K27_ARMDT_OPTIONS:-0}
WORK_NAME=ci
if [ "$ARMDT" = 1 ]; then WORK_NAME=ci-armdt-options; fi
WORK=${WORK:-$PWD/out/$WORK_NAME}; OUT=${OUT:-$WORK/out}; JOBS=${JOBS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}
M=$K27_DIR; X=$M/out/x12377; TOP=${K27_TREE_TOP:-0066}
OPTIONS_STATE=$X/un/build/platform-12377-arm64e/ArmDTPlatform/.piano-armdt-options
mkdir -p "$WORK" "$OUT"
# The tree's iokit/DriverKit Makefile runs GNU sed -i (as build-k27-piano.sh, which puts the same first on PATH)
GSED=$( (brew --prefix gnu-sed 2>/dev/null || echo /opt/homebrew/opt/gnu-sed) )/libexec/gnubin
[ -x "$GSED/sed" ] || { echo "GNU sed is needed (brew install gnu-sed)" >&2; exit 1; }
export PATH=$GSED:$PATH
pin() { python3 -c 'import tomllib,sys;print(tomllib.load(open(sys.argv[1],"rb"))["pin"][sys.argv[2]][sys.argv[3]])' "$D/unixnu.lock" "$1" "$2"; }
fetch_pin() {
  local url commit
  url=$(pin "$1" git)
  commit=$(pin "$1" commit)
  fetch "$url" "$commit" "$2"
}
fetch() {   # fetch URL COMMIT DIR: DIR's HEAD at COMMIT (one commit deep)
  [ "$(git -C "$3" rev-parse HEAD 2>/dev/null)" = "$2" ] && return 0
  rm -rf "$3"; git init -q "$3"; git -C "$3" remote add origin "$1"
  git -C "$3" fetch -q --depth 1 origin "$2" && git -C "$3" checkout -q --detach "$2"
}
say() { printf '== %s\n' "$*"; }
check_platform_options() {
  local src=$M/out/k27/src/platform/ArmDTPlatform
  if [ "$ARMDT" != 1 ] && { [ -f "$OPTIONS_STATE" ] ||
    { [ -f "$src/ArmDTPlatform.cpp" ] && git -C "$src" --git-dir=/dev/null apply --reverse --check \
      "$D/patches/armdtplatform/0001-exclude-options-from-createNubs.patch" 2>/dev/null; }; }; then
    echo "ArmDTPlatform options patch is already selected for this tree. Use a clean CI tree or set PIANO_K27_ARMDT_OPTIONS=1." >&2
    exit 1
  fi
}

stage_xnu() {
  say "xnu (xnu-12377.121.6 + patches/xnu-12377 0001-0054 + patches/k27 0055-$TOP)"
  local T=$M/out/k27/xnu
  if [ -f "$T/.piano-series" ] && [ "$(cat "$T/.piano-series")" = "$TOP" ]; then echo "out/k27/xnu is there"; return 0; fi
  mkdir -p "$M/out/k27"; fetch_pin xnu "$T"
  local am=(git -C "$T" -c user.name=k27-tree -c user.email=k27-tree@fetch.invalid am -q --whitespace=nowarn --committer-date-is-author-date)
  "${am[@]}" "$M"/patches/xnu-12377/00*.patch
  local p n
  for p in "$D"/patches/k27/0*.patch; do
    n=$(basename "$p"); n=${n%%-*}
    [ "$((10#$n))" -gt 54 ] && [ "$((10#$n))" -le "$((10#$TOP))" ] || continue
    "${am[@]}" "$p"
  done
  echo "$TOP" > "$T/.piano-series"
  git -C "$T" log --oneline -1
}

stage_fakeroot() {
  local kdk=
  if [ -d "$M/out/k27/kdk-notb" ]; then kdk=$M/out/k27/kdk-notb; fi
  if [ ! -f "$X/fakeroot/usr/local/lib/kernel/libfirehose_kernel.a" ]; then
    mkdir -p "$WORK/src"
    fetch_pin libdispatch "$WORK/src/libdispatch"
    fetch_pin libplatform "$WORK/src/libplatform"
    fetch_pin AvailabilityVersions "$WORK/src/AvailabilityVersions"
  fi
  . "$D/tooling/kernel/fakeroot.sh"
  stage_apple_fakeroot "$X/fakeroot" "$M/out/k27/xnu" "$kdk"
}

stage_ld() {
  say ld-classic
  local ld=${LD_CLASSIC:-$(xcrun -f ld-classic 2>/dev/null || true)}
  [ -n "$ld" ] && [ -x "$ld" ] || { echo "no ld-classic: set LD_CLASSIC (the kernel links with -threaded_starts_section, which only ld64 has; docs/ci.md)" >&2; exit 1; }
  mkdir -p "$X/ldc"; ln -sf "$ld" "$X/ldc/ld"; "$X/ldc/ld" -v 2>&1 | head -1
}

stage_kdk() {
  say "kdk (headers only)"
  local K=$M/out/k27/kdk-notb
  if [ -d "$K/System/Library/Frameworks/Kernel.framework" ]; then echo "kdk-notb is there"; return 0; fi
  : "${KDK_DMG:?set the authorized KDK disk image}" "${KDK_DMG_SHA256:?set the trusted KDK disk image digest}"
  bash "$D/tooling/ci/stage-kdk-headers.sh" "$KDK_DMG" "$KDK_DMG_SHA256" "$K"
}

stage_platform() {
  say "platform (ArmDTPlatform, ArmCpu)"
  check_platform_options
  local P=$X/un/build/platform-12377-arm64e S=$WORK/src name p
  if [ "$ARMDT" = 1 ]; then S=$WORK/src-armdt-options; fi
  for name in ArmDTPlatform ArmCpu; do
    fetch_pin "$name" "$S/$name"
    mkdir -p "$P/$name"
  done
  if [ "$ARMDT" = 1 ]; then
    echo pending > "$OPTIONS_STATE"
    for p in "$D"/patches/armdtplatform/*.patch; do
      if git -C "$S/ArmDTPlatform" apply --reverse --check "$p" 2>/dev/null; then echo "$(basename "$p"): applied already"
      else git -C "$S/ArmDTPlatform" apply "$p"; fi
    done
  fi
  # First pass: the kernel's objects without the platform libraries (the link fails; the objects and their recipes are what is needed).
  K27_VARIANT=native K27_EXTRA_LD='' bash "$M/build-k27-piano.sh" > "$WORK/kernel-pass1.log" 2>&1 || true
  local recipes=$X/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json
  [ -f "$recipes" ] || { tail -30 "$WORK/kernel-pass1.log"; echo "no kernel compile recipes after the first pass" >&2; exit 1; }
  for name in ArmDTPlatform ArmCpu; do
    local src obj; src=$(find "$S/$name" -name "$name.cpp" | head -1)
    obj=$WORK/platform/$name
    if [ "$ARMDT" = 1 ]; then obj=$WORK/platform-armdt-options/$name; fi
    PIANO_K27_TREE=$M python3 "$D/tooling/k27/build-native-kext.py" "$name" "$src" --out "$obj" -I "$(dirname "$src")"
    xcrun libtool -static -o "$P/$name/lib$name.a" "$obj"/*.o
  done
  if [ "$ARMDT" = 1 ]; then echo ready > "$OPTIONS_STATE"; fi
}

stage_kernel() {
  say "kernel (K27_VARIANT=native)"
  check_platform_options
  local output=kernel-k27-native.macho
  if [ "$ARMDT" = 1 ]; then
    if [ ! -f "$OPTIONS_STATE" ] || [ "$(cat "$OPTIONS_STATE")" != ready ]; then
      echo "ArmDTPlatform options archive is missing. Run the platform stage with PIANO_K27_ARMDT_OPTIONS=1." >&2
      exit 1
    fi
    output=kernel-k27-opt-native.macho
  fi
  K27_VARIANT=native JOBS=$JOBS bash "$M/build-k27-piano.sh" > "$WORK/kernel.log" 2>&1 || { grep -E 'error:|Undefined' "$WORK/kernel.log" | head -30; exit 1; }
  local k=$X/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped candidate
  if [ ! -f "$k" ]; then
    for candidate in "$k"*; do
      if [ -f "$candidate" ]; then k=$candidate; break; fi
    done
  fi
  [ -f "$k" ] || { echo "no unstripped kernel in ${k%/*}" >&2; exit 1; }
  cp "$k" "$OUT/$output"
  cp "$k" "$M/out/k27/kernel-k27-$TOP-native.macho"   # the name tooling/k273/prepare-k27-tree.sh measures (TAG = K27_TREE_TOP)
  if [ -n "${K27_INPUT_PLAN:-}" ]; then
    local variant=native
    if [ "$((10#$TOP))" -ge 77 ]; then variant=$variant-wc; fi
    if [ "$ARMDT" = 1 ]; then variant=$variant-options; fi
    python3 "$D/tooling/repro/k27-inputs.py" record "$K27_INPUT_PLAN" "$OUT/$output.build-record.json" \
      --line k27 --variant "$variant" \
      --producer "$TOP" "$M/out/k27/kernel-k27-$TOP-native.macho" "${k%/*}"
  fi
  ( cd "$OUT" && shasum -a 256 "$output" > "$output.sha256" && cat "$output.sha256" )
}

STAGES=${*:-xnu ld kdk fakeroot platform kernel}
for s in $STAGES; do "stage_$s"; done
