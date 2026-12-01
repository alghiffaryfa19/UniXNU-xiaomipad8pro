#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Set K27_BUILD_ROOT to build independently from the pinned XNU source (docs/ci.md).
# The usage below describes the legacy image invocation.
# The 27.3 line's k27 tree: an APFS clone of PIANO_K27_TREE (never changed itself) with the segment
# addresses of 27.3's mac17j collection (tooling/kc/kc_layout.py --write) and the native kernel relinked at them.
#
#   prepare-k27-tree.sh [KERNEL_TAG]     -> out/k273/k27-tree, its out/k27/kernel-k273-<TAG>-native.macho (TAG default 0065)
#
# The kernel is the k27 tree's source (xnu-12377 + 0001-0052 + patches/k27 0053-...) with patches/k273 on top (the 27.3 line's
# kernel series: patches/k273/README.md), linked at the 27.3 collection's addresses; the kernel file is named after the k27 tag and
# the k273 series' last patch (kernel-k273-0065-s0002-native.macho). The clone's first build recompiles everything once (its objects'
# recipes name the other tree's paths), a few minutes. patches/k27 patches past the configured tree's series (K27_TREE_TOP, 0066)
# are applied to the clone too, after patches/k273, and then name the kernel (0067: kernel-k273-0067-s0002-native.macho).
# PIANO_K27_GPU_TIER_WC=1 opts into k27 0077 and uses a separate clone by default.
# PIANO_K27_ARMDT_OPTIONS=1 opts into the BH-2 platform patch, a separate clone and an -opt kernel.
# Together they use k27-tree-gpu-tier-wc-armdt-options and kernel-k273-0077-opt-s0002-native.macho.
#   K273_KC provides an explicit path to the pinned mac17j collection.
#   K273_INPUT_PLAN records the finished relink against a standalone input plan (docs/ci.md).
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
if [ -n "${K27_BUILD_ROOT:-}" ] || [ -z "${PIANO_K27_TREE:-}" ]; then
  export K27_BUILD_ROOT=${K27_BUILD_ROOT:-$D/out/kernel-build}
  case $#:${1:-} in
    0:) exec python3 -B "$D/tooling/kernel/build-kernel.py" --line k273 ;;
    1:--dry-run|1:--kernel-path) exec python3 -B "$D/tooling/kernel/build-kernel.py" --line k273 "$1" ;;
    1:*) exec python3 -B "$D/tooling/kernel/build-kernel.py" --line k273 --reference "$1" ;;
    *) echo 'usage: prepare-k27-tree.sh [REFERENCE_KERNEL|--dry-run|--kernel-path]' >&2; exit 2 ;;
  esac
fi
cd "$D"
. "$D/tooling/k27/k27-tree.sh"
SRC=$PIANO_K27_TREE
WC=${PIANO_K27_GPU_TIER_WC:-0}
ARMDT=${PIANO_K27_ARMDT_OPTIONS:-0}
TOP=${K27_TREE_TOP:-0066}
realpath_from_cwd() { python3 -c 'import os, sys; print(os.path.realpath(sys.argv[1]))' "$1"; }
TREE_ROOT=$D/out/k273
TREE_NAME=k27-tree
if [ "$WC" = 1 ]; then TREE_NAME=k27-tree-gpu-tier-wc; fi
if [ "$ARMDT" = 1 ]; then TREE_NAME=$TREE_NAME-armdt-options; fi
DEFAULT_TREE=$TREE_ROOT/$TREE_NAME
T=${K273_TREE:-$DEFAULT_TREE}
CLONE_PATH=$(realpath_from_cwd "$T")
if [ "$ARMDT" = 1 ]; then T=$CLONE_PATH; fi
KC=${K273_KC:-${K273_INPUTS:-$D/out/inputs/k273}/kc/kc273-mac17j.bin}
TAG=${1:-0065}
[ -f "$KC" ] || { echo "no $KC: tooling/k273/decompress-kernelcache.py" >&2; exit 1; }
python3 "$D/tooling/repro/k27-inputs.py" kc k273 "$KC"
KC=$(cd "$(dirname "$KC")" && pwd)/$(basename "$KC")
INPUT_PLAN=${K273_INPUT_PLAN:-}
if [ -n "$INPUT_PLAN" ]; then
  INPUT_PLAN=$(cd "$(dirname "$INPUT_PLAN")" && pwd)/$(basename "$INPUT_PLAN")
