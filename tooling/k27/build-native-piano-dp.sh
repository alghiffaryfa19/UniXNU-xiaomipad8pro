#!/bin/bash
# Build PianoDp (USB-C DisplayPort Alt Mode, B8) for k27. Run the full sanitized
# host suite and check the read-only survey sources before the native object build
# and import check. The service is inert without piano-dp (docs/drivers/displayport.md).
# The DPU's and the USB side's facts and survey pieces are included, not copied (package/PianoDpu, package/PianoUsbHost, package/PianoDwc3).
#   environment: PIANO_K27_TREE (the k27 tree, read only: its compile recipes), K27_OBJ (default k27-native-obj), CXX (host compiler
#                for the tests, default c++), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
P=$D/package/PianoDp; O=$D/out/native-kexts/PianoDp
INC=(-I "$P" -I "$D/package/PianoDpu" -I "$D/package/PianoUsbHost" -I "$D/package/PianoDwc3" -I "$D/package/PianoPower")
("$P/tests/run-dp-host.sh")
# The survey still has only loads. The opt-in provider owns the write helpers.
if grep -nE '"str|volatile[^;]*\*[^;]*[^=!<>]=[^=]' "$P/DpHw.h" "$P/DpSurvey.h" "$P/DpPort.h" "$P/DpFake.h"; then
  echo "Error: a portable header has a store" >&2; exit 1
fi
if grep -nE '"str|wr32|volatile[^;]*\*[^;]*[^=!<>]=[^=]' "$P/PianoDp.cpp"; then
  echo "Error: PianoDp.cpp has a store helper" >&2; exit 1
fi
. "$D/tooling/k27/kext-inputs.sh"; K=$K27_KEXT_TREE
python3 "$D/tooling/dp/dp-phy-tables.py" header "$D/data/dp" "$O/DpQmpTables.h"
python3 "$D/tooling/k27/build-native-kext.py" PianoDp "$P/PianoDp.cpp" "$P/DpAuxEngine.cpp" "$P/DpComboPhy.cpp" \
  "$P/DpSm8750.cpp" "$P/DpSm8750Kernel.cpp" "$D/tooling/k27/NativeKextGlue.cpp" "${INC[@]}" -I "$O" \
  --obj "${K27_OBJ:-k27-native-obj}"
KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-0059-native.macho}
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" \
  --library-prefix _piano_port_ --library-prefix _piano_adsp_ --library-prefix _piano_usbc_dp_observation \
  --library-prefix _piano_usbc_combo_lease --library-prefix _piano_usbc_plan --library-prefix _piano_usbc_policy \
  --library-prefix _sm8750_gcc_vote_owner --library-prefix _piano_spmi_words --library-prefix _piano_mm_votes \
  --library-prefix _Sm8750CmdDbCopy --library-prefix _Sm8750CmdDbArc --library-prefix _Sm8750RpmhArcLevel \
  --library-prefix _Sm8750RpmhReadActive --library-prefix _Sm8750RpmhWriteActive | cut -c1-200 >&2
