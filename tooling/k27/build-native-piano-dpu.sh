#!/bin/bash
# Build package/PianoDpu (the display processor; level 1: a read-only survey of what the boot stages left driving the panel: pipes,
# CTL paths, layer mixers, DSPP colour blocks, DSC, INTF and DSI timing, the DPU's SMMU route, the refresh measured from the INTF frame
# counters; B1b's zero-copy flips in DpuFlip.cpp at piano-dpu=2; and the opt-in writing slices B1c refresh, B1d Night Light, B1e panel
# sleep in DpuSlices.cpp) as a k27 native kext: the host tests first (tests/dpu_host.cpp: the clock gate and what is and is never
# loaded, the decoders, the path and flip verdicts on a modelled boot-loader state, the SMMU scan and the page-table walk;
# tests/dpu_flip_host.cpp: B1b; tests/dpu_refresh_host.cpp, dpu_pcc_host.cpp, dpu_panel_host.cpp: the slices' sequences on a timed
# register model), then the objects in out/native-kexts/PianoDpu for tooling/k27/kext/PianoDpu.json.
# Inert without the boot argument piano-dpu (docs/drivers/dpu.md).
#   environment: PIANO_K27_TREE (the k27 tree, read only: its compile recipes), K27_OBJ (default k27-native-obj), CXX (host compiler
#                for the tests, default c++), K27_KERNEL (for the import check; skipped when absent),
#                KC_BASE (the base collection with IOSurface, default $PIANO_K27_TREE/out/kc/kc27.bin)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/kext-inputs.sh"; K=$K27_KEXT_TREE
P=$D/package/PianoDpu; O=$D/out/native-kexts/PianoDpu; G=$O/gen
mkdir -p "$O/host-tests" "$G"
# The panel tables (data/panel, DpuPanel.h's replay and PPS): the tool's self-test, then the data as pinned
# (a changed or truncated table stops the build), then the header DpuDsc.h includes.
python3 "$D/tooling/panel/panel-tables.py" --self-test
python3 "$D/tooling/panel/panel-tables.py" check "$D/data/panel" || { echo "Error: data/panel does not match its MANIFEST" >&2; exit 1; }
python3 "$D/tooling/panel/panel-tables.py" header "$D/data/panel" "$G/PanelTables.h"
# dpu_mode_switch_host exercises the runtime transaction on the register model.
for test in "$P"/tests/*_host.cpp; do
  name=$(basename "$test" .cpp)
  sources=("$test")
  if [ "$name" = dpu_dp_scanout_host ]; then sources+=("$P/DpuDpScanout.cpp"); fi
  "${CXX:-c++}" -std=c++20 -O1 -g -Wall -Wextra -Werror -pthread \
    -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer \
    -I "$P" -I "$G" "${sources[@]}" -o "$O/host-tests/$name"
  "$O/host-tests/$name" || { echo "Error: PianoDpu $name failed" >&2; exit 1; }
done
# Bind the optional accessor only when the target IOSurface supplies a unique definition.
IOSURFACE_CACHE_MODE=0
if python3 -B - "$D/tooling/kc" "${KC_BASE:-$K/out/kc/kc27.bin}" <<'PY'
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
matches = [name for name, kind, _, _, _ in symbols
           if name == '__ZNK9IOSurface12getCacheModeEv' and kind & 0xee == 0x0e]
sys.exit(len(matches) != 1)
PY
then
  IOSURFACE_CACHE_MODE=1
else
  echo "PianoDpu: IOSurface cache-mode accessor unavailable; M2 will require full cleans" >&2
fi
python3 "$D/tooling/k27/build-native-kext.py" PianoDpu "$P/PianoDpu.cpp" "$P/DpuFlip.cpp" "$P/DpuSlices.cpp" "$P/DpuSnapshot.cpp" \
  "$P/DpuDpScanout.cpp" "$P/DpuDpKernel.cpp" "$D/tooling/k27/NativeKextGlue.cpp" -I "$P" -I "$G" \
  -D "PIANO_DPU_IOSURFACE_CACHE_MODE=$IOSURFACE_CACHE_MODE" --obj "${K27_OBJ:-k27-native-obj}"
KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-0059-native.macho}
# The AHB lock and RPMh helpers come from PianoA830, a library of PianoDpu.json.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _sm8750_gcc_vote_owner \
  --library-prefix _Sm8750CmdDbCopy --library-prefix _Sm8750CmdDbBcm --library-prefix _Sm8750BcmCommand --library-prefix _Sm8750RpmhWriteActive \
  --library-prefix _native_adreno_display_lease_current --library-prefix _Sm8750CmdDbArc --library-prefix _Sm8750RpmhReadActive \
  --library-prefix _adreno830_dcvs_display_bound --library-prefix _adreno830_dcvs_display_activity \
  --library-prefix __ZNK9IOSurface12getCacheModeEv --library-prefix __ZNK9IOSurface13getUnlockSeedEv \
  --library-prefix __ZNK9IOSurface19getMemoryDescriptorEv \
  | cut -c1-160 >&2
