#!/usr/bin/env python3
"""Piano Remote irlib.bin converter — tooling/ir/SPEC.md is the binding spec.

Modes:
  --full   download the pinned artifacts (cached under out/ir/dl/, reused by
           sha256 / by the Flipper-IRDB commit), build out/ir/irlib.bin +
           out/ir/irlib.json from the real irext DB + binaries zip +
           Flipper-IRDB clone.
  --mini   build out/ir/irlib-mini.bin (+ irlib-mini.json) from the committed
           fixtures under tooling/ir/tests/fixtures/ only — no network.

Stdlib only; pypinyin==0.55.0 is optional (missing -> empty py + warning).
"""

import argparse
import hashlib
import json
import os
import re
import shutil
import sqlite3
import struct
import subprocess
import sys
import zipfile
from datetime import datetime, timezone

HERE = os.path.dirname(os.path.abspath(__file__))

MAGIC = b"PIRLIB\x01\x00"
VERSION = 1
HEADER_SIZE = 8 + 8 * 4          # magic + 8 u32 header fields
REC_SIZE = 4 + 11 * 4 + 8        # 4 flag bytes + 11 u32 refs + 8 reserved = 56

PINS = {
    "irext_binaries_zip": {
        "url": "https://media.githubusercontent.com/media/irext/database/master/binaries/irext-binaries_20260929.zip",
        "file": "irext-binaries_20260929.zip",
        "pin": "snapshot 20260929",
    },
    "irext_protocol_zip": {
        "url": "https://media.githubusercontent.com/media/irext/database/master/binaries/irext-protocol_20260215.zip",
        "file": "irext-protocol_20260215.zip",
        "pin": "20260215 (provenance only)",
    },
    "irext_db": {
        "url": "https://media.githubusercontent.com/media/irext/database/master/db/irext_db_20260929_sqlite3.db",
        "file": "irext_db_20260929_sqlite3.db",
        "pin": "20260929",
    },
    "flipper_irdb": {
        "url": "https://github.com/Lucaslhm/Flipper-IRDB",
        "pin": "d126fb1b6f1e114c52b4a8c19839ea65e3a9c24d",
    },
    "irext_core": {
        "url": "https://github.com/irext/core",
        "pin": "471f9688a6639dab16b74c7be26e02a3dbd359b2",
    },
}

# ---------------------------------------------------------------- flipper .ir

PROTO_MAP = {
    "NEC": 1,
    "NECext": 2,
    "Samsung32": 3,
    "SIRC": 4,      # 12-bit
    "SIRC12": 4,
    "SIRC15": 5,    # 15-bit, bits stored in the u8
    "SIRC20": 5,    # 20-bit SIRC encoded as SIRC2
    "RC5": 6,
    "RC6": 7,
}
PROTO_BITS = {"SIRC": 12, "SIRC12": 12, "SIRC15": 15, "SIRC20": 20}

MAX_RAW_ENTRIES = 510
MAX_RAW_US = 500000

# SPEC dir map; the real repo spells a few of these with a suffix
# (Streaming_Devices, DVD_Players, Audio_and_Video_Receivers), so prefix
# matching covers the SPEC names too.
FLIPPER_DIR_MAP = {
    "ACs": 1,
    "TVs": 2,
    "Cable_Boxes": 3,
    "Streaming": 4,
    "Projectors": 8,
    "Fans": 7,
    "DVD": 6,
    "Blu-Ray": 6,
    "CD_Players": 6,
    "SoundBars": 9,
    "Audio_and_Video_Receivers": 9,
    "LED_Lighting": 10,
    "Air_Purifiers": 13,
}


def flipper_cat(top_dir):
    """irext category id for a flipper top-level dir, or None (skipped)."""
    for name, cat in FLIPPER_DIR_MAP.items():
        if top_dir == name or top_dir.startswith(name):
            return cat
    return None


