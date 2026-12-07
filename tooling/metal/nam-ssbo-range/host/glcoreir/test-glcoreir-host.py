# SPDX-License-Identifier: GPL-2.0-or-later
"""Host check of nam-gl-compiler, the GLSL-to-AIR worker of the NativeAdrenoMetal GLCoreIR lane.

  tooling/metal/nam-ssbo-range/host/glcoreir/test-glcoreir-host.py WORKER

Drives the real worker binary over its stdin/stdout protocol with GLVM records built here from LLVM IR text (the
GLVM record is a length-prefixed LLVM bitcode module), so no Apple bitcode is shipped. The worker loads the system
GLVM/GLD plugins of this Mac and returns AIR, which is parsed back with the same libLLVM. A vertex stage whose AIR
declares one air.vertex_input (location 0, float3) and the fragment stage of the job's unit evidence are the inputs.

Checked (each prints PASS or FAIL; exit 1 when any FAIL):
  the job's four: a gld_air.dfdy.f32 call links its body from GLDBuiltins and keeps the AIR derivative and the GL
  sign reversal; a GLVM compute stage returns __main; a compute record is refused as a vertex stage; an existing
  __main entry is kept;
  input descriptions (16-bit count, then one 16-bit record per input: type in bits 7:2, slot in bits 13:8, low two
  bits = system semantics): an empty one and a matching one build with no difference named (the captured form of the
  Firefox/glwin2 refusal was a non-empty one); a differing one BUILDS from the AIR's own metadata and names each
  differing slot once, with the renderer's type and the AIR's (before this change the worker refused it with
  "input slot or MTLDataType differs from AIR"); the AIR keeps its own input, not the description's; a system record
  is not compared; a slot the AIR does not carry and an unknown type code are named;
  a description that cannot be read is still refused, with a reason: its length contradicts its count, it is shorter
  than a count, it is over the 16-bit record limit, or the AIR stage metadata has no input list.
"""
import ctypes as C
import re
import struct
import subprocess
import sys
from pathlib import Path

worker = Path(sys.argv[1]).resolve()
llvm = C.CDLL("/System/Library/PrivateFrameworks/GPUCompiler.framework/Versions/32023/Libraries/libLLVM.dylib")
ptr = C.c_void_p
failures = 0


def check(ok, line):
    global failures
    print(("PASS " if ok else "FAIL: ") + line)
    failures += not ok


def api(name, result, *arguments):
    function = getattr(llvm, name)
    function.restype = result
    function.argtypes = arguments
    return function


context = api("LLVMContextCreate", ptr)()
buffer = api("LLVMCreateMemoryBufferWithMemoryRangeCopy", ptr, C.c_char_p, C.c_size_t, C.c_char_p)
read_ir = api("LLVMParseIRInContext", C.c_int, ptr, ptr, C.POINTER(ptr), C.POINTER(C.c_char_p))
read_bc = api("LLVMParseBitcodeInContext2", C.c_int, ptr, ptr, C.POINTER(ptr))
write_bc = api("LLVMWriteBitcodeToMemoryBuffer", ptr, ptr)
buffer_start = api("LLVMGetBufferStart", ptr, ptr)
buffer_size = api("LLVMGetBufferSize", C.c_size_t, ptr)
show_module = api("LLVMPrintModuleToString", C.c_char_p, ptr)


def glvm(text):
    module, diagnostic = ptr(), C.c_char_p()
    if read_ir(context, buffer(text, len(text), b"source"), C.byref(module), C.byref(diagnostic)):
        raise ValueError(diagnostic.value)
    buf = write_bc(module)
    bitcode = C.string_at(buffer_start(buf), buffer_size(buf))
    return struct.pack("<II", len(bitcode) + 4, 0) + bitcode


def run(blob, stage, inputs=b""):
    """One worker run: (exit status, AIR text or None, stderr text)."""
    request = struct.pack("<IIII", len(blob), 0, stage, len(inputs)) + blob + inputs
    result = subprocess.run([worker], input=request, capture_output=True, timeout=25)
    if result.returncode:
        return result.returncode, None, result.stderr.decode()
    length, info = struct.unpack_from("<II", result.stdout)
    assert len(result.stdout) == 8 + length + info, result
    module = ptr()
    air = result.stdout[8:8 + length]
    assert read_bc(context, buffer(air, length, b"worker"), C.byref(module)) == 0
    return 0, show_module(module).decode(), result.stderr.decode()


def record(slot, mtl_type, system=False):
    return (slot << 8) | (mtl_type << 2) | (3 if system else 0x8000)


def description(*records):
    return struct.pack("<H", len(records)) + b"".join(struct.pack("<H", r) for r in records)


FLOAT, FLOAT3, FLOAT4, UINT = 3, 5, 6, 33   # MTLDataType
DIFFERS = "NAM GL compiler: input description differs from the AIR {} inputs ({}); building from the AIR metadata"

fragment = glvm(b'''
target triple = "air64-apple-macosx"
declare float @gld_air.dfdy.f32(float)
define { <4 x float> } @"#main"(float %input) {
  %d = call float @gld_air.dfdy.f32(float %input)
  %rgba = insertelement <4 x float> zeroinitializer, float %d, i32 0
  %output = insertvalue { <4 x float> } undef, <4 x float> %rgba, 0
  ret { <4 x float> } %output
}
!air.fragment = !{!0}
!0 = !{{ <4 x float> } (float)* @"#main", !1, !3}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0}
!3 = !{!4}
!4 = !{i32 0, !"air.fragment_input", !"user(slot8)", !"air.perspective", !"air.center", !"air.arg_type_name", !"float"}
''')
status, air, err = run(fragment, 2)
check(status == 0 and air and re.search(r'call .*@air\.dfdy\.f32\(', air) and 'fneg float' in air,
      "linked gld_air.dfdy.f32 retains the AIR derivative and GL sign reversal")
