#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build tooling/pool/pool-manifest.c and tooling/pool/ino-advance.c for the Mac and the tablet (one arm64 binary each, ad-hoc
# signed): OUT (default out/pool/pool-manifest); ino-advance goes next to it (OUT's folder/ino-advance)
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
OUT=${1:-$D/out/pool/pool-manifest}
mkdir -p "$(dirname "$OUT")"
INO=$(dirname "$OUT")/ino-advance
for pair in "$OUT:pool-manifest.c" "$INO:ino-advance.c"; do
    o=${pair%:*}
    xcrun clang -O2 -Wall -Wextra -Werror -arch arm64 -mmacosx-version-min=14.0 -o "$o.new" "$D/tooling/pool/${pair##*:}"
    codesign -s - -f "$o.new" > /dev/null 2>&1
    mv -f "$o.new" "$o"
    shasum -a 256 "$o"
done