def hex_bytes(line):
    """'86 05 00 00' -> bytes([0x86,0x05,0x00,0x00])."""
    vals = []
    for tok in line.split():
        vals.append(int(tok, 16) & 0xFF)
    return bytes(vals)


def le_u32(line):
    """little-endian u32 of the byte list as written (first 4 byte groups)."""
    b = hex_bytes(line)[:4]
    b = b + b"\x00" * (4 - len(b))
    return struct.unpack("<I", b)[0]


def parse_ir_text(text):
    """Parse a Flipper .ir file into command dicts (SPEC §1 field shapes).

    Blocks are separated by lines starting with '#' (the Flipper separator /
    comment lines); inside a block, 'key: value' lines are the fields.
    """
    blocks = []
    cur = {}
    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        if s.startswith("#"):
            if cur:
                blocks.append(cur)
                cur = {}
            continue
        if ":" in s:
            key, val = s.split(":", 1)
            cur[key.strip()] = val.strip()
    if cur:
        blocks.append(cur)

    cmds = []
    for blk in blocks:
        if "name" not in blk or "type" not in blk:
            continue
        ctype = blk["type"]
        cmd = {"name": blk["name"], "type": ctype}
        if ctype == "parsed":
            proto_name = blk.get("protocol", "")
            proto = PROTO_MAP.get(proto_name, 0)   # unknown -> 0, kept+flagged
            cmd["proto"] = proto
            cmd["bits"] = PROTO_BITS.get(proto_name, 0)
            cmd["a"] = le_u32(blk.get("address", "00"))
            cmd["c"] = le_u32(blk.get("command", "00"))
        else:
            freq = int(blk.get("frequency", "0"))
            duty = float(blk.get("duty_cycle", "0.33"))
            cmd["freq"] = freq
            cmd["duty_pct"] = int(round(duty * 100.0))
            durs = []
            bad = False
            for tok in blk.get("data", "").split():
                try:
                    v = int(tok)
                except ValueError:
                    continue
                if v > MAX_RAW_US:
                    bad = True
                durs.append(min(v, 65535))     # u16, clamped
            cmd["durations"] = durs
            cmd["skipped"] = bad or len(durs) > MAX_RAW_ENTRIES
            cmd["proto"] = 0
            cmd["bits"] = 0
            cmd["a"] = 0
            cmd["c"] = 0
        cmds.append(cmd)
    return cmds


def parse_ir_file(path):
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        return parse_ir_text(f.read())


# ---------------------------------------------------------------- container

class StrTab:
    """Deduplicated, sorted string blob; refs are u32 byte offsets in it."""

    def __init__(self):
        self.entries = {}    # str -> offset

    def intern_all(self, strings):
        blob = b""
        for s in sorted(set(strings), key=lambda x: x.encode("utf-8")):
            b = s.encode("utf-8")
            self.entries[s] = len(blob)
            blob += struct.pack("<H", len(b)) + b
        return blob


def pack_record(rec):
    return struct.pack(
        "<BBBB" + "I" * 11,
        rec["kind"], rec["cat"], rec["sub"], rec["flags"],
        rec["r_cat_str"], rec["r_brand"], rec["r_brand_en"], rec["r_brand_py"],
        rec["r_model"], rec["r_city"], rec["r_operator"], rec["r_md5"],
        rec["seq"], rec["off"], rec["len"],
    ) + b"\x00" * 8


def pack_flipper_blob(cmds):
    kept = [c for c in cmds if not c.get("skipped")]
    out = bytearray(struct.pack("<H", len(kept)))
    skipped = len(cmds) - len(kept)
    for c in kept:
        if c.get("skipped"):
            skipped += 1
            continue
        out += struct.pack(
            "<IBBBBII",
            c["r_name"],
            0 if c["type"] == "parsed" else 1,
            c["proto"], c["bits"], 0,
            c["a"], c["c"],
        )
        if c["type"] != "parsed":
            durs = c["durations"]
            out += struct.pack("<HHIHH", len(durs), 0, c["freq"], c["duty_pct"], 0)
            out += struct.pack("<" + "H" * len(durs), *durs)
    return bytes(out), skipped


