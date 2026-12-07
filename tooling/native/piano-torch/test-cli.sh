#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
O=$(mktemp -d)
trap '[ ! -f "$O/args_host" ] || unlink "$O/args_host"; rmdir "$O"' EXIT
flags=(-Wall -Wextra -Werror)
if [ "${1:-}" = --sanitize ]; then
  flags+=(-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
  shift
fi
if [ "$#" -ne 0 ]; then
  echo "usage: $0 [--sanitize]" >&2
  exit 2
fi
"${CC:-cc}" -std=c11 "${flags[@]}" "$D/tests/args_host.c" -o "$O/args_host"
"$O/args_host"
