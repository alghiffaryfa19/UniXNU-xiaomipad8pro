#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build package/AppleKeyStoreState (UniXNU's AppleKeyStore state service, package/AppleKeyStoreState/UPSTREAM, with piano's board
# functions) as a k27 native kext: objects in out/native-kexts/AppleKeyStoreState for tooling/k27/kext/AppleKeyStoreState.json.
# Inert without piano-aks=1 (no service). Its host test runs first.
set -euo pipefail
D=$(cd "$(dirname "$0")/../.." && pwd)
python3 -I "$D/package/AppleKeyStoreState/tests/test_closed_boundary.py"
python3 "$D/tooling/k27/build-native-kext.py" AppleKeyStoreState "$D/package/AppleKeyStoreState/NativeKeyStoreEvents.cpp" \
  "$D/package/AppleKeyStoreState/PianoKeyStore.cpp" "$D/tooling/k27/NativeKextGlue.cpp" --obj "${K27_OBJ:-k27-native-obj}"
