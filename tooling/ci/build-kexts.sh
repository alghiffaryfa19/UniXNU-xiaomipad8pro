#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build both native lines with explicit inputs, leaving the 27.3 kext objects
# and descriptors in the release artifact. K27_DIR opts into the legacy CI recipe.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd); cd "$D"
WORK=${WORK:-$D/out/ci}; OUT=${OUT:-$WORK/out}; TOP=${K27_TREE_TOP:-0066}
mkdir -p "$OUT"
if [ -n "${K27_DIR:-}" ] && [ -z "${K27_BUILD_ROOT:-}" ]; then
  T=$WORK/k273-tree
  if [ -z "${K273_KC:-}" ]; then
    export WORK OUT
    exec bash tooling/ci/with-kernelcache.sh bash "$0"
  fi
  K=$(K273_TREE=$T PIANO_K27_TREE=$K27_DIR bash tooling/k273/prepare-k27-tree.sh "$TOP" | tail -1)
  [ -f "$K" ] || { echo "prepare-k27-tree.sh gave no kernel" >&2; exit 1; }
  PIANO_K27_TREE=$T K27_KERNEL=$K KC_BASE=$K273_KC KC_LINE=k273 PIANO_ADT_IDENTITY=configs/k273-adt.toml \
    PIANO_STOP_AFTER=kexts bash tooling/k27/build-native-image.sh
else
  export K27_BUILD_ROOT=${K27_BUILD_ROOT:-$WORK/kernel-build}
  : "${K27_KC:?set the pinned vma2 KC}" "${K273_KC:?set the pinned mac17j KC}"
  if [ -z "${K27_REFERENCE_KERNEL:-}" ]; then
    K27_REFERENCE_KERNEL=$(bash tooling/ci/k27-kernel.sh)
    K27_REFERENCE_KERNEL_SHA256=$(shasum -a 256 "$K27_REFERENCE_KERNEL" | cut -d' ' -f1)
  fi
  : "${K27_REFERENCE_KERNEL_SHA256:?set the trusted reference kernel digest}"
  [ "$(shasum -a 256 "$K27_REFERENCE_KERNEL" | cut -d' ' -f1)" = "$K27_REFERENCE_KERNEL_SHA256" ] \
    || { echo 'K27_REFERENCE_KERNEL SHA-256 mismatch' >&2; exit 1; }
  export K27_REFERENCE_KERNEL K27_REFERENCE_KERNEL_SHA256
  K27_RECIPE_DIR=${K27_REFERENCE_KERNEL%/*} K27_KERNEL=$K27_REFERENCE_KERNEL KC_BASE=$K27_KC KC_LINE=k27 \
    PIANO_STOP_AFTER=kexts bash tooling/k27/build-native-image.sh
  cp "$K27_REFERENCE_KERNEL" "$OUT/kernel-k27-native.macho"
  K=$(bash tooling/k273/prepare-k27-tree.sh)
  K27_RECIPE_DIR=${K%/*} K27_KERNEL=$K KC_BASE=$K273_KC KC_LINE=k273 IOMFB_ABI_REFERENCE_KC=$K27_KC \
    PIANO_ADT_IDENTITY=configs/k273-adt.toml PIANO_STOP_AFTER=kexts bash tooling/k27/build-native-image.sh
fi
cp "$K" "$OUT/kernel-k273-native.macho"
# Only the linked kext objects in each wrapper's output directory.
objects=()
while IFS= read -r object; do objects+=("$object"); done < <(
  cd out && find native-kexts -mindepth 2 -maxdepth 2 -type f -name '*.o' | LC_ALL=C sort
)
[ "${#objects[@]}" -gt 0 ] || { echo "no kext objects under out/native-kexts" >&2; exit 1; }
tar -czf "$OUT/piano-kexts.tar.gz" -C "$D/out" "${objects[@]}" -C "$D" tooling/k27/kext
( cd "$OUT" && shasum -a 256 piano-kexts.tar.gz kernel-k273-native.macho > kexts.sha256 && cat kexts.sha256 )