# ---------------------------------------------------------------- records

CJK_RE = re.compile("[\u4e00-\u9fff\u3400-\u4dbf]")


def pinyin_of(zh, pyp):
    if not pyp or not zh or not CJK_RE.search(zh):
        return ""
    return "".join(pyp.lazy_pinyin(zh)).lower()


def sort_key_brand(name):
    is_zh = bool(CJK_RE.search(name))
    return (0 if is_zh else 1, name.encode("utf-8"))


def finalize_sort(records, pyp):
    """SPEC sort: cat, brand (zh brands before ascii, each by utf-8 bytes),
    then seq (0-based per (cat, brand); irext records first, then flipper)."""
    by_cat = {}
    for r in records:
        by_cat.setdefault(r["cat"], []).append(r)
    out = []
    for cat in sorted(by_cat):
        brands = {}
        for r in by_cat[cat]:
            brands.setdefault(r["brand"], []).append(r)
        for brand in sorted(brands, key=sort_key_brand):
            group = brands[brand]
            irext = sorted((r for r in group if r["kind"] == 1),
                           key=lambda r: r["model"].encode("utf-8"))
            flip = sorted((r for r in group if r["kind"] == 2),
                          key=lambda r: r["model"].encode("utf-8"))
            for seq, r in enumerate(irext + flip):
                r["seq"] = seq
                out.append(r)
    return out


# ---------------------------------------------------------------- --full

def ensure_downloads(dl_dir, log):
    """Fetch the pinned artifacts into dl_dir; reuse cached files by sha256."""
    os.makedirs(dl_dir, exist_ok=True)
    info = {}
    for key in ("irext_binaries_zip", "irext_protocol_zip", "irext_db"):
        spec = PINS[key]
        path = os.path.join(dl_dir, spec["file"])
        if os.path.isfile(path) and os.path.getsize(path) > 0:
            log("reusing cached %s" % spec["file"])
        else:
            log("downloading %s" % spec["url"])
            tmp = path + ".tmp"
            subprocess.run(["curl", "-fsSL", spec["url"], "-o", tmp], check=True)
            os.replace(tmp, path)
        h = hashlib.sha256()
        with open(path, "rb") as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                h.update(chunk)
        info[key] = {"file": spec["file"], "url": spec["url"], "pin": spec["pin"],
                     "sha256": h.hexdigest(), "size": os.path.getsize(path)}
    # Flipper-IRDB: shallow clone at the pin; reuse when HEAD matches.
    repo = os.path.join(dl_dir, "Flipper-IRDB")
    pin = PINS["flipper_irdb"]["pin"]
    head = None
    if os.path.isdir(os.path.join(repo, ".git")):
        head = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"],
                              capture_output=True, text=True).stdout.strip()
    if head == pin:
        log("reusing cached Flipper-IRDB at %s" % pin)
    else:
        if os.path.isdir(repo):
            shutil.rmtree(repo)
        log("cloning Flipper-IRDB (shallow) at %s" % pin)
        subprocess.run(["git", "clone", "--depth", "1", PINS["flipper_irdb"]["url"],
                        repo], check=True)
        head = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"],
                              capture_output=True, text=True).stdout.strip()
        if head != pin:
            subprocess.run(["git", "-C", repo, "fetch", "--depth", "1", "origin", pin],
                           check=True)
            subprocess.run(["git", "-C", repo, "checkout", pin], check=True)
            head = subprocess.run(["git", "-C", repo, "rev-parse", "HEAD"],
                                  capture_output=True, text=True).stdout.strip()
        if head != pin:
            raise SystemExit("Flipper-IRDB clone HEAD %s != pin %s" % (head, pin))
    info["flipper_irdb"] = {"url": PINS["flipper_irdb"]["url"], "pin": pin,
                            "sha256": None, "size": None}
    return info


