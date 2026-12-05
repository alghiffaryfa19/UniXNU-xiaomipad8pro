#!/bin/bash
# Build package/PianoPower (battery and charging: the fuel gauges, the charger PMIC's port state, the audio DSP's charger firmware) as a
# k27 native kext: the host tests first (tests/power_host.cpp: the PMIC RTC readout and its date math (PmicRtc.h, RtcReadout.h), the
# charger PMIC discovery, the charger watchdog's gates, pets and clear (ChargerWdog.h) and the charging enable command's gates, set,
# pulse and register record (ChargerEnable.h) over an SPMI model, the software I2C bus against a bq27z561 model, the MCA codec and charging policy against a
# model of the DSP, and ChargePolicy wired to the codec (ChargeLink.h, piano-power-policy=1) against the same model; tests/policy_host.cpp:
# ChargePolicy.c alone against a firmware and source model; tests/port_events_host.cpp: the USB-C port events' fan-out), then the
# objects in out/native-kexts/PianoPower for tooling/k27/kext/PianoPower.json. Inert without the boot argument piano-power
# (docs/drivers/charging.md).
#   environment: PIANO_K27_TREE (the k27 tree, read only: its compile recipes), K27_OBJ (default k27-native-obj), CC/CXX (host compilers
#                for the tests, default cc/c++)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
P=$D/package/PianoPower
T=$D/out/native-kexts/PianoPower/host-tests; mkdir -p "$T"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$D/package/include" "$P/tests/observe_host.cpp" -o "$T/observe_host"
"$T/observe_host" || { echo "Error: read-only ADSP observation host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$D/package/include" "$P/tests/rpmh_irq_only_host.cpp" -o "$T/rpmh_irq_only_host"
"$T/rpmh_irq_only_host" || { echo "Error: PianoAdsp RSC completion host tests failed" >&2; exit 1; }
# The IPCC receive doorbell as an interrupt (AdspIpcc.h, piano-adsp-irq=1): the handler's drain over a fake RECV_ID
# register (a wake ends the wait at once, a foreign doorbell wakes nobody, 32 per entry, strays/storm and the misses
# fall back to the ladder), the wait's bound and the verdict's truth table.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/common" "$P/tests/adsp_irq_host.cpp" -o "$T/adsp_irq_host"
"$T/adsp_irq_host" || { echo "Error: PianoAdsp IPCC doorbell IRQ host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror "$P/tests/trace_host.cpp" -o "$T/trace_host"
"$T/trace_host" || { echo "Error: ADSP trace decoding host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/pon_history_host.cpp" -o "$T/pon_history_host"
"$T/pon_history_host" > "$T/pon-history-fixture.txt"
tail -1 "$T/pon-history-fixture.txt"
"$D/package/include/tests/run.sh"   # PianoScmLock.h: the secure-call lock around every SCM request and PAS sequence (docs/scm-lock.md)
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/PianoMca.c" -o "$T/PianoMca.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/ChargePolicy.c" -o "$T/ChargePolicy.o"   # the charging policy (charging-policy.md)
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/policy_host.cpp" "$T/ChargePolicy.o" -o "$T/policy_host"
# MiPPS (ChargeMipps.h): the engine against a firmware + adapter model with TEST keys (RFC 4231, every command's timeout, the
# resend, detach/VBUS/service loss, the ID search, fuzz), and its transport through the codec's auxiliary channel (PianoMca.h)
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/ChargeMipps.c" -o "$T/ChargeMipps.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/mipps_host.cpp" "$T/ChargeMipps.o" -o "$T/mipps_host"
"$T/mipps_host" | tail -1 || { echo "Error: PianoPower MiPPS host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/mipps_mca_host.cpp" "$T/ChargeMipps.o" \
  "$T/PianoMca.o" -o "$T/mipps_mca_host"
"$T/mipps_mca_host" | tail -1 || { echo "Error: PianoPower MiPPS transport host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/contract_host.cpp" -o "$T/contract_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/contract_link_host.cpp" \
  "$T/ChargePolicy.o" "$T/PianoMca.o" -o "$T/contract_link_host"
"$T/contract_link_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/pdo_firmware_host.cpp" \
  "$T/ChargePolicy.o" "$T/PianoMca.o" -o "$T/pdo_firmware_host"   # piano-power-pdo-mca: the firmware's source list
"$T/pdo_firmware_host" || { echo "Error: PianoPower firmware PDO list host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/fastcharge_host.cpp" \
  "$T/ChargePolicy.o" "$T/PianoMca.o" -o "$T/fastcharge_host"   # charge/pd1: the buck fast-charge set
"$T/fastcharge_host" || { echo "Error: PianoPower fast-charge host tests failed" >&2; exit 1; }
"$T/contract_host" || { echo "Error: PianoPower contract host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/contract_init_host.cpp" -o "$T/contract_init_host"
"$T/contract_init_host" || { echo "Error: PianoPower cold UCSI host tests failed" >&2; exit 1; }
"$T/policy_host" || { echo "Error: PianoPower charging-policy host tests failed" >&2; exit 1; }
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/QcomQrtr.c" -o "$T/QcomQrtr.o"   # the QMI helpers Servreg.h uses
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$D/package/include" -c "$P/QrtrPorts.c" -o "$T/QrtrPorts.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/QcomGlink.c" -o "$T/QcomGlink.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror "$P/tests/glink_return_host.c" "$T/QcomGlink.o" -o "$T/glink_return_host"
"$T/glink_return_host" || { echo "Error: GLINK receive-return host tests failed" >&2; exit 1; }
RTC_SANITIZERS=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror "${RTC_SANITIZERS[@]}" -I "$P" -I "$D/package/include" "$P/tests/power_host.cpp" "$T/PianoMca.o" "$T/ChargePolicy.o" \
  "$T/QcomQrtr.o" -o "$T/power_host"
"$T/power_host" || { echo "Error: PianoPower host tests failed" >&2; exit 1; }
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/cp_driver_host.cpp" -o "$T/cp_driver_host"   # the SC8541 driver (ChargePump.h)
"$T/cp_driver_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" "$P/tests/cp_driver_host.cpp" -o "$T/cp_driver_host_san"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession.o"   # the pump session
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/cp_session_host.cpp" "$T/ChargePumpSession.o" \
  "$T/ChargePolicy.o" -o "$T/cp_session_host"
"$T/cp_session_host"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession_san.o"
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" -c "$P/ChargePolicy.c" -o "$T/ChargePolicy_san.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -I "$P" -I "$D/package/include" \
  "$P/tests/cp_session_host.cpp" "$T/ChargePumpSession_san.o" "$T/ChargePolicy_san.o" -o "$T/cp_session_host_san"
"$T/cp_session_host_san"
"$T/cp_driver_host_san"
# G3 (P7): the pump session's clean stand-down for a reverse-VBUS source loan (no fault strike, no latch,
# restart refused while the loan is live, charging re-armed on its own afterwards, the 80% hold intact).
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession_loan.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/loan_settle_host.cpp" \
  "$T/ChargePumpSession_loan.o" "$T/ChargePolicy.o" "$T/PianoMca.o" -o "$T/loan_settle_host"
"$T/loan_settle_host"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/battery_host.cpp" -o "$T/battery_host"   # BatteryMap.h (piano-power-ps)
# The orderly shutdown at critical battery (CriticalBattery.h, piano-power-crit): limits, confirmation, band, never on external power
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$P" \
  "$P/tests/critical_host.cpp" -o "$T/critical_host"
"$T/critical_host" || { echo "Error: PianoPower critical battery host tests failed" >&2; exit 1; }
"$T/battery_host" || { echo "Error: PianoPower battery host tests failed" >&2; exit 1; }
bash "$P/tests/run-battery-health-host.sh"
# The DSP client contract (package/include/PianoAdspContract.h): the QRTR port table against the router codec, the health pieces and
# the quiet flag (QrtrPorts.c, AdspHealth.h), the charger codec's "configured", GLINK's late registration (QcomGlink.c).
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/ports_host.cpp" "$T/QrtrPorts.o" "$T/QcomQrtr.o" \
  "$T/PianoMca.o" "$T/QcomGlink.o" -o "$T/ports_host"
"$T/ports_host" || { echo "Error: PianoPower client-contract host tests failed" >&2; exit 1; }
# The USB-C port events' read-only fan-out (PortEvents.c, the contract's "USB-C port events"; PianoDp's D2): registration, delivery,
# and the charger codec's side of the hook.
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -DPIANO_PORT_EVENTS_TEST -I "$D/package/include" -c "$P/PortEvents.c" -o "$T/PortEvents.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/port_events_host.cpp" "$T/PortEvents.o" \
  "$T/PianoMca.o" -o "$T/port_events_host"
"$T/port_events_host" || { echo "Error: PianoPower port-event host tests failed" >&2; exit 1; }
# The USB-C relay (package/include/PianoUsbcContract.h, UsbcRelay.c): the requests a client may send, the queue, the ready transitions,
# whose a received message is, and PianoPower's order of the relay and the charger codec.
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$D/package/include" -c "$P/UsbcRelay.c" -o "$T/UsbcRelay.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/usbc_host.cpp" "$T/UsbcRelay.o" "$T/PianoMca.o" \
  -o "$T/usbc_host"
"$T/usbc_host" || { echo "Error: PianoPower USB-C relay host tests failed" >&2; exit 1; }
# The connector arbiter (package/include/PianoUsbcArbiter.h): epochs, PAN ownership, admission, the live switch store and its dead-man
# timer, the lease word's USB2HOST bit, and the two-holder model over every ordering of the dock sequences.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" -I "$D/package/include" "$P/tests/arbiter_host.cpp" -o "$T/arbiter_host"
"$T/arbiter_host" || { echo "Error: PianoPower USB-C arbiter host tests failed" >&2; exit 1; }
# wake-on-plug (WakeOnPlug.h, machdep.piano_power_wake_on_plug; owner UX 2026-12-01): the gate, the attach edges (never a
# detach), the asleep no (the wake mask unchanged there), the display and cover rules, the connector plan's consumer edge,
# and the 10 s bound for a flapping cable.
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/wake_on_plug_host.cpp" -o "$T/wake_on_plug_host"
"$T/wake_on_plug_host" || { echo "Error: PianoPower wake-on-plug host tests failed" >&2; exit 1; }
# The kernel's calendar uses the same arithmetic: k27 0060 adds PmicRtc.h unchanged as osfmk/arm64/piano_rtc.h.
for p in "$D"/patches/k27/0060-*.patch; do
  [ -f "$p" ] || continue
  awk '/^\+\+\+ b\/osfmk\/arm64\/piano_rtc.h/{f=1;next} f&&/^@@/{next} f&&/^(diff --git|-- $)/{f=0} f{sub(/^\+/,"");print}' "$p" \
    | cmp -s - "$P/PmicRtc.h" || { echo "Error: $(basename "$p")'s osfmk/arm64/piano_rtc.h is not package/PianoPower/PmicRtc.h" >&2; exit 1; }
done
# MiPPS's key file (ChargeMipps.h; the seeds and keys: third-party protocol material, NEVER in this repository): private/charging/
# mipps-keys.bin (PIANO_POWER_MIPPS_KEYS; PIANO_POWER_MIPPS=0 builds without it) is pinned as a PRIVATE file (firmware.py stage with a
# bare FILE: size and SHA-256 taken here, never printed) and staged in out/firmware/PianoPower/ for the ESP builders; the kext reads it
# at run time through <PianoFirmware.h>. Without the file the kext has no pin and MiPPS stays off (5 A pump budget), logged.
O=$D/out/native-kexts/PianoPower
mkdir -p "$O/gen"
MIPPS_KEYS=${PIANO_POWER_MIPPS_KEYS:-$D/private/charging/mipps-keys.bin}
MIPPS_SRC=()
# PIANO_POWER_MIPPS=require (a daily build whose profile carries piano-power-mipps=1): no key file is an error, not a silent MiPPS-off
# kext. A git worktree has no private/ of its own: point PIANO_POWER_MIPPS_KEYS at the main checkout's (11-30: the
# installed combined11/12 kexts were built this way without it, so piano-power-mipps=1 did nothing on the installed system).
if [ ! -f "$MIPPS_KEYS" ] && [ "${PIANO_POWER_MIPPS:-1}" != 0 ]; then
  MAIN_KEYS=$(cd "$D" && git rev-parse --path-format=absolute --git-common-dir 2>/dev/null | sed 's#/\.git$##')/private/charging/mipps-keys.bin
  [ -f "$MAIN_KEYS" ] && [ "$MAIN_KEYS" != "$MIPPS_KEYS" ] &&
    echo "PianoPower: WARNING: this worktree has no MiPPS key file; the main checkout has one: PIANO_POWER_MIPPS_KEYS=$MAIN_KEYS" >&2
  if [ "${PIANO_POWER_MIPPS:-1}" = require ]; then
    echo "Error: PIANO_POWER_MIPPS=require and no key file at $MIPPS_KEYS (set PIANO_POWER_MIPPS_KEYS)" >&2; exit 1
  fi
fi
if [ "${PIANO_POWER_MIPPS:-1}" != 0 ] && [ -f "$MIPPS_KEYS" ]; then
  rm -rf "${O:?}/mipps"; mkdir -p "$O/mipps"
  cp "$MIPPS_KEYS" "$O/mipps/mipps-keys.bin"; chmod 600 "$O/mipps/mipps-keys.bin"
  python3 "$D/tooling/persist/firmware.py" stage --kext PianoPower --header "$O/gen/PianoPowerFirmwarePins.h" \
    --source "$O/gen/PianoPowerFirmware.c" "$O/mipps/mipps-keys.bin"
  rm -rf "${O:?}/mipps"
  printf '#pragma once\n#define PIANO_POWER_MIPPS_FILE 1\n' > "$O/gen/PianoPowerMippsFile.h"
  MIPPS_SRC=("$D/package/common/PianoFirmware.cpp" "$D/package/common/PianoFirmwareCore.c" "$D/package/common/PianoFirmwareZlib.c" \
             "$O/gen/PianoPowerFirmware.c" -I "$D/package/common")
  echo "PianoPower: MiPPS's private key file pinned and staged (private: this unit's kext, never published)" >&2
else
  printf '#pragma once\n#define PIANO_POWER_MIPPS_FILE 0\n' > "$O/gen/PianoPowerMippsFile.h"
  rm -f "$D/out/firmware/PianoPower/mipps-keys.bin"
  echo "PianoPower: no MiPPS key file ($(basename "$MIPPS_KEYS")): built without it (MiPPS off, 5 A pump budget)" >&2
fi
image_flags=()
case ${PIANO_CHARGE_IMAGE:-} in
  buck) image_flags=(-D PIANO_CHARGE_IMAGE_BUCK) ;;
  pump) image_flags=(-D PIANO_CHARGE_IMAGE_PUMP) ;;
  '') ;;
  *) echo 'Expected PIANO_CHARGE_IMAGE=buck or pump' >&2; exit 2 ;;
esac
python3 "$D/tooling/k27/build-native-kext.py" PianoPower "$P/PianoPower.cpp" "$P/PianoAdsp.cpp" "$P/PianoBattery.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  "$P/PianoMca.c" "$P/ChargePolicy.c" "$P/ChargePumpSession.c" "$P/PianoQrtr.c" "$P/PianoAdspFirmware.c" "$P/QcomSmem.c" "$P/QcomSmp2p.c" "$P/QcomGlink.c" "$P/QcomQmp.c" \
  "$P/QcomRpmh.c" "$P/QcomMdt.c" "$P/QcomQrtr.c" "$P/QrtrPorts.c" "$P/PortEvents.c" "$P/FatVolume.c" "$P/Sm8750Scm.c" "$P/UsbcRelay.c" \
  "$P/PianoUsbcRelay.cpp" "$P/ChargeMipps.c" ${MIPPS_SRC[@]+"${MIPPS_SRC[@]}"} \
  ${image_flags[@]+"${image_flags[@]}"} -I "$P" -I "$D/package/common" -I "$O/gen" --obj "${K27_OBJ:-k27-native-obj}"
# The imports the KC resolves from the libraries PianoPower.json names: NativeUfs's partition reads, PianoA830's DRV-2 and secure-call
# lock words (package/include/PianoScmLock.h, docs/scm-lock.md) and its optional LLCC audit gate.
# The kernel must define the remaining imports.
. "$D/tooling/k27/kext-inputs.sh"
KERNEL=${K27_KERNEL:-$K27_KEXT_TREE/out/k27/kernel-k27-0059-native.macho}
[ ! -f "$KERNEL" ] || python3 "$D/tooling/k27/check-kext-imports.py" "$D/out/native-kexts/PianoPower/objects.json" "$KERNEL" --library-prefix _piano_log_verbose \
  --library-prefix _native_ufs_part_ --library-prefix _sm8750_rpmh_drv2_owner --library-prefix _sm8750_scm_owner \
  --library-prefix _piano_spmi_words --library-prefix _piano_rsc_irq_ --library-prefix _piano_a830_llcc_audit_wait \
  --library-prefix _piano_a830_llcc_island4_run --library-prefix _Sm8750CmdDbCopy --library-prefix _Sm8750CmdDbBcm \
  --library-prefix _Sm8750BcmCommand --library-prefix _Sm8750RpmhAdspIcc | cut -c1-160 >&2