fi
WC_HEADER=out/k27/xnu/osfmk/arm/pmap/pmap_piano_gpu_wc.h
if [ "$WC" != 1 ] && { [ -f "$T/$WC_HEADER" ] || { [ ! -d "$T" ] && [ -f "$SRC/$WC_HEADER" ]; }; }; then
  echo "k27 0077 is already present in the selected tree. Use a tree without 0077 or set PIANO_K27_GPU_TIER_WC=1." >&2
  exit 1
fi
PLATFORM=out/k27/src/platform/ArmDTPlatform
OPTIONS_PATCH=$D/patches/armdtplatform/0001-exclude-options-from-createNubs.patch
ARCHIVE=out/x12377/un/build/platform-12377-arm64e/ArmDTPlatform/libArmDTPlatform.a

# Some input trees are snapshots without their original Git metadata. Use the
# specified directory as the patch root even when it sits inside this repository.
apply_clone_patch() {
  local dir=$1 patch=$2
  if git -C "$dir" --git-dir=/dev/null apply --reverse --check "$patch" 2>/dev/null; then
    echo "$(basename "$patch"): applied already"
  else
    git -C "$dir" --git-dir=/dev/null apply "$patch" || { echo "$(basename "$patch") does not apply to $dir" >&2; return 1; }
    echo "applied $(basename "$patch")"
  fi
}

selected=$T
if [ ! -d "$T" ]; then selected=$SRC; fi
if [ "$ARMDT" != 1 ] && { [ -f "$selected/${ARCHIVE%/*}/.piano-armdt-options" ] ||
  { [ -f "$selected/$PLATFORM/ArmDTPlatform.cpp" ] &&
    git -C "$selected/$PLATFORM" --git-dir=/dev/null apply --reverse --check "$OPTIONS_PATCH" 2>/dev/null; }; }; then
  echo "ArmDTPlatform options patch is already present in the selected tree. Use an unpatched tree or set PIANO_K27_ARMDT_OPTIONS=1." >&2
  exit 1
fi
for base in "$SRC" "$TREE_ROOT"/k27-tree{,-gpu-tier-wc,-armdt-options,-gpu-tier-wc-armdt-options}; do
  if [ "$base" = "$DEFAULT_TREE" ] && [ "$base" != "$SRC" ]; then continue; fi
  base=$(realpath_from_cwd "$base")
  if [[ "$CLONE_PATH" = "$base" || "$CLONE_PATH" = "$base/"* ]]; then
    echo "The selected kernel variant requires a separate clone. Unset K273_TREE or select a dedicated clone." >&2
    exit 1
  fi
done
if [ ! -d "$T" ]; then
  mkdir -p "$(dirname "$T")"
  cp -c -R "$SRC" "$T"
fi
if [ "$ARMDT" = 1 ]; then
  apply_clone_patch "$T/$PLATFORM" "$OPTIONS_PATCH"
