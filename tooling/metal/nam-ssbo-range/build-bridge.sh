#!/bin/bash
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
export PATH="$HOME/.cargo/bin:/opt/homebrew/opt/llvm/bin:$PATH"
export LLVM_AS=/opt/homebrew/opt/llvm/bin/llvm-as CARGO_NET_OFFLINE=true CARGO_INCREMENTAL=0
export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
export TMPDIR="$here/temp"
mkdir -p "$TMPDIR" "$here/build"
cd "$here/source"
python3 -B tooling/metal/build-metal-bridge.py bridge-inputs/bridge-manifest.json "$here/build/libnative_metal_bridge-final2.a"
