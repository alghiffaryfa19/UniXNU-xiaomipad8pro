#!/bin/bash
# SPDX-License-Identifier: MIT
# Host check of frontend 0021 (the codegen request over com.apple.MTLCompilerService XPC, out of process - Apple's LLVM never
# maps into the client), on the build Mac over the hostsim, against the REAL service on this machine:
#   tooling/metal/turnip-a830/test-oop-compiler-host.sh BUNDLE SHIM
# BUNDLE: a NativeAdrenoMetal.bundle (tooling/metal/build-turnip-a830.sh); SHIM: the hostsim's IOKit shim, the macOS kernel build
# (check-turnip-a830-host.py's out/turnip-a830/hostsim/macos/libhostiokit.dylib). Two runs of oop_compiler_host on the bundle's
# own device, HOME pointed inside the run's output so the shader cache is this run's own:
#   the default run takes the 0021 route: the brief's kernel source (kernel void k(device float *a [[buffer(0)]]) { a[0] = 1.0f; })
#   and a vertex+fragment pair compile through the service, each metallib starts with the MTLB container magic and the functions
#   are named; the compile is cached under the run's own Library/Caches/native-metal-shaders; a deliberate syntax error refuses
#   with MTLLibraryErrorDomain Code=MTLLibraryErrorCompileFailure and the compiler's own message; and before, between and after
#   every one of those, the dyld image scan and dlopen(RTLD_NOLOAD) find NONE of MTLCompiler, libGPUCompiler*, libLLVM mapped in
#   the client (the scan finds Metal itself, so the proof is not vacuous); the service version line (the llvmVersion sent) is in
#   the log, and no "compiling in-process" line is - the route never fell back;
#   the control run (NATIVE_METAL_INPROC_COMPILER=1) takes the legacy in-process route: the compile still succeeds with the MTLB
#   magic - and MTLCompiler IS mapped in the client, exactly what the XPC route keeps out.
# Exit 0 when all hold. Output: OUT (default /tmp/oop-compiler-host-$$).
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}
OUT=${OUT:-/tmp/oop-compiler-host-$$}; mkdir -p "$OUT/cache" "$OUT/home"
S=$D/tooling/metal/turnip-a830
M=$BUNDLE/Contents/MacOS
xcrun clang++ -target arm64e-apple-macos14.0 -fobjc-arc -std=c++17 -O1 -x objective-c++ -Wno-deprecated-declarations "$S/oop_compiler_host.mm" \
  -o "$OUT/oop_host" -framework Foundation -framework Metal
fail=0
want() {   # want LINE: the exact line is in the run's output
  if grep -qxF "$1" "$2"; then echo "PASS $1"; else echo "FAIL: no '$1'"; fail=1; fi
}
begins() { # begins PREFIX: a line of the run's output starts with it
  if grep -q "^$1" "$2"; then echo "PASS $(grep "^$1" "$2" | head -1)"
  else echo "FAIL: no line starting '$1'"; fail=1; fi
}
absent() { # absent PATTERN: nothing in the run's output matches
  if grep -qF "$1" "$2"; then echo "FAIL: found '$1'"; fail=1
  else echo "PASS no '$1'"; fi
}
run() { env DYLD_INSERT_LIBRARIES="$SHIM" HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
  HOME="$OUT/home" SHENG_LOG_GPU=1 ${EXTRA_ENV:+$(printf '%s ' "$EXTRA_ENV")} \
  "$OUT/oop_host" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" \
  > "$1" 2> "$2"; }

echo "== 0021 route: com.apple.MTLCompilerService XPC =="
run "$OUT/run.txt" "$OUT/run.err"
want 'PASS: oop compiler host' "$OUT/run.txt"
want 'route: com.apple.MTLCompilerService XPC' "$OUT/run.txt"
begins 'device: ' "$OUT/run.txt"
want 'pre-compile: compiler mapped NO' "$OUT/run.txt"
begins 'kernel: metallib read, ' "$OUT/run.txt"
begins 'vertex+fragment: metallib read, ' "$OUT/run.txt"
begins 'cache: ' "$OUT/run.txt"
begins 'refusal: ' "$OUT/run.txt"
absent 'FAIL: ' "$OUT/run.txt"
absent 'compiling in-process' "$OUT/run.err"
absent 'unreachable' "$OUT/run.err"
if grep -qF 'native-metal: Metal compiler service version' "$OUT/run.err"; then
  echo "PASS $(grep -F 'native-metal: Metal compiler service version' "$OUT/run.err" | head -1)"
else echo "FAIL: no 'Metal compiler service version' line"; fail=1; fi

echo "== control: NATIVE_METAL_INPROC_COMPILER=1 (the legacy in-process route) =="
EXTRA_ENV="NATIVE_METAL_INPROC_COMPILER=1"
run "$OUT/run-inproc.txt" "$OUT/run-inproc.err"
want 'PASS: oop compiler host' "$OUT/run-inproc.txt"
want 'route: in-process (NATIVE_METAL_INPROC_COMPILER=1)' "$OUT/run-inproc.txt"
begins 'kernel: metallib read, ' "$OUT/run-inproc.txt"
want 'pre-compile: compiler mapped NO' "$OUT/run-inproc.txt"
absent 'FAIL: ' "$OUT/run-inproc.txt"
grep -q "compiling in-process" "$OUT/run-inproc.err" && echo "PASS the in-process route is announced" \
  || { echo "FAIL: no 'compiling in-process' line"; fail=1; }

if grep -q 'FAIL: ' "$OUT/run.txt" "$OUT/run-inproc.txt"; then grep -h 'FAIL: ' "$OUT/run.txt" "$OUT/run-inproc.txt" || true; fi
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
