#!/bin/bash
# Build package/PianoIR (piano's IR transmitter on QUP2 SE7 "SE15": the MOSI line GPIO29 is the LED; level 1 the only level - a
# survey plus the GENI transmitter with one user-client send; docs/drivers/ir.md) as a k27 native kext. Steps:
#   1 host tests: tests/ir_host.cpp (the waveform, the segment splitter, the transmit validation, the bus facts, the NEC golden
#     frame, and the TX sequence over a mocked SE register file: FIFO PIO with IF_DISABLE=1, no DMA register armed, the
#     bounded timeout) with GeniSpi.c linked in, and tests/enc_host.c (the NEC/RC5/SIRC encoders), both under ASan and UBSan
#   1b tests/setpower_host.cpp: PianoIR.cpp verbatim against tests/hostkit (a mocked GCC map) - setPowerState
#     with the map absent touches no bus (the ab-0449 abort) and with the map present brings it up
#   1c tests/gpi_host.cpp: PianoIR.cpp verbatim against tests/hostkit plus a simulated gpi_dma2 engine - the
#     mock-GPI full sequence (ANALYSIS-GPI §9 groups 4-5): red survey -> zero-MMIO refusal, bring-up with
#     IF_DISABLE=1 over the 0x436 bypass, the exact §5 TRE words with no FIFO/M_CMD0/SE-DMA write, two sends
#     completing with mode 2, the missing-event bounded timeout with the clean teardown
#   2 store guard: the portable headers (IrWave.h, IrValidate.h, IrBus.h, PianoIrMsg.h, IrEncoders.h) hold no store of their own
#   2b TX-mode gate (TX-RESET 2026-12-01): PianoIR.cpp's send path is FIFO PIO - no SE DMA master armed, no SMMU bypass
#     applied, no DMA buffer allocated - and PianoTouch's GeniSpi.c is still its pinned unchanged copy
#   3 build-native-kext.py PianoIR: PianoIR.cpp with package/PianoTouch/GeniSpi.c REUSED UNCHANGED (compiled in) and the glue
#   4 check-kext-imports.py when the kernel the KC links is present (the GCC lock word comes from PianoA830)
#   5 check-kext-sysctls.py: machdep.piano_ir_state is a runtime OID, never a static SYSCTL_* macro
#   5b check-pianoir-setpower.py: every GCC-map touch in setPowerState gGcc-guarded (the ab-0449 kOn abort)
#   6 check-native-kexts.py on the resolved descriptor (out/k27/kext/PianoIR.json)
#   7 on macOS: compile the CLI (tooling/native/piano-ir) as a build check
# Inert without the boot argument piano-ir (default 0 everywhere; no profile sets it).
#   environment: PIANO_K27_TREE (the k27 tree, read only: its compile recipes), K27_OBJ (default k27-native-obj), CXX/CC (host
#                compilers for the tests and the tool), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/kext-inputs.sh"; K=$K27_KEXT_TREE
P=$D/package/PianoIR; O=$D/out/native-kexts/PianoIR
INC=(-I "$P" -I "$D/package/PianoTouch" -I "$D/package/PianoDwc3" -I "$D/package/include")
mkdir -p "$O/host-tests" "$D/out/k27/kext"
HOST_FLAGS=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CC:-cc}" -std=c11 "${HOST_FLAGS[@]}" -I "$P" -c "$D/package/PianoTouch/GeniSpi.c" -o "$O/host-tests/geni_spi.host.o"
"${CXX:-c++}" -std=c++20 "${HOST_FLAGS[@]}" "${INC[@]}" "$P/tests/ir_host.cpp" "$O/host-tests/geni_spi.host.o" -o "$O/host-tests/ir_host"
"$O/host-tests/ir_host"
"${CC:-cc}" -std=c11 "${HOST_FLAGS[@]}" -I "$P" "$P/tests/enc_host.c" -o "$O/host-tests/enc_host"
"$O/host-tests/enc_host"
# 1b PianoIR.cpp's setPowerState against a mocked map (hostkit/): kOn before run() maps touches no bus - the
#    ab-0449 abort (rd32(0 + kGccVote)) faults on the host when the guard is gone. PianoIR.cpp compiled
#    verbatim; its unused-parameter warnings belong to the kernel recipe, not the host flags.
"${CXX:-c++}" -std=c++20 "${HOST_FLAGS[@]}" -I "$P/tests/hostkit" "${INC[@]}" "$P/tests/setpower_host.cpp" \
  "$O/host-tests/geni_spi.host.o" -o "$O/host-tests/setpower_host"
"$O/host-tests/setpower_host"
# 1c the mock-GPI sequence: PianoIR.cpp verbatim + the simulated engine (its IODelay is a real usleep, so the
#    kext's bounded polls span the simulator's ticks)
"${CXX:-c++}" -std=c++20 "${HOST_FLAGS[@]}" -I "$P/tests/hostkit" "${INC[@]}" "$P/tests/gpi_host.cpp" \
  "$O/host-tests/geni_spi.host.o" -o "$O/host-tests/gpi_host"