fi
# The tree's links to its sibling checkouts (sources/UniXNU -> ../../UniXNU: DarwinBoot's packed_ramdisk, ...) are relative: in
# the clone they would point next to the clone. Point them where the original's resolve.
for l in "$T"/sources/*; do
  if [ -L "$l" ] && [ "$(readlink "$l")" != "$(cd "$SRC/sources" && cd "$(readlink "$l")" 2> /dev/null && pwd -P)" ]; then
    target=$(cd "$SRC/sources" && cd "$(readlink "$l")" && pwd -P)
    rm "$l"; ln -s "$target" "$l"
  fi
done
# For overlapping hunks, reverse the later patch in a scratch copy before
# checking the earlier patch. Check its other files in the source tree.
has_patch_under_overlay() (
  local dir=$1 file=$2 patch=$3 overlay=$4 scratch
  scratch=$(mktemp -d) || return 1
  trap 'rm -rf "$scratch"' EXIT
  mkdir -p "$scratch/${file%/*}" && cp "$dir/$file" "$scratch/$file" &&
    git -C "$scratch" --git-dir=/dev/null apply --reverse --include="$file" "$overlay" &&
    git -C "$scratch" --git-dir=/dev/null apply --reverse --check --include="$file" "$patch" &&
    git -C "$dir" --git-dir=/dev/null apply --reverse --check --exclude="$file" "$patch"
)

# patches/k273 on the clone's xnu source, each committed there so a rerun sees it applied
XNU=$T/out/k27/xnu
PIPE2_PATCH=$D/patches/k273/0002-k273-pipe2-retval-abi.patch
SERIES=
for p in "$D"/patches/k273/*.patch; do
  [ -e "$p" ] || continue
  n=$(basename "$p" .patch)
  # (grep without -q reads the whole log: -q's early exit gave git log a SIGPIPE, which pipefail took for "not committed")
  if [ -d "$XNU/.git" ] && git -C "$XNU" log --format=%s | grep -xF "k273 $n" > /dev/null; then
    echo "$n: applied already"
  elif [ "$n" = 0001-darwin26-syscalls ] &&
    has_patch_under_overlay "$XNU" bsd/kern/sys_pipe.c "$p" "$PIPE2_PATCH" 2>/dev/null; then
    echo "$n: in the source already (under 0002)"
  elif [ ! -d "$XNU/.git" ]; then apply_clone_patch "$XNU" "$p"
  elif git -C "$XNU" apply --reverse --check "$p" 2> /dev/null; then echo "$n: in the source already (not committed)"
  else git -C "$XNU" apply "$p" || { echo "$n does not apply to $XNU" >&2; exit 1; }
    git -C "$XNU" add -A && git -C "$XNU" commit -q -m "k273 $n" && echo "applied $n"; fi
  SERIES=-s${n%%-*}
done
# patches/k27 newer than the configured k27 tree carries (K27_TREE_TOP, default 0066: its series ends there), each committed in the
# clone as "k27 NAME" (a source that already has it, committed or not, is left as it is): a new patches/k27 patch reaches the 27.3
# kernel without the configured tree being changed. The kernel is then named after the newest (kernel-k273-0067-s0002-native.macho);
# the layout below still measures the k27 kernel of TAG.
WC_PATCH=$D/patches/k27/0077-k27-gpu-tier-normal-write-combining.patch

KTAG=$TAG
for p in "$D"/patches/k27/0*.patch; do
  [ -e "$p" ] || continue
  n=$(basename "$p" .patch); num=${n%%-*}
  if [ "$num" = 0077 ] && [ "$WC" != 1 ]; then continue; fi
  [ "$((10#$num))" -gt "$((10#$TOP))" ] || continue
  if [ -d "$XNU/.git" ] && git -C "$XNU" log --format=%s | grep -xF "k27 $n" > /dev/null; then
    echo "$num: applied already"
  elif [ "$num" = 0075 ] && [ -f "$T/$WC_HEADER" ] &&
    has_patch_under_overlay "$XNU" osfmk/arm/pmap/pmap.c "$p" "$WC_PATCH" 2>/dev/null; then
    echo "$num: in the source already (under 0077)"
  elif [ ! -d "$XNU/.git" ]; then apply_clone_patch "$XNU" "$p"
  elif git -C "$XNU" apply --reverse --check "$p" 2> /dev/null; then echo "$num: in the source already (not committed)"
  else git -C "$XNU" apply "$p" || { echo "$n does not apply to $XNU: no kernel without it" >&2; exit 1; }
    git -C "$XNU" add -A && git -C "$XNU" commit -q -m "k27 $n" && echo "applied $num"; fi
  KTAG=$num
done
if [ "$WC" = 1 ]; then
  if [ ! -f "$T/$WC_HEADER" ]; then
    echo "k27 0077 is missing from the WC tree. Check K27_TREE_TOP against the input tree." >&2
    exit 1
  fi
  # The layout reference can be older than the patch series already in the input.
  if [ "$KTAG" = "$TAG" ] && [ "$((10#$TOP))" -ge 77 ]; then KTAG=$TOP; fi
fi
cd "$T"
python3 "$D/tooling/kc/kc_layout.py" "$KC" "out/k27/kernel-k27-$TAG-native.macho" --natives "$D/tooling/k27/kext" --write k27/segaddrs.sh
OBJ=out/x12377/build/xnu/k27-native-obj/DEVELOPMENT_ARM64_BCM2837
KERNEL=out/k27/kernel-k273-$KTAG$SERIES-native.macho
RELINK_LOG=$TREE_ROOT/kernel-relink.log
if [ "$WC" = 1 ]; then RELINK_LOG=out/k27/kernel-relink.log; fi
if [ "$ARMDT" = 1 ]; then
  KERNEL=out/k27/kernel-k273-$KTAG-opt$SERIES-native.macho
  RELINK_LOG=$T/out/k27/kernel-relink-options.log
  PASS1_LOG=$T/out/k27/kernel-platform-pass1.log
  cpp=$OBJ/iokit/DEVELOPMENT/IOPlatformExpert.cpo
  c=$OBJ/bsd/DEVELOPMENT/bsd_init.o
  # Copied recipes name the original tree's sources and headers. Regenerate
  # both recipes with the native kernel pass before compiling the archive.
  rm -f "$cpp" "$cpp.json" "$c" "$c.json"
  K27_VARIANT=native K27_EXTRA_LD='' ./build-k27-piano.sh > "$PASS1_LOG" 2>&1 || true
  if [ ! -s "$cpp.json" ] || [ ! -s "$c.json" ]; then
    tail -30 "$PASS1_LOG" >&2
    echo "no native kernel compile recipes in the ArmDTPlatform options clone" >&2
    exit 1
  fi
  platform_obj=$(mktemp -d "$T/out/k27/armdt-options-objects.XXXXXX")
  trap 'rm -rf "$platform_obj"' EXIT
  platform_src=$T/$PLATFORM
  PIANO_K27_TREE=$T python3 "$D/tooling/k27/build-native-kext.py" ArmDTPlatform "$platform_src/ArmDTPlatform.cpp" --out "$platform_obj" -I "$platform_src"
  xcrun libtool -static -o "$platform_obj/libArmDTPlatform.a" "$platform_obj"/*.o
  mv -f "$platform_obj/libArmDTPlatform.a" "$ARCHIVE"
fi
rm -rf "$OBJ"/mach.development.bcm2837 "$OBJ"/mach.development.bcm2837.ctf "$OBJ"/mach.development.bcm2837.unstripped \
  "$OBJ"/mach.development.bcm2837.unstripped.noctf "$OBJ"/mach.development.bcm2837.dSYM
K27_VARIANT=native ./build-k27-piano.sh > "$RELINK_LOG" 2>&1 || { tail -20 "$RELINK_LOG"; exit 1; }
cp "$OBJ/mach.development.bcm2837.unstripped.noctf" "$KERNEL"
python3 "$D/tooling/kc/kc_layout.py" "$KC" "$KERNEL" --check-linked --natives "$D/tooling/k27/kext" | tail -1
if [ -n "$INPUT_PLAN" ]; then
  variant=native
  if [ "$WC" = 1 ]; then variant=$variant-wc; fi
  if [ "$ARMDT" = 1 ]; then variant=$variant-options; fi
  python3 "$D/tooling/repro/k27-inputs.py" record "$INPUT_PLAN" "$KERNEL.build-record.json" \
    --line k273 --variant "$variant" --producer "$TOP" "$KERNEL" "$OBJ" >&2
fi
echo "$T/$KERNEL"
