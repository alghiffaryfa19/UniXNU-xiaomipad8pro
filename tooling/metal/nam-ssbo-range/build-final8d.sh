#!/bin/bash
set -euo pipefail

scope=$(cd "$(dirname "$0")" && pwd)
translator="$scope/source/work/translator"
input="$scope/source/bridge-inputs/patches/runtime-windowserver-va-spares.patch"
if /usr/bin/patch -C -f -s -F 0 -p1 -d "$translator" < "$input" >/dev/null 2>&1; then
    /usr/bin/patch -f -s -F 0 -V never -r /dev/null -p1 -d "$translator" < "$input"
fi
exec bash "$scope/build-final7.sh" final8d