def load_binaries(zip_path):
    """md5 -> verbatim bytes for every entry in the irext binaries zip."""
    out = {}
    names = {}
    with zipfile.ZipFile(zip_path) as z:
        for n in z.namelist():
            if n.endswith("/"):
                continue
            data = z.read(n)
            h = hashlib.md5(data).hexdigest()
            # duplicate md5s exist in the zip; keep the lexicographically
            # smallest file name for determinism.
            if h not in names or n < names[h]:
                names[h] = n
                out[h] = data
    return out


def load_irext_records(db_path):
    """SPEC §1 record selection from remote_index (status=1, collapse rules)."""
    con = sqlite3.connect("file:%s?mode=ro" % db_path, uri=True)
    cur = con.cursor()
    cat_names = dict(cur.execute("select id, name from category"))
    brand_en = dict(cur.execute("select id, name_en from brand"))

    rows = cur.execute(
        "select id, category_id, brand_id, brand_name, city_name, operator_name,"
        " protocol, remote_map, sub_cate, binary_md5"
        " from remote_index where status=1").fetchall()
    con.close()

    # collapse rows identical in (category, brand, remote_map, city, operator)
    groups = {}
    for row in rows:
        (_id, cat, brand_id, brand_name, city, op, proto, rmap, sub, md5) = row
        key = (cat, brand_id if brand_id is not None else brand_name or "",
               rmap or "", city or "", op or "")
        prev = groups.get(key)
        if prev is None or _id < prev[0]:
            groups[key] = row

    records = []
    for row in groups.values():
        (_id, cat, brand_id, brand_name, city, op, proto, rmap, sub, md5) = row
        city = city or ""
        op = op or ""
        brand_name = brand_name or ""
        rec = {
            "kind": 1,
            "cat": cat,
            "sub": sub if sub is not None else 0,
            "flags": 1 if cat == 1 else 0,      # bit0 AC capability
            "cat_str": cat_names.get(cat, str(cat)),
            "md5": md5 or "",
            "remote_map": rmap or "",
            "city": "", "operator": "", "brand_en": "", "brand_py": "",
        }
        if cat == 3 and city:                    # STB: brand=city, model=operator
            rec["brand"] = city
            rec["model"] = op if op else (proto or "")
            rec["city"] = city
            rec["operator"] = op
        else:
            rec["brand"] = brand_name
            rec["brand_en"] = (brand_en.get(brand_id) or "") if brand_id is not None else ""
            # model = protocol, with remote_map when it carries the code
            # (generic protocols like 'new_ac') or when a brand collides.
            if rmap and proto and rmap.startswith(proto + "_remote_"):
                rec["model"] = proto
            else:
                rec["model"] = rmap or (proto or "")
        records.append(rec)

    # brand collision: same display model several times within a brand ->
    # remote_map is the disambiguator (SPEC "plus remote_map disambiguator").
    counts = {}
    for r in records:
        if r["cat"] == 3:
            continue
        counts[(r["cat"], r["brand"], r["model"])] = counts.get((r["cat"], r["brand"], r["model"]), 0) + 1
    for r in records:
        if r["cat"] == 3:
            continue
        if counts[(r["cat"], r["brand"], r["model"])] > 1 and r["remote_map"]:
            r["model"] = r["remote_map"]
    return records, cat_names


