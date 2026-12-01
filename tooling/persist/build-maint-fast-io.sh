#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# The static Linux build is the one to pass to maint-session.py --maint-fast-io.
set -eu

src=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
root=$(CDPATH='' cd -- "$src/../.." && pwd)
mode=host
if [ "${1:-}" = --linux-static ]; then
    mode=linux
    shift
fi
if [ "$#" -gt 1 ] || [ "${1#-}" != "${1:-}" ]; then
    echo "usage: $0 [--linux-static] [OUTPUT]" >&2
    exit 2
fi

if [ "$mode" = linux ]; then
    output=${1:-"$root/out/maint-fast-io-linux-aarch64"}
else
    output=${1:-"$root/out/maint-fast-io"}
fi
case "$output" in /*) ;; *) output="$PWD/$output" ;; esac
mkdir -p "$(dirname -- "$output")"
tmp=$(mktemp "$output.XXXXXXXX")
trap 'rm -f "$tmp"' 0
trap 'exit 1' HUP INT TERM

if [ "$mode" = linux ]; then
    docker run --rm --platform linux/arm64 --mount "type=bind,source=$src,target=/src,readonly" \
        python:3.12-alpine sh -ec '
            apk add --no-cache gcc musl-dev linux-headers >&2
            gcc -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -march=armv8-a -static \
                /src/maint-fast-io.c -o /tmp/maint-fast-io
            cat /tmp/maint-fast-io
        ' > "$tmp"
else
    "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror "$src/maint-fast-io.c" -o "$tmp"
fi
chmod 755 "$tmp"
mv -f "$tmp" "$output"
printf '%s\n' "$output"
