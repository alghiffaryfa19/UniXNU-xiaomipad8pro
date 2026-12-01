#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build launchwatch (piano-launch-probe) for the tablet: arm64, ad-hoc linker-signed, CoreGraphics only (no AppKit, no TCC).
# Usage: build.sh OUT
set -euo pipefail
here=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
exec xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O2 -Wall -Wextra -Werror \
    "$here/launchwatch.m" -o "${1:?launchwatch output path}" \
    -framework CoreFoundation -framework CoreGraphics
