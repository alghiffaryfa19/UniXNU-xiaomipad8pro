#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host check of piano-cam-neg: build both signed variants, the predictor and frame-analysis self-test, usage errors.
set -eu
cd "$(dirname "$0")"
work=$(mktemp -d "${TMPDIR:-/tmp}/piano-cam-neg-host.XXXXXX")
trap 'rm -rf "$work"' EXIT
bash build.sh "$work" > "$work/build.log"
grep -q '^SELFTEST PASS$' "$work/build.log"
"$work/piano-cam-neg" --cases | grep -q '^badfps '
for bad in "" "--run --seconds 0" "--run --camera side" "--bogus"; do
  rc=0; "$work/piano-cam-neg" $bad > /dev/null 2>&1 || rc=$?
  test "$rc" = 2
done
echo "piano-cam-neg host PASS ($(grep -c 'SELFTEST .* PASS' "$work/build.log") self-test checks)"
