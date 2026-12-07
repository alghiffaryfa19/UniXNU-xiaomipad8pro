#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# The 27.3 line's kernel collection, ADT and RAM images (docs/k273-line.md): tooling/k27/build-native-image.sh with the 27.3 line's
# inputs instead of the 27.0.1 line's. Same native kexts (configs/k27-native-kexts.txt, check-native-kexts.py), same k27 kernel
# (xnu-12377 + 0001-0065) relinked at the 27.3 collection's addresses, Apple's kexts from 27.3's kernelcache.release.mac17j, the
# Mac17,11 identity (configs/k273-adt.toml).
#
#   tooling/k273/build-k273-image.sh            -> out/k27/kc-k27-native.bin, out/adt/piano-k27.adt, out/ram, out/ram-dump
#
# Environment (defaults in this checkout's out/):
#   K27_BUILD_ROOT   standalone build root used by prepare-k27-tree.sh (default out/kernel-build)
#   K273_KERNEL      override the relinked kernel, with K27_RECIPE_DIR for the matching compile recipes
#   K273_TREE        deprecated override selecting a prebuilt legacy relink checkout
#   K273_INPUTS  the IPSW-derived inputs (tooling/k273/ipsw-members.py, decompress-kernelcache.py, make-*.sh): out/inputs/k273
#   K273_KC      path to the pinned 27.3 collection (default $K273_INPUTS/kc/kc273-mac17j.bin)
#   K273_ROOT    k273 (default): the 27.3 root image on linux_data (native-ufs-root-part=linux_data), its seed and trust cache from
#                $K273_INPUTS/root; k27: the installed 27.0.1 root on linux_rootfs with its seed and trust cache (out/inputs), to
#                test the 27.3 collection and identity without the 27.3 root
#   K273_ROOT_PART  with K273_ROOT=k273: the partition NativeUfs takes that root from, linux_data (default, the first 27.3 line's
#                and a second unit's first write: Ubuntu's root stays), linux_rootfs (the whole-disk layout), or macos_root
#                (Phase A, with data-store-part=macos_data). A persistent RAM build also needs the bound data-store-lba in PIANO_EXTRA_ARGS.
# The rest is build-native-image.sh's (PIANO_GPU, PIANO_EXTRA_ARGS, PIANO_RESET_AFTER, ...). The Data disk is volatile
# (PIANO_DATA_PERSIST=0) unless set: no 27.3 image opens the owner's store.
# This writes the same out/ paths as the 27.0.1 line's builds: run it in its own checkout (worktree), or copy the results away
# (out/ram-NAME) before the next build of the other line.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd); cd "$D"
I=${K273_INPUTS:-$D/out/inputs/k273}
KC=${K273_KC:-$I/kc/kc273-mac17j.bin}
[ -f "$KC" ] || { echo "no $KC: tooling/k273/decompress-kernelcache.py" >&2; exit 1; }
if [ -n "${K273_TREE:-}" ] && [ -z "${K27_RECIPE_DIR:-${K27_BUILD_ROOT:-}}" ]; then
  export PIANO_K27_TREE=$K273_TREE
  # Preserve the legacy newest-kernel default without a pipe that can fail on SIGPIPE.
  if [ -n "${K273_KERNEL:-}" ]; then
    K27_KERNEL=$K273_KERNEL
  else
    legacy_kernels=$(ls -t "$K273_TREE"/out/k27/kernel-k273-*-native.macho)
    K27_KERNEL=${legacy_kernels%%$'\n'*}
  fi
  export K27_KERNEL
else
  export K27_BUILD_ROOT=${K27_BUILD_ROOT:-$D/out/kernel-build}
  K27_KERNEL=${K273_KERNEL:-$(bash tooling/k273/prepare-k27-tree.sh --kernel-path)}
  export K27_KERNEL K27_RECIPE_DIR=${K27_RECIPE_DIR:-$(dirname "$K27_KERNEL")}
  export IOMFB_ABI_REFERENCE_KC=${IOMFB_ABI_REFERENCE_KC:-${K27_KC:-$D/out/inputs/k27/kc27.bin}}
fi
[ -f "$K27_KERNEL" ] || { echo "no $K27_KERNEL: tooling/k273/prepare-k27-tree.sh" >&2; exit 1; }
export KC_BASE=$KC
export KC_LINE=k273
export KC_COMPACT_LINKEDIT=${KC_COMPACT_LINKEDIT:-1}
export PIANO_ADT_IDENTITY=configs/k273-adt.toml
export PIANO_VMM_PRESENT=${PIANO_VMM_PRESENT:-0}
export PIANO_DATA_PERSIST=${PIANO_DATA_PERSIST:-0}
case ${K273_ROOT:-k273} in
  k273)
    R=$I/root
    for f in root.json scratch-data.img kernel.macho.trustcache; do
      [ -f "$R/$f" ] || { echo "no $R/$f: tooling/k273/make-root-image.sh (the root image, its seed and trust cache)" >&2; exit 1; }
    done
    export PIANO_ROOT_VOLUME_UUID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["os_volume_uuid"])' "$R/root.json")
    export PIANO_SYSTEMOS_UUID=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["systemos_volume_uuid"])' "$R/root.json")
    export PIANO_BASE_SEED=$R/scratch-data.img PIANO_BASE_TRUST=$R/kernel.macho.trustcache
    case ${K273_ROOT_PART:=linux_data} in
      linux_data|linux_rootfs) ;;
      macos_root)
        case " ${PIANO_EXTRA_ARGS:-} " in
          *" data-store-part=macos_data "*) ;;
          *" data-store-part="*) echo "macos_root requires data-store-part=macos_data" >&2; exit 2 ;;
          *) export PIANO_EXTRA_ARGS="data-store-part=macos_data ${PIANO_EXTRA_ARGS:-}" ;;
        esac
        ;;
      *) echo "K273_ROOT_PART must be linux_data, linux_rootfs or macos_root" >&2; exit 2 ;;
    esac
    export PIANO_EXTRA_ARGS="native-ufs-root-part=$K273_ROOT_PART ${PIANO_EXTRA_ARGS:-}"
    ;;
  k27)
    # The installed 27.0.1 root's volumes (configs/k27-adt.toml).
    export PIANO_ROOT_VOLUME_UUID=C73696D4-CAC4-40A0-90CB-7D0463E4E3E6 PIANO_SYSTEMOS_UUID=8846FE78-2910-4297-AF97-D59BB6F8FC16
    ;;
  *) echo "K273_ROOT must be k273 or k27" >&2; exit 2 ;;
esac
echo "27.3 line: kernel $(basename "$K27_KERNEL"), root ${K273_ROOT:-k273} (OS $PIANO_ROOT_VOLUME_UUID, SystemOS $PIANO_SYSTEMOS_UUID)" >&2
mkdir -p out/k27
exec bash tooling/k27/build-native-image.sh
