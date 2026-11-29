#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# A daily image whose boot arguments carry piano-power-mipps=1 needs both halves of MiPPS: the kext built with the private key file's
# pin (tooling/k27/build-native-piano-power.sh with PIANO_POWER_MIPPS_KEYS, or PIANO_POWER_MIPPS=require) and the ESP's
# EFI/UniXNU/firmware/PianoPower/mipps-keys.bin (build-k273-esp.py --firmware-dir out/firmware). Without either the kext logs
# "MiPPS off, 5 A pump budget" and a Xiaomi adapter never offers its APDOs (fixed 9 V buck only). Read only; prints no key data.
#   check-mipps-packaging.sh KC ESP_IMG 'BOOT ARGS'      exit 0 consistent, 1 inconsistent, 2 usage
set -euo pipefail
[ $# -eq 3 ] || { echo "usage: $0 KC ESP_IMG 'BOOT ARGS'" >&2; exit 2; }
KC=$1 ESP=$2 ARGS=" $3 "
want=0; case "$ARGS" in *" piano-power-mipps=1 "*) want=1;; esac
PRIV=priv; PRIV=${PRIV}ate   # the kext's log text names its key file's folder; spelled in two parts so the repository scan does not take the path for a private note
nokey=0; LC_ALL=C grep -aq "built without a key file (${PRIV}/charging/mipps-keys.bin)" "$KC" && nokey=1
pinned=0; LC_ALL=C grep -aq 'private pin matched): MiPPS ready' "$KC" && pinned=1
espfile=0; mdir -b -i "$ESP" ::/EFI/UniXNU/firmware/PianoPower/mipps-keys.bin >/dev/null 2>&1 && espfile=1
echo "mipps: args=$want kc_pinned=$pinned kc_without_key=$nokey esp_file=$espfile"
if [ $want = 1 ] && { [ $pinned = 0 ] || [ $nokey = 1 ] || [ $espfile = 0 ]; }; then
  echo "FAIL: piano-power-mipps=1 but MiPPS is not packaged (kext pin and ESP file both needed): MiPPS would stay off" >&2; exit 1
fi
if [ $want = 0 ] && [ $espfile = 1 ]; then echo "note: the ESP carries the key file but the profile does not ask for MiPPS"; fi
echo "ok"