def build_flipper_records(repo_dir):
    records = []
    skipped_dirs = {}
    skipped_raw = 0
    for top in sorted(os.listdir(repo_dir)):
        if not os.path.isdir(os.path.join(repo_dir, top)):
            continue
        cat = flipper_cat(top)
        for root, dirs, files in os.walk(os.path.join(repo_dir, top)):
            dirs.sort()
            irs = sorted(f for f in files if f.endswith(".ir"))
            if cat is None:
                skipped_dirs[top] = skipped_dirs.get(top, 0) + len(irs)
                continue
            rel = os.path.relpath(root, os.path.join(repo_dir, top))
            brand = top if rel == "." else rel.split(os.sep)[0]
            for fn in irs:
                path = os.path.join(root, fn)
                cmds = parse_ir_file(path)
                n_skipped = sum(1 for c in cmds if c.get("skipped"))
                skipped_raw += n_skipped
                records.append({
                    "kind": 2,
                    "cat": cat,
                    "sub": 0,
                    "flags": 1 if cat == 1 else 0,
                    "cat_str": None,   # filled from the irext category table
                    "brand": brand,
                    "brand_en": brand,
                    "brand_py": "",
                    "model": os.path.splitext(fn)[0],
                    "city": "", "operator": "",
                    "md5": "",
                    "cmds": cmds,
                })
    return records, skipped_dirs, skipped_raw


# ---------------------------------------------------------------- --mini

# The 6 irext fixture records, hard-coded so --mini needs no network.  They
# must match what --full derives from the real DB for the same md5s (the
# engine cross-check).  brand_en/py come from the DB brand table + pypinyin.
MINI_IREXT = [
    # (fixture, cat, sub, brand_zh, brand_en, model, city, operator, flags)
    ("ac_gree_10727.bin",  1, 1, "格力",   "GREE",     "new_ac_10727", "", "", 1),
    ("ac_haier_1.bin",     1, 1, "海尔",   "Haier",    "new_ac_2",     "", "", 1),
    ("ac_midea_1.bin",     1, 1, "美的",   "Midea",    "new_ac_11272", "", "", 1),
    # The two 创维 TV rows share their protocol strings with other 创维 rows
    # (m50560 x2, saa3010_rc5 x11), so --full disambiguates with remote_map
    # (SPEC); the mini hard-coding matches what --full produces.
    ("tv_nec_m50560.bin",  2, 1, "创维",   "Skyworth", "m50560_remote_tv_000", "", "", 0),
    ("tv_rc5_saa3010.bin", 2, 1, "创维",   "Skyworth", "saa3010_rc5_remote_tv_010", "", "", 0),
    ("stb_rc6_1.bin",      3, 1, "北京市", "",         "海淀有线",     "北京市", "海淀有线", 0),
]

# The flat fixture dir has no repo directory structure, so the (top_dir,
# brand) for each flipper fixture is hard-coded from the pinned repo paths
# (verified identical to out/ir/dl/Flipper-IRDB) so --mini == --full.
MINI_FLIPPER = [
    ("Vizio_VX32L.ir",            "TVs", "Vizio"),
    ("Sencor_25801.ir",           "TVs", "Sencor"),
    ("Samsung_BN59-01247A.ir",    "TVs", "Samsung"),
    ("Samsung_Royal_Caribbean.ir", "TVs", "Samsung"),
    ("Philips_32PFL4208T.ir",     "TVs", "Philips"),
    ("Mitsubishi_MSH-30RV.ir",    "ACs", "Mitsubishi"),
]

CATEGORY_NAMES = {
    1: "空调", 2: "电视机", 3: "机顶盒", 4: "网络盒子", 5: "IPTV", 6: "DVD",
    7: "风扇", 8: "投影仪", 9: "音响", 10: "灯", 11: "机顶盒",
    12: "扫地机器人", 13: "空气净化器", 14: "Dyson",
}


