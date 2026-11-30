#!/bin/bash
# Build package/NativeGopDisplay (the display: CPU composition into the GOP framebuffer, and its AppleParavirtGPU nub) as a k27 native
# kext: the host tests first, then the objects in
# out/native-kexts/NativeGopDisplay for tooling/k27/kext/NativeGopDisplay.json.
#   environment: PIANO_K27_TREE (the k27 tree, read only), K27_OBJ (default k27-native-obj), KC_BASE (default $PIANO_K27_TREE/out/kc/kc27.bin),
#                LLVM_BIN (where llvm-cxxfilt is), CXX (host compiler for the tests, default c++)
# The IOMobileFramebuffer class declarations are generated from the reference collection by tooling/kc/gen-iomfb-abi.py,
# so its subclass matches the target layout and vtable diversities. The header is cached in out/k27/iomfb-abi/, keyed by the KC's SHA-256.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/kext-inputs.sh"; K=$K27_KEXT_TREE
KC_BASE=${KC_BASE:-$K/out/kc/kc27.bin}
export PATH="${LLVM_BIN:-/opt/homebrew/opt/llvm/bin}:$PATH"
P=$D/package/NativeGopDisplay; O=$D/out/native-kexts/NativeGopDisplay
G=$D/out/native-kexts/PianoDpu/gen
mkdir -p "$O/host-tests" "$G"
# PianoDpu's panel tables (DpuPanel.h's DpuDsc.h includes the generated header; two tests here include DpuPanel.h).
python3 "$D/tooling/panel/panel-tables.py" check "$D/data/panel" || { echo "Error: data/panel does not match its MANIFEST" >&2; exit 1; }
python3 "$D/tooling/panel/panel-tables.py" header "$D/data/panel" "$G/PanelTables.h"
# Includes the synchronous selector and caller-contract regression suite.
for test in "$P"/tests/*_host.cpp; do
  name=$(basename "$test" .cpp)
  "${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I "$P" -I "$D/package/PianoDpu" -I "$G" "$test" -o "$O/host-tests/$name"
  "$O/host-tests/$name" || { echo "Error: NativeGopDisplay $name failed" >&2; exit 1; }
done
"${CC:-cc}" -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  -I "$P" "$P/tests/gop_shot_host.c" -o "$O/host-tests/gop_shot_host"
"$O/host-tests/gop_shot_host"
CACHE=$D/out/k27/iomfb-abi/$(shasum -a 256 "$KC_BASE" | cut -c1-16)
# The family layout the driver's offsets are for (NativeGopDisplay.cpp NATIVE_GOP_IOMFB_ABI): 1, the 27.0.1 vma2 collection's;
# 2, the 27.3 mac17j collection's (IOMobileFramebufferLegacy 9120 bytes, IOMFBSwapIORequest 4056; tooling/k273/diff-field-offsets.py).
# A collection without AppleParavirtDisplay (a Mac's: no IOMobileFramebufferLegacy subclass names the pure virtual slots) takes the
# declarations generated from IOMFB_ABI_REFERENCE_KC (default the k27 tree's kc27.bin) once tooling/k273/check-family-abi.py has
# found the classes' vtables the same there, with the target's instance size.
if [ ! -f "$CACHE/IOMobileFramebufferABI.h" ] || [ ! -f "$CACHE/abi" ]; then
  mkdir -p "$CACHE"
  if python3 "$D/tooling/kc/kc_vtable.py" "$KC_BASE" AppleParavirtDisplay > /dev/null 2>&1; then
    python3 "$D/tooling/kc/gen-iomfb-abi.py" "$KC_BASE" "$CACHE/IOMobileFramebufferABI.h.tmp" && mv "$CACHE/IOMobileFramebufferABI.h.tmp" "$CACHE/IOMobileFramebufferABI.h"
    echo 1 > "$CACHE/abi"
  else
    REF=${IOMFB_ABI_REFERENCE_KC:-$K/out/kc/kc27.bin}
    python3 "$D/tooling/k273/check-family-abi.py" --vtables-only "$REF" "$KC_BASE" IOMobileFramebuffer@com.apple.iokit.IOMobileGraphicsFamily \
      IOMobileFramebufferLegacy@com.apple.iokit.IOMobileGraphicsFamily IOMFBSwapIORequest@com.apple.iokit.IOMobileGraphicsFamily > "$CACHE/abi-check.txt" \
      || { cat "$CACHE/abi-check.txt" >&2; echo "Error: the IOMobileFramebuffer vtables of $KC_BASE are not $REF's" >&2; exit 1; }
    SIZES=$(awk '$1 == "size" {printf "%s:%s:%s ", $2, $3, $4}' "$CACHE/abi-check.txt")
    case " $SIZES " in
      *" IOMobileFramebuffer:144:144 IOMobileFramebufferLegacy:7640:9120 IOMFBSwapIORequest:3400:4056 "*) ABI=2 ;;
      *) echo "Error: no NativeGopDisplay offsets for this IOMobileGraphicsFamily layout ($SIZES)" >&2; exit 1 ;;
    esac
    python3 "$D/tooling/kc/gen-iomfb-abi.py" "$REF" "$CACHE/IOMobileFramebufferABI.h.ref"
    sed -e 's/0x1dd8/0x23a0/g' "$CACHE/IOMobileFramebufferABI.h.ref" > "$CACHE/IOMobileFramebufferABI.h"
    grep -q 'sizeof(IOMobileFramebufferLegacy) == 0x23a0' "$CACHE/IOMobileFramebufferABI.h" || { echo "Error: instance size not replaced" >&2; exit 1; }
    echo $ABI > "$CACHE/abi"
  fi
fi
# The allocation layout accessors have to bind in the actual target IOSurface.
IOSURFACE_LAYOUT=0
if python3 -B - "$D/tooling/kc" "$KC_BASE" <<'PYTHON'
from pathlib import Path
from struct import error as StructError
import sys

sys.path.insert(0, sys.argv[1])
try:
    from fileset_kc import Kernelcache
    kc = Kernelcache(Path(sys.argv[2]).read_bytes())
    symbols = kc.symbols(kc.macho('com.apple.iokit.IOSurface'))
except (ImportError, OSError, ValueError, KeyError, StructError):
    sys.exit(1)
defined = [name for name, kind, _, _, value in symbols if kind & 0xef == 0x0f and value]
sys.exit(any(defined.count(name) != 1 for name in (
    '__ZN9IOSurface7isTiledEv', '__ZN9IOSurface13getTileFormatEv', '__ZNK9IOSurface25getCompressionTypeOfPlaneEj',
)))
PYTHON
then
  IOSURFACE_LAYOUT=1
else
  echo "NativeGopDisplay: IOSurface layout accessors unavailable; rejecting unverified layouts for direct scanout" >&2
fi
python3 "$D/tooling/k27/build-native-kext.py" NativeGopDisplay "$P/NativeGopDisplay.cpp" "$P/NativeGOPPresenter.cpp" \
  -I "$CACHE" -D "PIANO_GOP_IOSURFACE_LAYOUT=$IOSURFACE_LAYOUT" -D "NATIVE_GOP_IOMFB_ABI=$(cat "$CACHE/abi")" --obj "${K27_OBJ:-k27-native-obj}"
