#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d "${TMPDIR:-/tmp}/piano-camera-still.XXXXXX")
trap 'rm -rf "$work"' EXIT
flags=(-std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror -I ../../../package/PianoCamera)
frameworks=(-framework IOKit -framework CoreFoundation)
xcrun clang "${flags[@]}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  still_host.c "${frameworks[@]}" -o "$work/still-test"
"$work/still-test" "$work"
test "$(find "$work" -name 'output.ppm*' -print)" = ''
xcrun clang "${flags[@]}" -O2 still_host.c "${frameworks[@]}" -o "$work/still-bench"
"$work/still-bench" --benchmark
