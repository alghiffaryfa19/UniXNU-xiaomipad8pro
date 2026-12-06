#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build the maintenance-image helper read-xnu-mailbox (static Linux AArch64, read-only mmap of the 7 MiB XNU mailbox) from
# read-xnu-mailbox.S. The binary is never committed; pad_install.py builds it on first use (or takes PIANO_XNU_MAILBOX_READER).
#   build-read-xnu-mailbox.sh [OUT]      default: <repo>/out/w49-ultimate-installer/read-xnu-mailbox
# Toolchain: clang with the aarch64 target (Homebrew llvm) and ld.lld (Homebrew lld). With Homebrew LLD 23.1.6 the output is
# byte-identical to the pinned SHA-256 below; another linker version may differ and is refused (set PIANO_XNU_MAILBOX_READER
# to a reader you checked yourself to use it).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
OUT=${1:-$REPO/out/w49-ultimate-installer/read-xnu-mailbox}
PIN=51db9596c031a48854bed9100bb6d555a5d380e2c102a64df76c90cceb072fe0
CLANG=${CLANG:-$(command -v /opt/homebrew/opt/llvm/bin/clang || command -v clang)}
LLD=${LLD:-$(command -v ld.lld || command -v /opt/homebrew/opt/lld/bin/ld.lld || true)}
[ -n "$LLD" ] || { echo "build-read-xnu-mailbox: no ld.lld (brew install lld)" >&2; exit 1; }
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
"$CLANG" --target=aarch64-linux-gnu -c "$HERE/read-xnu-mailbox.S" -o "$work/reader.o"
"$LLD" -static -s --build-id=none "$work/reader.o" -o "$work/read-xnu-mailbox"
got=$(shasum -a 256 "$work/read-xnu-mailbox" | cut -d' ' -f1)
[ "$got" = "$PIN" ] || { echo "build-read-xnu-mailbox: SHA-256 $got differs from the pin $PIN (linker $("$LLD" --version | head -1))" >&2; exit 1; }
mkdir -p "$(dirname "$OUT")"
install -m 755 "$work/read-xnu-mailbox" "$OUT"
echo "$OUT"
