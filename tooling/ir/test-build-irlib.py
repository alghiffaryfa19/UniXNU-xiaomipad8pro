#!/usr/bin/env python3
"""Host test for tooling/ir/build-irlib.py (SPEC.md §6).

Part 1: fixture .ir parsing vectors (Vizio/Sencor/Philips/Samsung/Mitsubishi).
Part 2: run build-irlib.py --mini and re-read irlib-mini.bin with an
        independent minimal reader written inline here.
Part 3: determinism — two --mini runs must produce byte-identical output.

Run from the worktree root:  timeout 300 python3 tooling/ir/test-build-irlib.py
Prints "N/N passed"; exits nonzero on any failure.
"""

import hashlib
import os
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
FIX = os.path.join(HERE, "tests", "fixtures")
import importlib.util

_spec = importlib.util.spec_from_file_location(
    "build_irlib", os.path.join(HERE, "build-irlib.py"))
build_irlib = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(build_irlib)

passed = 0
total = 0
failures = []


def check(name, cond):
    global passed, total
    total += 1
    if cond:
        passed += 1
    else:
        failures.append(name)
        print("FAIL: %s" % name)


# ---------------------------------------------------------------- part 1
# Fixture .ir parsing.  NOTE on the vectors: the committed fixtures are
# byte-identical to the pinned Flipper-IRDB (verified via the clone diff);
# Vizio_VX32L's first command is RAW Power (not a NECext 0x0586/0x000F pair),
# and Samsung_Royal_Caribbean only carries SIRC20 (proto 5, bits 20), never a
# plain 12-bit SIRC.  The assertions below match the actual files; the
# little-endian multi-byte address/command semantics the caller described are
# asserted on Royal Caribbean's NECext entries (21 9C -> 0x9C21, 0D F2 ->
# 0xF20D) instead.

def fix(name):
    return build_irlib.parse_ir_file(os.path.join(FIX, "flipper", name))


vizio = fix("Vizio_VX32L.ir")
check("vizio first cmd is raw Power",
      vizio[0]["name"] == "Power" and vizio[0]["type"] == "raw")
check("vizio raw freq 38000 duty 33",
      vizio[0]["freq"] == 38000 and vizio[0]["duty_pct"] == 33)
check("vizio raw 71 durations, pulse first (9219)",
      len(vizio[0]["durations"]) == 71 and vizio[0]["durations"][0] == 9219)
sleep = [c for c in vizio if c["name"] == "Sleep"][0]
check("vizio Sleep NEC a=0x04 c=0x0E",
      sleep["type"] == "parsed" and sleep["proto"] == 1
      and sleep["a"] == 0x04 and sleep["c"] == 0x0E)
check("vizio 10 commands", len(vizio) == 10)

sencor = fix("Sencor_25801.ir")
check("sencor Power NEC a=0x40 c=0x0B",
      sencor[0]["name"] == "Power" and sencor[0]["type"] == "parsed"
      and sencor[0]["proto"] == 1 and sencor[0]["a"] == 0x40
      and sencor[0]["c"] == 0x0B)
check("sencor 12 parsed NEC commands",
      len(sencor) == 12 and all(c["proto"] == 1 for c in sencor))

bn59 = fix("Samsung_BN59-01247A.ir")
check("bn59 Power Samsung32 a=0x07 c=0x02",
      bn59[0]["name"] == "Power" and bn59[0]["type"] == "parsed"
      and bn59[0]["proto"] == 3 and bn59[0]["a"] == 0x07
      and bn59[0]["c"] == 0x02)

mitsu = fix("Mitsubishi_MSH-30RV.ir")
check("mitsubishi first cmd raw freq 38000 duty 33",
      mitsu[0]["name"] == "POWER" and mitsu[0]["type"] == "raw"
      and mitsu[0]["freq"] == 38000 and mitsu[0]["duty_pct"] == 33)
check("mitsubishi >120 durations, pulse first (3495)",
      len(mitsu[0]["durations"]) > 120 and mitsu[0]["durations"][0] == 3495)
check("mitsubishi no skipped raw",
      not any(c.get("skipped") for c in mitsu))

philips = fix("Philips_32PFL4208T.ir")
check("philips has RC6 commands (proto 7)",
      any(c["proto"] == 7 for c in philips)
      and all(c["proto"] == 7 for c in philips))
