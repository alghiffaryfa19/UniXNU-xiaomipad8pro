#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Host check of frontend 0021 (the codegen request over com.apple.MTLCompilerService XPC, out of process - Apple's LLVM never
# maps into the client), on the build Mac over the hostsim, against the REAL service on this machine:
#   tooling/metal/turnip-a830/test-oop-compiler-host.sh BUNDLE SHIM
# BUNDLE: a NativeAdrenoMetal.bundle (tooling/metal/build-turnip-a830.sh); SHIM: the hostsim's IOKit shim, the macOS kernel build
# (check-turnip-a830-host.py's out/turnip-a830/hostsim/macos/libhostiokit.dylib). Runs of oop_compiler_host on the bundle's own
# device, HOME pointed inside the run's output so the shader cache is this run's own:
#   the default run takes the 0021 route: the brief's kernel source (kernel void k(device float *a [[buffer(0)]]) { a[0] = 1.0f; })
#   and a vertex+fragment pair compile through the service, each metallib starts with the MTLB container magic and the functions
#   are named; the compile is cached under the run's own Library/Caches/native-metal-shaders; a deliberate syntax error refuses
#   with MTLLibraryErrorDomain Code=MTLLibraryErrorCompileFailure and the compiler's own message; and before, between and after
#   every one of those, the dyld image scan and dlopen(RTLD_NOLOAD) find NONE of MTLCompiler, libGPUCompiler*, libLLVM mapped in
#   the client (the scan finds Metal itself, so the proof is not vacuous); the service version line (the llvmVersion sent) is in
#   the log, and no "compiling in-process" line is - the route never fell back;
#   the stress run (--stress, r2) drives 8 threads x 4 unique compiles = 32 exchanges through the live service concurrently:
#   all 32 come back valid MTLB, the run completes (under timeout - a hang IS the deadlock finding of the r2 review's P0 #1),
#   and no compiler image maps;
#   the transport run (--transport-failure, r2: P0 #2's opt-in-only fallback) compiles against
#   NATIVE_METAL_COMPILER_SERVICE=<unknown>: the connection is invalid, the compile refuses with an MTLLibraryErrorDomain error
#   naming the transport, twice, and still NO compiler image maps - no automatic in-process fallback; the committed patch's XPC
#   event handler is checked (statically) to be only the nonblocking dead-flag store: no lock in it;
#   the control run (NATIVE_METAL_INPROC_COMPILER=1) takes the legacy in-process route: the compile still succeeds with the MTLB
#   magic - and MTLCompiler IS mapped in the client, exactly what the XPC route keeps out.
# Exit 0 when all hold. Output: OUT (default /tmp/oop-compiler-host-$$).
set -euo pipefail
D=$(cd "$(dirname "$0")/../../.." && pwd)
BUNDLE=${1:?bundle}; SHIM=${2:?hostsim shim}
OUT=${OUT:-/tmp/oop-compiler-host-$$}; mkdir -p "$OUT/cache" "$OUT/home"
S=$D/tooling/metal/turnip-a830
M=$BUNDLE/Contents/MacOS
PATCH=$S/frontend/0021-frontend-oop-compiler-xpc.patch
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
MODE=""; TMO=${TMO:-600}
run() { timeout "$TMO" env DYLD_INSERT_LIBRARIES="$SHIM" HOSTSIM_GPU=a830 HOSTSIM_PAGE_SIZE=4096 HOSTSIM_VA=16 MESA_LOG= NMB_LOG_STDERR=1 \
  HOME="$OUT/home" SHENG_LOG_GPU=1 ${EXTRA_ENV:+$(printf '%s ' "$EXTRA_ENV")} \
  "$OUT/oop_host" "$M/NativeAdrenoMetal" "$M/libvulkan_freedreno.dylib" "$OUT/cache" ${MODE:+"$MODE"} \
  > "$1" 2> "$2" || { rc=$?; echo "FAIL: the run exited $rc$([ "$rc" = 124 ] && echo ' (timeout: a hang IS the deadlock finding)')"; fail=1; }; }

echo "== 0021 route: com.apple.MTLCompilerService XPC =="
MODE=""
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