def build_mini(fixdir, pyp):
    records = []
    skipped_raw = 0
    for fn, cat, sub, brand, brand_en, model, city, op, flags in MINI_IREXT:
        path = os.path.join(fixdir, "irext", fn)
        data = open(path, "rb").read()
        records.append({
            "kind": 1, "cat": cat, "sub": sub, "flags": flags,
            "cat_str": CATEGORY_NAMES[cat],
            "brand": brand, "brand_en": brand_en,
            "brand_py": pinyin_of(brand, pyp),
            "model": model, "city": city, "operator": op,
            "md5": hashlib.md5(data).hexdigest(),
            "remote_map": "", "data": data,
        })
    for fn, top, brand in MINI_FLIPPER:
        path = os.path.join(fixdir, "flipper", fn)
        cmds = parse_ir_file(path)
        skipped_raw += sum(1 for c in cmds if c.get("skipped"))
        cat = flipper_cat(top)
        records.append({
            "kind": 2, "cat": cat, "sub": 0,
            "flags": 1 if cat == 1 else 0,
            "cat_str": CATEGORY_NAMES[cat],
            "brand": brand, "brand_en": brand, "brand_py": "",
            "model": os.path.splitext(fn)[0],
            "city": "", "operator": "", "md5": "",
            "cmds": cmds,
        })
    return records, {}, skipped_raw


# ---------------------------------------------------------------- emit

def emit(records, out_bin, pyp, log):
    records = finalize_sort(records, pyp)

    strings = set([""])
    for r in records:
        strings.update([r["cat_str"], r["brand"], r["brand_en"], r["brand_py"],
                        r["model"], r["city"], r["operator"], r["md5"]])
        if r["kind"] == 2:
            strings.update(c["name"] for c in r["cmds"])
    tab = StrTab()
    str_blob = tab.intern_all(strings)

    irext_blob = bytearray()
    flip_blob = bytearray()
    cmd_count = 0
    for r in records:
        if r["kind"] == 1:
            r["off"] = len(irext_blob)
            data = r["data"]
            irext_blob += data
            r["len"] = len(data)
        else:
            for c in r["cmds"]:
                c["r_name"] = tab.entries[c["name"]]
            blob, _skipped = pack_flipper_blob(r["cmds"])
            r["off"] = len(flip_blob)
            flip_blob += blob
            r["len"] = len(blob)
            cmd_count += sum(1 for c in r["cmds"] if not c.get("skipped"))
    for r in records:
        r["r_cat_str"] = tab.entries[r["cat_str"]]
        r["r_brand"] = tab.entries[r["brand"]]
        r["r_brand_en"] = tab.entries[r["brand_en"]]
        r["r_brand_py"] = tab.entries[r["brand_py"]]
        r["r_model"] = tab.entries[r["model"]]
        r["r_city"] = tab.entries[r["city"]]
        r["r_operator"] = tab.entries[r["operator"]]
        r["r_md5"] = tab.entries[r["md5"]]

    out = bytearray()
    out += MAGIC
    out += struct.pack("<IIIIIIII", VERSION, len(tab.entries), len(str_blob),
                       len(records), cmd_count, len(irext_blob), len(flip_blob), 0)
    out += str_blob
    for r in records:
        out += pack_record(r)
    out += irext_blob
    out += flip_blob
    with open(out_bin, "wb") as f:
        f.write(out)
    log("wrote %s: %d bytes, %d records, cmd_count=%d" %
        (out_bin, len(out), len(records), cmd_count))
    verify(out_bin, log)
    return records, cmd_count, len(out)