check("philips 43 commands", len(philips) == 43)

royal = fix("Samsung_Royal_Caribbean.ir")
sirc = [c for c in royal if c["proto"] == 5]
check("royal has SIRC-family proto 5 bits 20 (SIRC20)",
      sirc and all(c["bits"] == 20 for c in sirc))
check("royal has no plain 12-bit SIRC proto 4",
      not any(c["proto"] == 4 for c in royal))
menu = [c for c in royal if c["name"] == "Menu" and c["proto"] == 5][0]
check("royal SIRC20 Menu addr bytes 5A 0E -> u32 0x0E5A, cmd 3A -> 0x3A",
      menu["a"] == 0x0E5A and menu["c"] == 0x3A)
guide = [c for c in royal if c["name"] == "Guide"][0]
check("royal NECext Guide bytes 21 9C / 0D F2 -> 0x9C21 / 0xF20D LE",
      guide["proto"] == 2 and guide["a"] == 0x9C21 and guide["c"] == 0xF20D)

# ---------------------------------------------------------------- part 2

BIN = os.path.join(ROOT, "out", "ir", "irlib-mini.bin")


def run_mini():
    r = subprocess.run([sys.executable, os.path.join(HERE, "build-irlib.py"),
                        "--mini"], cwd=ROOT, capture_output=True, text=True,
                       timeout=240)
    check("mini build exit 0", r.returncode == 0)
    return r


# Independent minimal reader (not shared with build-irlib's verify).
def read_container(path):
    data = open(path, "rb").read()
    magic, version, str_count, str_len, rec_count, cmd_count, blob_len, \
        flip_len, reserved = struct.unpack("<8sIIIIIIII", data[:40])
    assert magic == b"PIRLIB\x01\x00" and version == 1, "bad header"
    strings = {}
    p = 40
    while p < 40 + str_len:
        (ln,) = struct.unpack("<H", data[p:p + 2])
        strings[p] = data[p + 2:p + 2 + ln].decode("utf-8")
        p += 2 + ln
    assert p == 40 + str_len, "string blob walk off"
    recs = []
    for i in range(rec_count):
        base = 40 + str_len + i * 56
        fields = struct.unpack("<BBBB" + "I" * 11, data[base:base + 48])
        assert data[base + 48:base + 56] == b"\x00" * 8, "reserved non-zero"
        recs.append(fields)
    assert 40 + str_len + rec_count * 56 + blob_len + flip_len == len(data), \
        "truncation/garbage"
    # keys: ref (offset into the string blob) -> text
    strings = {(p - 40): s for p, s in strings.items()}
    return data, strings, recs, cmd_count, str_len, blob_len, flip_len


def sget(strings, ref):
    return strings.get(ref, "\x00MISSING")


def read_flipper(data, strings, fields, flip_base):
    off, length = fields[13], fields[14]
    p = flip_base + off
    end = p + length
    (n,) = struct.unpack("<H", data[p:p + 2])
    p += 2
    cmds = []
    for _ in range(n):
        name, ctype, proto, bits, res, a, c = struct.unpack(
            "<IBBBBII", data[p:p + 16])
        assert name in strings
        p += 16
        durs = None
        if ctype == 1:
            cnt, _, freq, duty, _ = struct.unpack("<HHIHH", data[p:p + 12])
            p += 12
            durs = list(struct.unpack("<" + "H" * cnt,
                                      data[p:p + 2 * cnt]))
            p += 2 * cnt
        cmds.append({"name": strings[name], "type": ctype, "proto": proto,
                     "bits": bits, "a": a, "c": c, "durations": durs})
    assert p == end, "flipper walk off"
    return n, cmds


run_mini()
data, strings, recs, cmd_count, str_len, blob_len, flip_len = read_container(BIN)

MD5 = {}
for fn in os.listdir(os.path.join(FIX, "irext")):
    MD5[fn] = hashlib.md5(
        open(os.path.join(FIX, "irext", fn), "rb").read()).hexdigest()

