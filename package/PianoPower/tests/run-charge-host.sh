#!/bin/bash
# Portable policy, wire/contract, gauge bus and battery regression tests.
set -euo pipefail

D=$(cd "$(dirname "$0")/../../.." && pwd)
# shellcheck source=scripts/ci/host-test-jobs.sh
source "$D/scripts/ci/host-test-jobs.sh"
P=$D/package/PianoPower
T=$(mktemp -d "${TMPDIR:-/tmp}/piano-charge-host.XXXXXXXX")
trap 'rm -rf -- "$T"' EXIT
for f in PianoMca ChargePolicy; do
  "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -c "$P/$f.c" -o "$T/$f.o"
done

san=(-g '-fsanitize=address,undefined' -fno-sanitize-recover=all)

compile_and_run() {
  local test=$1
  shift
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -I "$P" "$P/tests/${test%_san}.cpp" "$@" -o "$T/$test"
  "$T/$test"
}

run_charge_test() {
  case $1 in
    contract_link_host|pdo_firmware_host|fastcharge_host|log_quiet_host)
      compile_and_run "$1" -I "$D/package/include" "$T/ChargePolicy.o" "$T/PianoMca.o"
      ;;
    power_buck_health_stress_host)
      (cd "$P/tests" && compile_and_run "$1" -I "$D/package/include" "$T/ChargePolicy.o" "$T/PianoMca.o")
      ;;
    policy_host)
      compile_and_run "$1" "$T/ChargePolicy.o"
      ;;
    power_host_san)
      local f
      for f in PianoMca ChargePolicy QcomQrtr; do
        "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -c "$P/$f.c" -o "$T/${f}_power.o"
      done
      compile_and_run "$1" "${san[@]}" -I "$D/package/include" "$T/PianoMca_power.o" "$T/ChargePolicy_power.o" "$T/QcomQrtr_power.o"
      ;;
    cp_driver_host_san)
      compile_and_run "$1" "${san[@]}"
      ;;
    cp_session_host|charge_parity_host)
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/${1}_session.o"
      compile_and_run "$1" -I "$D/package/include" "$T/${1}_session.o" "$T/ChargePolicy.o" || return
      if [[ "$1" == charge_parity_host && -n "${PIANO_ANDROID_CHARGE_CAPTURE:-}" ]]; then
        python3 "$P/tests/replay-android-charge.py" "$PIANO_ANDROID_CHARGE_CAPTURE" "$T/$1"
      fi
      ;;
    cp_session_host_san)
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession_san.o"
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$P" -c "$P/ChargePolicy.c" -o "$T/ChargePolicy_san.o"
      compile_and_run "$1" "${san[@]}" -I "$D/package/include" "$T/ChargePumpSession_san.o" "$T/ChargePolicy_san.o"
      ;;
    loan_settle_host)
      # G3 (P7): the pump session's clean stand-down for a reverse-VBUS source loan.
      "${CC:-cc}" -std=c11 -Wall -Wextra -Werror -I "$P" -c "$P/ChargePumpSession.c" -o "$T/ChargePumpSession_loan.o"
      compile_and_run "$1" -I "$D/package/include" "$T/ChargePumpSession_loan.o" "$T/ChargePolicy.o" "$T/PianoMca.o"
      ;;
    *)
      compile_and_run "$1"
      ;;
  esac
}

run_charge_sim() {
  # T-CP fork B: 45 scenarios, 17 guard mutants, 10 integrated sensitivity cases and randomized fuzz.
  # The full qualification runs `cp_sim_host 10000`. This suite runs both fuzz loops at 1000, with ASan/UBSan.
  local f
  for f in ChargePumpSession ChargeMipps ChargePolicy PianoMca; do
    "${CC:-cc}" -std=c11 -Wall -Wextra -Werror "${san[@]}" -I "$P" -I "$D/package/include" -c "$P/$f.c" -o "$T/${f}_cpsim.o" || return
  done
  compile_and_run mipps_host_san "${san[@]}" "$T/ChargeMipps_cpsim.o" || return
  compile_and_run mipps_mca_host_san "${san[@]}" "$T/ChargeMipps_cpsim.o" "$T/PianoMca_cpsim.o" || return
  compile_and_run ubuntu_charge_host_san "${san[@]}" -I "$D/package/include" \
    "$T/ChargePumpSession_cpsim.o" "$T/ChargePolicy_cpsim.o" "$T/PianoMca_cpsim.o" || return
  compile_and_run cp_mca_host_san "${san[@]}" -I "$D/package/include" \
    "$T/ChargePumpSession_cpsim.o" "$T/ChargeMipps_cpsim.o" "$T/ChargePolicy_cpsim.o" "$T/PianoMca_cpsim.o" || return
  "${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -O1 "${san[@]}" -I "$P" -I "$D/package/include" "$P/tests/cp_sim_host.cpp" \
    "$T/ChargePumpSession_cpsim.o" "$T/ChargeMipps_cpsim.o" "$T/ChargePolicy_cpsim.o" "$T/PianoMca_cpsim.o" -o "$T/cp_sim_host" || return
  CPSIM_REAL_FUZZ=1000 "$T/cp_sim_host" 1000
}

tests=(log_quiet_host power_host_san policy_host contract_link_host pdo_firmware_host fastcharge_host contract_host contract_init_host
       cp_driver_host cp_driver_host_san cp_session_host cp_session_host_san loan_settle_host charge_parity_host battery_host
       charge_state_host power_buck_health_stress_host)
jobs=$(host_job_limit)
if (( jobs == 1 )); then
  run_host_jobs "$T" run_charge_test "${tests[@]}"
  run_charge_sim
else
  # Keep a slot for the simulator for its entire run. The shorter jobs use only the other slots.
  CI_SUBJOBS=$((jobs - 1)) run_host_jobs "$T" run_charge_test "${tests[@]}" > "$T/other-tests.log" 2>&1 &
  other_tests=$!
  simulator_status=0
  run_charge_sim || simulator_status=$?
  other_status=0
  if wait "$other_tests"; then
    cat "$T/other-tests.log"
  else
    other_status=$?
    cat "$T/other-tests.log" >&2
  fi
  if (( simulator_status )); then
    printf 'cp_sim_host failed (exit %d)\n' "$simulator_status" >&2
    exit "$simulator_status"
  fi
  exit "$other_status"
fi