captured = description(record(8, FLOAT))   # 01 00 0c 88: the renderer's bytes for the fragment above
status, air, err = run(fragment, 2, captured)
check(status == 0 and air and not err, "the captured fragment description (one float varying in slot 8) matches: built, no difference named")
status, air, err = run(fragment, 2, description(record(8, FLOAT4)))
check(status == 0 and air and err.strip() == DIFFERS.format("air.fragment", "slot 8: renderer float4, AIR float"),
      "a differing fragment description builds from the AIR metadata and names slot 8 once")

kernel_ir = b'''
target triple = "air64-apple-macosx"
define void @"#main"() { ret void }
!air.kernel = !{!0}
!0 = !{void ()* @"#main", !1, !1}
!1 = !{}
'''
status, air, err = run(glvm(kernel_ir), 3)
check(status == 0 and air and "!air.kernel" in air and "@__main()" in air, "GLVM compute stage returns __main")
status, air, err = run(glvm(kernel_ir), 1)
check(status == 1 and b"stage mismatch" in err.encode(), "compute GLVM refused as vertex")
status, air, err = run(glvm(kernel_ir.replace(b'@"#main"', b'@__main')), 3)
check(status == 0 and air and "@__main()" in air, "serialized AIR retains an existing __main entry")

VERTEX = b'''
target triple = "air64-apple-macosx"
define { <4 x float> } @"#main"(<3 x float> %position@ARGS@) {
  %p = shufflevector <3 x float> %position, <3 x float> zeroinitializer, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  %output = insertvalue { <4 x float> } undef, <4 x float> %p, 0
  ret { <4 x float> } %output
}
!air.vertex = !{!0}
!0 = !{{ <4 x float> } (<3 x float>@TYPES@)* @"#main"@TAIL@}
!1 = !{!2}
!2 = !{!"air.render_target", i32 0, i32 0}
!3 = !{@INPUTS@}
!4 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, !"air.arg_type_name", !"float3"}
@SECOND@
'''


def vertex(args=b"", types=b"", tail=b", !1, !3", inputs=b"!4", second=b""):
    return glvm(VERTEX.replace(b"@ARGS@", args).replace(b"@TYPES@", types).replace(b"@TAIL@", tail)
                .replace(b"@INPUTS@", inputs).replace(b"@SECOND@", second))


vertex_one = vertex()
vertex_two = vertex(b", float %factor", b", float", inputs=b"!4, !5",
                    second=b'!5 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, !"air.arg_type_name", !"float"}')

status, air, err = run(vertex_one, 1)
check(status == 0 and air and not err, "an empty vertex description builds, no difference named")
status, air, err = run(vertex_one, 1, description(record(0, FLOAT3)))
check(status == 0 and air and not err, "a matching vertex description (slot 0 float3) builds, no difference named")
status, air, err = run(vertex_one, 1, description(record(0, FLOAT4)))
check(status == 0 and air and err.strip() == DIFFERS.format("air.vertex", "slot 0: renderer float4, AIR float3"),
      "a differing vertex description builds from the AIR metadata and names slot 0 once (was refused)")
check(bool(air) and "@__main(<3 x float> %position)" in air and '!"air.arg_type_name", !"float3"' in air,
      "the built AIR keeps its own input (float3), not the description's (float4)")
status, air, err = run(vertex_two, 1, description(record(0, UINT), record(1, FLOAT4)))
check(status == 0 and air and err.count("NAM GL compiler:") == 1 and err.strip() == DIFFERS.format(
    "air.vertex", "slot 0: renderer uint, AIR float3; slot 1: renderer float4, AIR float"),
    "two differing slots are named in one line: slot 0 uint vs float3, slot 1 float4 vs float")
status, air, err = run(vertex_one, 1, description(record(0, FLOAT3, system=True), record(0, FLOAT3)))
check(status == 0 and air and not err, "a system-semantics record is not compared: built, no difference named")
status, air, err = run(vertex_one, 1, description(record(5, FLOAT)))
check(status == 0 and air and "(slot 5: renderer float, AIR none)" in err, "a slot the AIR does not carry is named: slot 5, AIR none")
status, air, err = run(vertex_one, 1, description(record(0, 60)))
check(status == 0 and air and "(slot 0: renderer type 60, AIR float3)" in err, "an unknown type code is named by number: type 60")

status, air, err = run(vertex_one, 1, struct.pack("<HH", 2, record(0, FLOAT3)))
check(status == 1 and air is None and err.strip() == "NAM GL compiler: the input description is 4 bytes for a count of 2 (2 + 2 x count expected)",
      "a truncated description (count 2, one record) is refused with its length and count")
status, air, err = run(vertex_one, 1, b"\x01")
check(status == 1 and air is None and err.strip() == "NAM GL compiler: the input description holds 1 byte(s); its count alone needs 2",
      "a one-byte description is refused: shorter than its count")
request = struct.pack("<IIII", len(vertex_one), 0, 1, 2 + 2 * 65536) + vertex_one
result = subprocess.run([worker], input=request, capture_output=True, timeout=25)
check(result.returncode == 1 and not result.stdout and b"NAM GL compiler: bad request" in result.stderr,
      "a description over the 16-bit record limit is refused as a bad request")
status, air, err = run(vertex(tail=b", !1"), 1, description(record(0, FLOAT3)))
check(status == 1 and air is None and err.strip() == "NAM GL compiler: the AIR air.vertex metadata has no input list",
      "an AIR stage metadata without an input list is refused")

print("RESULT PASS" if not failures else f"RESULT FAIL ({failures})")
sys.exit(1 if failures else 0)