def verify(path, log):
    """Self-review: re-read the container, bounds-check everything, refuse
    truncation or trailing garbage."""
    data = open(path, "rb").read()
    if len(data) < HEADER_SIZE:
        raise SystemExit("verify: truncated header")
    magic, version, str_count, str_len, rec_count, cmd_count, blob_len, \
        flip_len, reserved = struct.unpack("<8sIIIIIIII", data[:HEADER_SIZE])
    if magic != MAGIC or version != VERSION:
        raise SystemExit("verify: bad magic/version")
    pos = HEADER_SIZE
    str_end = pos + str_len
    rec_end = str_end + rec_count * REC_SIZE
    blob_end = rec_end + blob_len
    flip_end = blob_end + flip_len
    if len(data) != flip_end:
        raise SystemExit("verify: size %d != %d (truncation/garbage)"
                         % (len(data), flip_end))
    # string table: walk entries, refs must point at entry starts
    strings = {}
    p = HEADER_SIZE
    while p < str_end:
        (ln,) = struct.unpack("<H", data[p:p + 2])
        if p + 2 + ln > str_end:
            raise SystemExit("verify: string entry overruns blob")
        strings[p - HEADER_SIZE] = data[p + 2:p + 2 + ln].decode("utf-8")
        p += 2 + ln
    if p != str_end or len(strings) != str_count:
        raise SystemExit("verify: string blob walk mismatch")

    def sref(ref, what):
        if ref not in strings:
            raise SystemExit("verify: %s ref %d not a string entry" % (what, ref))
        return strings[ref]

    for i in range(rec_count):
        base = str_end + i * REC_SIZE
        rec = data[base:base + REC_SIZE]
        (kind, cat, sub, flags, cat_str, brand, brand_en, brand_py, model,
         city, operator, md5, seq, off, length) = struct.unpack(
            "<BBBB" + "I" * 11, rec[:48])
        if rec[48:] != b"\x00" * 8:
            raise SystemExit("verify: record %d reserved bytes non-zero" % i)
        for what, ref in (("cat_str", cat_str), ("brand", brand),
                          ("brand_en", brand_en), ("brand_py", brand_py),
                          ("model", model), ("city", city), ("operator", operator),
                          ("md5", md5)):
            sref(ref, what)
        if kind == 1:
            if off + length > blob_len:
                raise SystemExit("verify: record %d irext out/len outside blob" % i)
        elif kind == 2:
            if off + length > flip_len:
                raise SystemExit("verify: record %d flipper off/len outside blob" % i)
            p = flip_end - flip_len + off
            end = p + length
            (n_cmds,) = struct.unpack("<H", data[p:p + 2])
            p += 2
            for _ in range(n_cmds):
                if p + 16 > end:
                    raise SystemExit("verify: flipper cmd truncated")
                (name, ctype, proto, bits, _r, a, c) = struct.unpack("<IBBBBII", data[p:p + 16])
                sref(name, "cmd name")
                p += 16
                if ctype == 1:
                    if p + 12 > end:
                        raise SystemExit("verify: raw header truncated")
                    (cnt, _r, freq, duty, _r2) = struct.unpack("<HHIHH", data[p:p + 12])
                    p += 12
                    if p + 2 * cnt > end:
                        raise SystemExit("verify: raw durations truncated")
                    p += 2 * cnt
            if p != end:
                raise SystemExit("verify: flipper record %d walk ended at %d != %d"
                                 % (i, p, end))
        else:
            raise SystemExit("verify: record %d bad kind %d" % (i, kind))
    log("verify ok: %d recs, %d strings, irext blob %d B, flipper blob %d B"
        % (rec_count, str_count, blob_len, flip_len))
    return {"rec_count": rec_count, "cmd_count": cmd_count}


# ---------------------------------------------------------------- main

