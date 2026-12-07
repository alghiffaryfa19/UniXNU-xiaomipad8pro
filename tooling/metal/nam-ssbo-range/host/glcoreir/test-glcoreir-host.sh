#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Host check of nam-gl-compiler, the GLSL-to-AIR worker of the GLCoreIR lane, on a Mac with the system GL compiler
# 32023 (macOS 27.2): builds the worker from this directory with the recipe source/relink-plugin.sh uses (or takes a
# built one), then runs test-glcoreir-host.py against it: the job's four unit checks and the input-description cases
# (a differing description builds from the AIR metadata and names the slots; an unreadable one is refused with a
# reason). GLVM records are built from LLVM IR text by the test; no Apple bitcode is shipped.
#   test-glcoreir-host.sh              build host/glcoreir/nam-gl-compiler.mm into OUT and test that
#   WORKER=path test-glcoreir-host.sh  test the given binary (a release asset, a kit copy)
# Exit 0 when every check passes. Output: OUT (default /tmp/glcoreir-host-$$).
set -euo pipefail
S=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-/tmp/glcoreir-host-$$}; mkdir -p "$OUT"
if [[ -n ${WORKER:-} ]]; then
  [[ -f $WORKER ]] || { echo "WORKER: no file $WORKER" >&2; exit 2; }
  bin=$WORKER
else
  K=$(cd "$S/../.." && pwd)   # the kit: tooling/metal/nam-ssbo-range
  export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
  xcrun clang++ -target arm64-apple-macos14.0 -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
    -I "$K/source/build/c179-frontend-inputs/piano/tooling/metal/turnip-a830/frontend" -framework Foundation \
    "$S/nam-gl-compiler.mm" -o "$OUT/nam-gl-compiler"
  bin=$OUT/nam-gl-compiler
fi
echo "worker: $bin"
echo "sha256: $(shasum -a 256 "$bin" | cut -d' ' -f1)  bytes: $(stat -f %z "$bin")"
echo "cdhash: $(/usr/bin/codesign -d --verbose=4 "$bin" 2>&1 | sed -n 's/^CDHash=//p')"
python3 -B "$S/test-glcoreir-host.py" "$bin"
