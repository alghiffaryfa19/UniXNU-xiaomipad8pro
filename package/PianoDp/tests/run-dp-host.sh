#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

CDPATH='' cd -- "$(dirname -- "$0")/../../.."
build_dir=$(mktemp -d "${TMPDIR:-/tmp}/piano-dp-host.XXXXXX")
trap 'rm -r -- "$build_dir"' EXIT

python3 tooling/dp/dp-phy-tables.py header data/dp "$build_dir/DpQmpTables.h"
checks=(-O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
includes=(-I package/PianoDp -I package/PianoDpu -I package/PianoUsbHost -I package/PianoDwc3
          -I package/PianoPower -I package/include)
for source in PortEvents PianoMca; do
  "${CC:-cc}" -std=c11 "${checks[@]}" "${includes[@]}" -DPIANO_PORT_EVENTS_TEST \
    -c "package/PianoPower/$source.c" -o "$build_dir/$source.o"
done
run() {
  local test=$1
  shift
  "${CXX:-c++}" -std=c++20 "${checks[@]}" "${includes[@]}" -I "$build_dir" \
    "package/PianoDp/tests/$test.cpp" "$@" -o "$build_dir/$test"
  "$build_dir/$test"
}
run dp_host
run dp_d0_host
run dp_edid_aux_stress_host
run dp_aux_combo_phy_host package/PianoDp/DpAuxEngine.cpp package/PianoDp/DpComboPhy.cpp package/PianoDpu/DpuDpScanout.cpp
run dp_sm8750_host package/PianoDp/DpSm8750.cpp package/PianoDp/DpAuxEngine.cpp package/PianoDp/DpComboPhy.cpp
run dp_d6_handoff_host "$build_dir/PortEvents.o" "$build_dir/PianoMca.o"
