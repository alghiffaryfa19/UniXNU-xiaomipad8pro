#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# FD A (out/fd/piano-uefi-A-bundled.fd) with every delta of firmware/patches/: tooling/firmware/setup-mu.sh, then
# tooling/unixnu.sh build firmware (DarwinBoot from out/deps/DarwinBoot with firmware/patches/darwinboot/), checked and stamped:
#   <fd>.ram-payload-first   its SHA-256: UniXNU.efi has firmware/patches/unixnu/0001 (a boot image's RAM payload wins over the ESP)
#   <fd>.ram-window          its SHA-256 and DarwinBoot's window bound: DarwinBoot.efi has firmware/patches/darwinboot/0001 (XNU's
#                            RAM window up to 13 GiB); tooling/bootimg/build-ram-images.py refuses an ADT asking for more than
#                            8 GiB with an FD without it (that DarwinBoot rejects the ADT: no boot)
# The previous FD is kept as <fd>.prev (with its stamps): the rollback when the new one does not boot.
#   tooling/firmware/build-fd.sh          JOBS (default 10); the log is out/fd/build-A-bundled.log
#   tooling/firmware/build-fd.sh --icon-dir DIR   Build with local icon masters and save the FD in a separate private directory.
#   PIANO_PRIVATE_FD_DIR=/absolute/path           Keep private output and the temporary package overlay there.
#   PIANO_SPLASH_LOGO=/absolute/path/logo.png     Optional private pre-picker boot splash logo (never committed).
#   PIANO_EFI_MAP_AUDIT_FD=1             Include the opt-in EFI map recorder for RAM qualification.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
R=${UNIXNU_RESEARCH:-$HOME/Downloads/XiaomiPad8Pro-Ubuntu/unixnu-research}
M=$R/Mu-Silicium-piano
B=$M/Build/pianoPkg/DEBUG_CLANGPDB
usage() {
  echo "usage: ${0##*/} [--icon-dir DIR]" >&2
}
icon_dir=
case $# in
  0) ;;
  1) if [ "$1" = --help ]; then usage; exit 0; fi; usage; exit 2 ;;
  2) if [ "$1" != --icon-dir ] || [ ! -d "$2" ]; then usage; exit 2; fi
     icon_dir=$(cd "$2" && pwd) ;;
  *) usage; exit 2 ;;
esac

cd "$D"
FD_DIR=out/fd
FD_FILE=$FD_DIR/piano-uefi-A-bundled.fd
mkdir -p "$FD_DIR"
tooling/firmware/setup-mu.sh
ln -sfn "$R/piano-uefi-UniXNU-piano/uefi/Binaries/piano" "$M/Binaries/piano"
build_args=(firmware --skip-preflight -j "${JOBS:-10}")
picker_check=--require-picker
cleanup_paths=()
if [ -n "$icon_dir" ]; then
  if [ -n "${PIANO_PRIVATE_FD_DIR:-}" ]; then
    mkdir -p "$PIANO_PRIVATE_FD_DIR"
    FD_DIR=$(cd "$PIANO_PRIVATE_FD_DIR" && pwd)
  else
    FD_DIR=$(mktemp -d "$D/out/fd/private-picker.XXXXXX")
  fi
  FD_FILE=$FD_DIR/piano-uefi-A-bundled.fd
  # Use a separate package overlay. The shared checkout receives only neutral sources.
  package_dir=$(mktemp -d "$FD_DIR/package.XXXXXX")
  cleanup_paths+=("$package_dir")
  trap 'rm -rf "${cleanup_paths[@]}"' EXIT
  cp -R "$R/UniXNU/package/." "$package_dir"
  lib=$package_dir/UniXNUPkg/Library/UniXNULib
  python3 tooling/bootmenu/bake-assets.py --icon-dir "$icon_dir" --output-dir "$lib/PianoPicker"
  cat >> "$lib/UniXNULib.inf" <<'EOF'

[BuildOptions]
  GCC:*_*_AARCH64_CC_FLAGS = -DPICKER_PRIVATE_SPRITES
EOF
  build_args+=(--local-module "package:main=$package_dir")
  picker_check=--private-picker
fi
if [ -n "${PIANO_SPLASH_LOGO:-}" ]; then
  [ -f "$PIANO_SPLASH_LOGO" ] || { echo "missing PIANO_SPLASH_LOGO: $PIANO_SPLASH_LOGO" >&2; exit 2; }
  splash_hdr="$M/Silicon/Silicium/SiliciumPkg/Library/BootManagerLib/CustomBootLogo.h"
  cleanup_paths+=("$splash_hdr")
  trap 'rm -rf "${cleanup_paths[@]}"' EXIT
  python3 tooling/firmware/bake-splash-logo.py \
    --input "$PIANO_SPLASH_LOGO" \
    --output "$splash_hdr" \
    --size "${PIANO_SPLASH_LOGO_SIZE:-360}" \
    --circle-mask
fi

log=$FD_DIR/build-A-bundled.log
tooling/unixnu.sh build "${build_args[@]}" > "$log" 2>&1 || { tail -20 "$log"; exit 1; }
strings -a "$B/AARCH64/UniXNU.efi" | grep -F 'config: volume %s' >/dev/null \
  || { echo "UniXNU.efi lacks firmware/patches/unixnu/0001 (config: volume)" >&2; exit 1; }
python3 - "$B/AARCH64/DarwinBoot.efi" <<'EOF' || { echo "DarwinBoot.efi lacks firmware/patches/darwinboot/0001" >&2; exit 1; }
import sys
sys.exit(0 if 'taken (largest run)'.encode('utf-16-le') in open(sys.argv[1], 'rb').read() else 1)
EOF
if [ "${PIANO_EFI_MAP_AUDIT_FD:-0}" = 1 ]; then
  LC_ALL=C grep -aFq 'piano-efi-map-audit' "$B/AARCH64/DarwinBoot.efi" ||
    { echo "DarwinBoot.efi lacks the EFI map recorder" >&2; exit 1; }
fi
python3 tooling/switch/check-fd-patch.py --fd "$B/FV/SILICIUM_UEFI.fd" "$picker_check"
if [ -f "$FD_FILE" ] && ! cmp -s "$FD_FILE" "$B/FV/SILICIUM_UEFI.fd"; then
  cp "$FD_FILE" "$FD_FILE.prev"
  for s in ram-payload-first ram-window; do
    if [ -f "$FD_FILE.$s" ]; then cp "$FD_FILE.$s" "$FD_FILE.prev.$s"; else rm -f "$FD_FILE.prev.$s"; fi
  done
fi
cp "$B/FV/SILICIUM_UEFI.fd" "$FD_FILE"
SUM=$(shasum -a 256 "$FD_FILE" | cut -c1-64)
echo "$SUM" > "$FD_FILE.ram-payload-first"
echo "$SUM 0x340000000" > "$FD_FILE.ram-window"
echo "$FD_FILE: sha256 $SUM (RAM payload first; RAM window up to 13 GiB)"
