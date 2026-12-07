#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Leo Zhang.
set -eu
cd "$(dirname "$0")"
local_buffers=${1:-}
provider_flags=()
if [[ $local_buffers == --local-buffers ]]; then
  provider_flags=(-DPIANO_CAMERA_HOST_HEAP)
elif [[ -n $local_buffers ]]; then
  printf 'usage: %s [--local-buffers]\n' "$0" >&2
  exit 2
fi
work=$(mktemp -d "${TMPDIR:-/tmp}/piano-camera-output.XXXXXX")
trap 'rm -rf "$work"' EXIT
xcrun clang -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
  output_host.c -o "$work/output-host" -framework Accelerate
"$work/output-host"
# CMIOExtensionPropertyStreamPosition is a CoreMediaIO export of macOS 27; the macOS 26 SDK of the CI runners has no such
# symbol. weak_import alone does not cover that: the static linker still reports a symbol that is in no library of the SDK as
# undefined. -U leaves it to dyld, which binds the weak reference to NULL there, and the host test's own guard skips the position
# checks (printed below). On a 27 SDK the symbol comes from the tbd as before.
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O1 -g \
  -Wall -Wextra -Werror -Wno-unused-parameter -fobjc-arc -fsanitize=address,undefined -fno-sanitize-recover=all \
  ${provider_flags[@]+"${provider_flags[@]}"} provider_host.m -o "$work/provider-host" \
  -Wl,-U,_CMIOExtensionPropertyStreamPosition \
  -framework Foundation -framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
  -framework IOSurface -framework IOKit -framework CoreGraphics -framework Accelerate
"$work/provider-host"
if [[ $local_buffers == --local-buffers ]]; then exit 0; fi

xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=15.0 -O1 -g \
  -Wall -Wextra -Werror -Wno-unused-parameter -fobjc-arc -fsanitize=address,undefined -fno-sanitize-recover=all \
  -c compat_frame_host.m -o "$work/compat-frame.o"
xcrun --sdk macosx clang++ -arch arm64 -mmacosx-version-min=15.0 -std=c++17 -O1 -g \
  -Wall -Wextra -Werror -fobjc-arc -fsanitize=address,undefined -fno-sanitize-recover=all \
  "$work/compat-frame.o" ../../diagnostic/FrameEvidence.mm -o "$work/compat-frame-host" \
  -framework Foundation -framework CoreMediaIO -framework CoreMedia -framework CoreVideo \
  -framework IOSurface -framework IOKit -framework CoreGraphics -framework ImageIO -framework Accelerate
"$work/compat-frame-host" "$work"

# The movie probe's file check (PianoCameraCapture --movie) on movies written here; no camera is opened.
xcrun --sdk macosx clang -arch arm64 -mmacosx-version-min=14.0 -O1 -g \
  -Wall -Wextra -Werror -Wno-unused-parameter -Wno-deprecated-declarations -fobjc-arc -fsanitize=address,undefined -fno-sanitize-recover=all \
  movie_host.m -o "$work/movie-host" \
  -framework AppKit -framework AVFoundation -framework CoreMedia -framework CoreVideo -framework CoreImage -framework CoreGraphics
"$work/movie-host"