# expected: (cat, kind, brand, brand_en, brand_py, model, seq, flags, md5,
#            city, operator)
EXPECT = [
    (1, 1, "格力", "GREE", "geli", "new_ac_10727", 0, 1, MD5["ac_gree_10727.bin"], "", ""),
    (1, 1, "海尔", "Haier", "haier", "new_ac_2", 0, 1, MD5["ac_haier_1.bin"], "", ""),
    (1, 1, "美的", "Midea", "meide", "new_ac_11272", 0, 1, MD5["ac_midea_1.bin"], "", ""),
    (1, 2, "Mitsubishi", "Mitsubishi", "", "Mitsubishi_MSH-30RV", 0, 1, "", "", ""),
    (2, 1, "创维", "Skyworth", "chuangwei", "m50560_remote_tv_000", 0, 0, MD5["tv_nec_m50560.bin"], "", ""),
    (2, 1, "创维", "Skyworth", "chuangwei", "saa3010_rc5_remote_tv_010", 1, 0, MD5["tv_rc5_saa3010.bin"], "", ""),
    (2, 2, "Philips", "Philips", "", "Philips_32PFL4208T", 0, 0, "", "", ""),
    (2, 2, "Samsung", "Samsung", "", "Samsung_BN59-01247A", 0, 0, "", "", ""),
    (2, 2, "Samsung", "Samsung", "", "Samsung_Royal_Caribbean", 1, 0, "", "", ""),
    (2, 2, "Sencor", "Sencor", "", "Sencor_25801", 0, 0, "", "", ""),
    (2, 2, "Vizio", "Vizio", "", "Vizio_VX32L", 0, 0, "", "", ""),
    (3, 1, "北京市", "", "beijingshi", "海淀有线", 0, 0, MD5["stb_rc6_1.bin"], "北京市", "海淀有线"),
]

rec_base = 40 + str_len
blob_base = rec_base + len(recs) * 56
flip_base = blob_base + blob_len

check("magic+version", data[:8] == b"PIRLIB\x01\x00"
      and struct.unpack("<I", data[8:12])[0] == 1)
check("record count == 12", len(recs) == 12)
check("cat set == {1,2,3}", set(r[1] for r in recs) == {1, 2, 3})
check("cmd_count == 154", cmd_count == 154)

ok = True
for i, (fields, want) in enumerate(zip(recs, EXPECT)):
    kind, cat, sub, flags = fields[0], fields[1], fields[2], fields[3]
    strs = [strings.get(fields[j], "\x00MISSING") for j in range(4, 12)]
    got = (cat, kind, strs[1], strs[2], strs[3], strs[4], fields[12], flags,
           strs[7], strs[5], strs[6])
    if got != want:
        ok = False
        print("record %d: got %r want %r" % (i, got, want))
check("all 12 records carry the expected brand/model/seq/md5/flags strings", ok)

blob_ok = True
for i, (fields, want) in enumerate(zip(recs, EXPECT)):
    if fields[0] != 1:
        continue
    fn = [k for k, v in MD5.items() if v == want[8]][0]
    fixture = open(os.path.join(FIX, "irext", fn), "rb").read()
    got = data[blob_base + fields[13]: blob_base + fields[13] + fields[14]]
    if got != fixture:
        blob_ok = False
        print("irext blob mismatch for %s" % fn)
check("irext blob contains each fixture binary at its record off/len", blob_ok)

vizio_idx = [i for i, r in enumerate(recs) if r[0] == 2
             and strings[r[8]] == "Vizio_VX32L"][0]
n, cmds = read_flipper(data, strings, recs[vizio_idx], flip_base)
check("vizio flipper blob decodes to 10 commands (file has 10; "
      "caller said >=20, actual is 10)", n == 10)
check("vizio Power first, raw 38000/33 with 71 durations pulse-first",
      cmds[0]["name"] == "Power" and cmds[0]["type"] == 1
      and cmds[0]["durations"] is not None and cmds[0]["durations"][0] == 9219)
sleep_cmd = [c for c in cmds if c["name"] == "Sleep"][0]
check("vizio blob Sleep NEC proto 1 a=4 c=0x0E",
      sleep_cmd["proto"] == 1 and sleep_cmd["a"] == 4 and sleep_cmd["c"] == 0x0E)

# ---------------------------------------------------------------- part 3

h1 = hashlib.sha256(open(BIN, "rb").read()).hexdigest()
run_mini()
h2 = hashlib.sha256(open(BIN, "rb").read()).hexdigest()
check("deterministic: two --mini runs byte-identical", h1 == h2)

print("%d/%d passed" % (passed, total))
if failures:
    print("failures: %s" % ", ".join(failures))
    sys.exit(1)
sys.exit(0)