"$O/host-tests/gpi_host" 2> >(grep -v '^PianoIR:' >&2)
if grep -nE '"str|volatile[^;]*\*[^;]*[^=!<>]=[^=]' "$P/IrWave.h" "$P/IrValidate.h" "$P/IrBus.h" "$P/PianoIrMsg.h" "$P/IrEncoders.h" "$P/GpiDma.h"; then
  echo "Error: a portable header has a store" >&2; exit 1
fi
# 2b the transmit modes (TX-RESET 2026-12-01, then ANALYSIS-GPI 2026-12-01): FIFO PIO for FIFO-capable engines, GPI DMA
#    through gpiUp/gpiTransmit for the FIFO-disabled SE15. The SE-internal DMA master is never armed (use_dma stays 0);
#    the only SMMU write is gpiUp's 0x436 bypass (the engine's own fetch stream) - the wrapper's 0x423 stays read only;
#    no M_CMD0, FIFO window, watermark or SE-DMA register is ever touched from PianoIR.cpp (those live only in GeniSpi.c's
#    FIFO path, which a FIFO-disabled engine never reaches). GeniSpi.c stays PianoTouch's pinned copy (UPSTREAM).
if grep -nE 'use_dma *= *1|surveySmmu\(true\)|applySmmuStream\(p, kQup2Stream|SE_GENI_M_CMD0|SE_GENI_TX_FIFOn|TX_WATERMARK_REG|RFR_WATERMARK|SE_DMA_' "$P/PianoIR.cpp"; then
  echo "Error: PianoIR.cpp touches a wedge vector (SE DMA master, 0x423 bypass, M_CMD0/FIFO-window/SE-DMA register)" >&2; exit 1
fi
if ! grep -qE 'applySmmuStream\(p, kGpi2Stream' "$P/PianoIR.cpp"; then
  echo "Error: PianoIR.cpp's only SMMU apply must be the 0x436 fetch-stream bypass" >&2; exit 1
fi
GENI_SPI_SHA=$(shasum -a 256 "$D/package/PianoTouch/GeniSpi.c" | cut -d' ' -f1)
if [ "$GENI_SPI_SHA" != f9372506718763ee71eec80230bc2ef08ac65543ca20f208a54e5388b7ca4e2c ]; then
  echo "Error: PianoTouch's GeniSpi.c changed (sha256 $GENI_SPI_SHA, pinned in package/PianoIR/UPSTREAM)" >&2; exit 1
fi
if [ "$(uname)" = Darwin ]; then
  "${CC:-cc}" -O2 -Wall -Wextra -Werror -I "$P" -framework IOKit -framework CoreFoundation \
    "$D/tooling/native/piano-ir/piano-ir.c" -o "$O/host-tests/piano-ir" \
    || { echo "Error: tooling/native/piano-ir does not build" >&2; exit 1; }
fi
python3 "$D/tooling/k27/build-native-kext.py" PianoIR "$P/PianoIR.cpp" "$D/package/PianoTouch/GeniSpi.c" \
  "$D/tooling/k27/NativeKextGlue.cpp" "${INC[@]}" --obj "${K27_OBJ:-k27-native-obj}" >&2
KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-0059-native.macho}
if [ -f "$KERNEL" ] || [ -n "${K27_KERNEL:-}" ]; then
  python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _sm8750_gcc_vote_owner | cut -c1-160 >&2
else
  echo "PianoIR: kernel Mach-O missing; import check skipped" >&2
fi
python3 "$D/tooling/k27/check-kext-sysctls.py" "$D" >&2
# 5b setPowerState audit: every GCC-map touch in setPowerState gGcc-guarded (the ab-0449 kOn abort, ANALYSIS.md
#    host-checks/20261201-pianoir); the same script FAILs on the shipped KC's PianoIR entry (a MH_FILESET input).
python3 "$D/tooling/k27/check-pianoir-setpower.py" "$O/PianoIR.o" >&2
# 5c stack-frame budget (ANALYSIS-5, run-c174dp-2014): externalMethod + transmit previously pushed 9664 B onto
#    XNU's 16 KiB kernel stack (4112 B PianoIrTxIn + 4124 B IrStream). Enforce <= 2048 B on both entry points.
for entry in \
  __ZN9PianoIrUc14externalMethodEjP25IOExternalMethodArgumentsP24IOExternalMethodDispatchP8OSObjectPv \
  __ZN7PianoIR3runEv \
  __ZN12_GLOBAL__N_15gpiUpEv; do
  python3 "$D/tooling/k27/check-kext-stack.py" "$O/PianoIR.o" "$entry" --max 2048 --brief >&2
done
sed "s#@OUT@#$D/out#" "$D/tooling/k27/kext/PianoIR.json" > "$D/out/k27/kext/PianoIR.json"
python3 "$D/tooling/k27/check-native-kexts.py" "$D" "$D/out/k27/kext/PianoIR.json" >&2
echo "$D/out/k27/kext/PianoIR.json"