echo "== stress: 8 threads x 4 compiles through the live service (r2: no deadlock) =="
MODE="--stress"
run "$OUT/run-stress.txt" "$OUT/run-stress.err"
begins 'stress: 32/32 concurrent compiles' "$OUT/run-stress.txt"
want 'stress: compiler mapped NO after the concurrent run' "$OUT/run-stress.txt"
absent 'FAIL: ' "$OUT/run-stress.txt"
absent 'compiling in-process' "$OUT/run-stress.err"

echo "== transport failure: unknown mach service, opt-in-only fallback (r2: P0 #2) =="
MODE="--transport-failure"
EXTRA_ENV="NATIVE_METAL_COMPILER_SERVICE=com.apple.MTLCompilerService.Unreachable"
run "$OUT/run-transport.txt" "$OUT/run-transport.err"
want 'PASS: oop compiler host' "$OUT/run-transport.txt"
want 'pre-compile: compiler mapped NO' "$OUT/run-transport.txt"
begins 'transport: the Metal compiler service transport failed' "$OUT/run-transport.txt"
want 'transport: refused twice (unknown mach service), no fallback, no compiler image mapped' "$OUT/run-transport.txt"
absent 'FAIL: ' "$OUT/run-transport.txt"
absent 'compiling in-process' "$OUT/run-transport.err"
if grep -qF 'the Metal compiler service transport failed' "$OUT/run-transport.err"; then
  echo "PASS $(grep -F 'the Metal compiler service transport failed' "$OUT/run-transport.err" | head -1)"
else echo "FAIL: the transport failure is not logged"; fail=1; fi

echo "== the XPC event handler takes no lock (static check of the committed patch, r2: P0 #1) =="
HANDLER=$(grep -A5 "xpc_connection_set_event_handler(conn" "$PATCH" | sed 's/^+//' | grep -v '//' || true)
if [ -n "$HANDLER" ] && printf '%s\n' "$HANDLER" | grep -qF 'dead->store(true' \
   && [ -z "$(printf '%s\n' "$HANDLER" | grep -Ev 'dead->store|set_event_handler|^[[:space:]]*\}\);' )" ]; then
  echo "PASS the XPC event handler is only the nonblocking dead-flag store: no lock, no wait"
else echo "FAIL: the XPC event handler is not the expected nonblocking store"; fail=1; fi
if grep -qF 'xpc_connection_send_message_with_reply_sync(conn,message);   // NO lock is held across this send' "$PATCH" \
   && grep -qF 'std::lock_guard<std::mutex> hold(gXpcLock)' "$PATCH" \
   && grep -qF 'gXpcConnGen.load(std::memory_order_relaxed)==connGen' "$PATCH"; then
  echo "PASS the send runs with no lock held; the retirement names its connection by generation"
else echo "FAIL: the lock-discipline markers are not in the patch"; fail=1; fi

echo "== control: NATIVE_METAL_INPROC_COMPILER=1 (the legacy in-process route) =="
MODE=""
EXTRA_ENV="NATIVE_METAL_INPROC_COMPILER=1"
run "$OUT/run-inproc.txt" "$OUT/run-inproc.err"
want 'PASS: oop compiler host' "$OUT/run-inproc.txt"
want 'route: in-process (NATIVE_METAL_INPROC_COMPILER=1)' "$OUT/run-inproc.txt"
begins 'kernel: metallib read, ' "$OUT/run-inproc.txt"
want 'pre-compile: compiler mapped NO' "$OUT/run-inproc.txt"
absent 'FAIL: ' "$OUT/run-inproc.txt"
grep -q "compiling in-process" "$OUT/run-inproc.err" && echo "PASS the in-process route is announced" \
  || { echo "FAIL: no 'compiling in-process' line"; fail=1; }

if grep -q 'FAIL: ' "$OUT/run.txt" "$OUT/run-inproc.txt" "$OUT/run-stress.txt" "$OUT/run-transport.txt" 2>/dev/null; then
  grep -h 'FAIL: ' "$OUT/run.txt" "$OUT/run-inproc.txt" "$OUT/run-stress.txt" "$OUT/run-transport.txt" || true; fi
echo "output: $OUT"
[ $fail = 0 ] && echo "RESULT PASS" || { echo "RESULT FAIL"; exit 1; }