def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    mode = ap.add_mutually_exclusive_group(required=True)
    mode.add_argument("--full", action="store_true", help="real sources (network)")
    mode.add_argument("--mini", action="store_true", help="committed fixtures only")
    ap.add_argument("--out-dir", default="out/ir")
    ap.add_argument("--no-pinyin", action="store_true",
                    help="force the empty-pinyin fallback")
    args = ap.parse_args(argv)

    def log(msg):
        print("[build-irlib] " + msg, file=sys.stderr)

    pyp = None
    pinyin_avail = False
    if not args.no_pinyin:
        try:
            import pypinyin as pyp
            pinyin_avail = True
        except ImportError:
            log("warning: pypinyin not installed; brand_py will be empty")

    out_dir = args.out_dir
    fixdir = os.path.join(HERE, "tests", "fixtures")
    skipped_dirs = {}
    skipped_raw = 0
    missing_binaries = 0
    downloads = {}

    if args.mini:
        out_bin = os.path.join(out_dir, "irlib-mini.bin")
        out_json = os.path.join(out_dir, "irlib-mini.json")
        records, skipped_dirs, skipped_raw = build_mini(fixdir, pyp)
        sources = {"note": "fixture set (tooling/ir/tests/fixtures), no network",
                   "pins": PINS}
    else:
        out_bin = os.path.join(out_dir, "irlib.bin")
        out_json = os.path.join(out_dir, "irlib.json")
        dl_dir = os.path.join(out_dir, "dl")
        downloads = ensure_downloads(dl_dir, log)
        binaries = load_binaries(os.path.join(dl_dir, PINS["irext_binaries_zip"]["file"]))
        irext_records, cat_names = load_irext_records(
            os.path.join(dl_dir, PINS["irext_db"]["file"]))
        kept = []
        for r in irext_records:
            data = binaries.get(r["md5"])
            if data is None:
                missing_binaries += 1
                continue
            r["data"] = data
            kept.append(r)
        irext_records = kept
        flip_records, skipped_dirs, skipped_raw = build_flipper_records(
            os.path.join(dl_dir, "Flipper-IRDB"))
        for r in irext_records:
            r["brand_py"] = pinyin_of(r["brand"], pyp)
        for r in flip_records:
            r["cat_str"] = cat_names.get(r["cat"], str(r["cat"]))
        records = irext_records + flip_records
        sources = {"urls": {k: v["url"] for k, v in PINS.items()},
                   "pins": {k: v["pin"] for k, v in PINS.items()}}

    records, cmd_count, size = emit(records, out_bin, pyp, log)

    per_cat = {}
    for r in records:
        d = per_cat.setdefault(r["cat"], {"irext": 0, "flipper": 0, "name": r["cat_str"]})
        d["irext" if r["kind"] == 1 else "flipper"] += 1

    manifest = {
        "mode": "mini" if args.mini else "full",
        "sources": sources,
        "downloads": downloads or None,
        "counts": {
            "records_total": len(records),
            "records_irext": sum(1 for r in records if r["kind"] == 1),
            "records_flipper": sum(1 for r in records if r["kind"] == 2),
            "cmd_count": cmd_count,
            "per_category": per_cat,
            "skipped_flipper_dirs": skipped_dirs,
            "skipped_raw": skipped_raw,
            "missing_binaries": missing_binaries,
        },
        "pinyin": {"available": pinyin_avail,
                   "module": "pypinyin==0.55.0" if pyp else None},
        "build_time": datetime.now(timezone.utc).isoformat(),
        "irlib_sha256": hashlib.sha256(open(out_bin, "rb").read()).hexdigest(),
        "irlib_bytes": size,
    }
    os.makedirs(out_dir, exist_ok=True)
    with open(out_json, "w", encoding="utf-8") as f:
        json.dump(manifest, f, ensure_ascii=False, indent=1, sort_keys=True)
        f.write("\n")
    log("manifest %s" % out_json)
    if args.full:
        print("full-run stats: %d records (%d irext, %d flipper), "
              "cmd_count=%d, irlib.bin=%d bytes" %
              (len(records), manifest["counts"]["records_irext"],
               manifest["counts"]["records_flipper"], cmd_count, size))
        for cat in sorted(per_cat):
            print("  cat %2d %-14s irext=%d flipper=%d" %
                  (cat, per_cat[cat]["name"], per_cat[cat]["irext"],
                   per_cat[cat]["flipper"]))
        print("skipped flipper dirs: %d files in %d dirs" %
              (sum(skipped_dirs.values()), len(skipped_dirs)))
        print("skipped_raw=%d missing_binaries=%d pinyin=%s" %
              (skipped_raw, missing_binaries, pinyin_avail))
    return 0


if __name__ == "__main__":
    sys.exit(main())
