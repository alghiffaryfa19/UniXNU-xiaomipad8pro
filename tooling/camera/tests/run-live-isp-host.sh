#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
cd "$(dirname "$0")"
work=$(mktemp -d "${TMPDIR:-/tmp}/piano-live-isp.XXXXXX")
trap 'rm -rf "$work"' EXIT
flags=(-std=c11 -D_DARWIN_C_SOURCE -Wall -Wextra -Werror)
xcrun clang "${flags[@]}" -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
  live_isp_host.c -framework Accelerate -o "$work/live-isp-test"
"$work/live-isp-test"
xcrun clang "${flags[@]}" -O1 -g -fsanitize=thread -fno-sanitize-recover=thread \
  live_isp_host.c -framework Accelerate -o "$work/live-isp-tsan"
"$work/live-isp-tsan"
xcrun clang "${flags[@]}" -O2 live_isp_host.c -framework Accelerate -o "$work/live-isp-bench"
"$work/live-isp-bench" --benchmark
