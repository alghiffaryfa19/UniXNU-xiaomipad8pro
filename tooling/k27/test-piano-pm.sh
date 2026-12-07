#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host test of k27 0061/0062's decisions (tooling/k27/piano-pm/piano_pm_policy.h: the idle state choice with its domains and
# latency holds, the PSCI and LLCC verdicts, the wake sources, the Type-C address, the wake calendar) and of 0064's
# (piano_s2idle_policy.h: the LLCC island read only at an ss3 decision, a driver's cancel of the suspend in progress), with and
# without the sanitizers, and the check that patches/k27/0061+0062 and 0064 add those headers byte for byte under osfmk/arm64/.
# k27 0082 (piano_sleep_next_policy.h: machdep.piano_sleep_max_next's one-shot arm, take, clear, drop and bounds, and the
# suspend's limit, piano-sleep-max's as before when nothing is armed) the same way.
# k27 0086 (piano_rpmh_sleep_policy.h: the owner-registered DRV2 sleep / wake table and its order in the two sets, every refusal
# of the gate, the flush on a model of DRV2's registers, ss3 only after a flush, both sets disarmed after the wake) the same way.
# k27 0088 (piano_sleep_sched_policy.h: macOS's scheduled wakes as the suspend's timer, their kinds, the stale / used-up rules,
# the battery check, 0062 / 0082's timer unchanged when first or alone) the same way;
# k27 0087 changes the rpmh header (the wake set's commands ask for a response).
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-pm.XXXXXX")
trap 'rm -rf -- "$T"' EXIT
S=$D/tooling/k27/piano-pm
for t in test_piano_pm_policy test_piano_s2idle_policy test_piano_sleep_next_policy test_piano_rpmh_sleep_policy \
    test_piano_sleep_sched_policy; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O2 -I "$S" "$S/$t.c" -o "$T/$t"
  "$T/$t"
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all -I "$S" \
    "$S/$t.c" -o "$T/${t}_san"
  "$T/${t}_san"
done
# (0062 adds the stray-SPI mask to 0061's header; 0086 adds piano_rpmh_sleep_policy.h, 0087 changes it: applied in order)
for pair in 0061,0062:piano_pm_policy.h 0064:piano_s2idle_policy.h 0082:piano_sleep_next_policy.h 0086,0087:piano_rpmh_sleep_policy.h \
    0088:piano_sleep_sched_policy.h; do
  patches=()
  for n in $(echo "${pair%%:*}" | tr , ' '); do patches+=("$D"/patches/k27/"$n"-*.patch); done
  python3 "$D/tooling/k27/check-policy-header.py" "osfmk/arm64/${pair#*:}" "$S/${pair#*:}" "${patches[@]}"
done
# --kext: package/include/PianoPowerContract.h compiled as a kext (the k27 objects' recipe, -Werror), and with K27_KERNEL set
# (a 0062 kernel) its imports resolved against that kernel.
if [ "${1:-}" = --kext ]; then
  if ! python3 "$D/tooling/k27/build-native-kext.py" PianoPowerContractCheck "$S/contract_check.cpp" --out "$T/contract-check" \
      > "$T/contract-check.log" 2>&1; then
    cat "$T/contract-check.log" >&2
    exit 1
  fi
  grep -v -e CCC_OVERRIDE -e 'Adding argument' "$T/contract-check.log" || true
  [ -f "$T/contract-check/contract_check.o" ] || { echo "test-piano-pm: PianoPowerContract.h does not compile as a kext" >&2; exit 1; }
  if [ -n "${K27_KERNEL:-}" ]; then
    python3 -c 'import json, sys; print(json.dumps(sys.argv[1:]))' "$T/contract-check/contract_check.o" > "$T/contract-check/objects.json"
    python3 "$D/tooling/k27/check-kext-imports.py" "$T/contract-check/objects.json" "$K27_KERNEL"
  fi
fi
