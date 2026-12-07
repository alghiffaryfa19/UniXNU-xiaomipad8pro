#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build package/SoftwareAES (UniXNU's software IOAESAccelerator, for AppleImage4's finalization: package/SoftwareAES/UPSTREAM) as a k27
# native kext: objects in out/native-kexts/SoftwareAES for tooling/k27/kext/SoftwareAES.json.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
T=$D/out/native-kexts/SoftwareAES/host-tests
mkdir -p "$T"
flags=(-Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
"${CXX:-c++}" -std=c++20 "${flags[@]}" "$D/package/SoftwareAES/tests/aes_request_host.cpp" -o "$T/aes_request_host"
"$T/aes_request_host"
python3 "$D/tooling/k27/build-native-kext.py" SoftwareAES "$D/package/SoftwareAES/NativeAES.cpp" "$D/tooling/k27/NativeKextGlue.cpp" \
  --obj "${K27_OBJ:-k27-native-obj}"
