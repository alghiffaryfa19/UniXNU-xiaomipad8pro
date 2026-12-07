#!/bin/bash
# Build package/PianoSensors (the ADSP sensor hub: level 1 a read-only survey, level 2 the FastRPC reverse file service from the
# owner's sensor pack on the ESP, level 3 the SNS client's SUID lookups and attributes, level 4 the light and accelerometer streams
# over PianoAuto's AutoStream/AutoLight) as a k27 native kext: the host tests first (tests/run-host-tests.py: the protocol codecs, the
# guard, the policies, the client and the streams against a simulated hub, the pack loader on an mtools FAT32 image, the kernel's
# no-FP/no-libc compile; then PianoAuto's, whose stream code is linked in), the copies checked against their originals, then the
# objects in out/native-kexts/PianoSensors for tooling/k27/kext/PianoSensors.json. Inert without the boot argument piano-sensors
# (docs/drivers/sensors.md). No pack, registry or vendor files are in the build. At runtime PianoSensors reads a pack from the addon
# or ESP and, with piano-sensors-persist=1, preloads the registry using the read-only NativeUfs partition API.
#   environment: PIANO_K27_TREE (the k27 tree, read only: its compile recipes), K27_OBJ (default k27-native-obj), CC (host compiler
#                for the tests, default cc), K27_KERNEL (for the import check; skipped when absent)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
. "$D/tooling/k27/kext-inputs.sh"; K=$K27_KEXT_TREE
P=$D/package/PianoSensors; O=$D/out/native-kexts/PianoSensors
mkdir -p "$O"
python3 "$P/tests/run-host-tests.py" > "$O/host-tests.log" 2>&1 \
  || { tail -20 "$O/host-tests.log" >&2; echo "Error: PianoSensors host tests failed" >&2; exit 1; }
tail -1 "$O/host-tests.log"
python3 "$D/package/PianoAuto/tests/run-host-tests.py" --only c --only kernel > "$O/host-tests-auto.log" 2>&1 \
  || { tail -20 "$O/host-tests-auto.log" >&2; echo "Error: PianoAuto host tests failed" >&2; exit 1; }
tail -1 "$O/host-tests-auto.log"
# The copies stay byte for byte their originals (but for their provenance lines), which their owners never have to change.
for f in FatVolume.c FatVolume.h; do
  diff <(tail -n +4 "$P/$f") <(tail -n +2 "$D/package/PianoPower/$f") > /dev/null \
    || { echo "Error: package/PianoSensors/$f has drifted from package/PianoPower/$f" >&2; exit 1; }
done
diff <(tail -n +4 "$P/SmmuStream.h" | sed 's/namespace pianosensors/namespace pianousb/') <(tail -n +2 "$D/package/PianoDwc3/SmmuStream.h") \
  > /dev/null || { echo "Error: package/PianoSensors/SmmuStream.h has drifted from package/PianoDwc3/SmmuStream.h" >&2; exit 1; }
python3 "$D/tooling/k27/build-native-kext.py" PianoSensors "$P/PianoSensors.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$P/SensorsRpc.c" "$P/SensorsArena.c" "$P/SensorsPack.c" "$P/SensorsSsc.c" "$P/SensorsPb.c" "$P/SensorsClient.c" "$P/SensorsGuard.c" \
  "$P/SensorsPolicy.c" "$P/SensorsFixed.c" "$P/SensorsOrient.c" "$P/SensorsLoad.c" "$P/FatVolume.c" "$P/SensorsStream.c" "$P/SensorsAddon.c" \
  "$P/SensorsExtra.c" \
  "$D/package/PianoAuto/AutoStream.c" "$D/package/PianoAuto/AutoLight.c" -I "$P" -I "$D/package/PianoAuto" \
  --obj "${K27_OBJ:-k27-native-obj}"
# Leave room on the 16 KiB thread stack for the storage and kernel frames below the optional ext4 preload.
python3 "$D/tooling/k27/check-kext-stack.py" "$O/PianoSensors.o" __ZN12PianoSensors3runEv --max 10240 --brief >&2
KERNEL=${K27_KERNEL:-$K/out/k27/kernel-k27-0059-native.macho}
# PianoPower's client contract (PianoAdspContract.h) and NativeUfs's partition reader come from those kexts (libraries in
# PianoSensors.json, both linked before PianoSensors in configs/k27-native-kexts.txt), resolved by the KC link.
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$O/objects.json" "$KERNEL" --library-prefix _piano_adsp_ \
  --library-prefix _piano_qrtr_ --library-prefix _native_ufs_part_ | cut -c1-160 >&2
