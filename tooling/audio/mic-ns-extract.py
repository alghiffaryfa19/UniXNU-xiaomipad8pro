#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""ADSP hardware Fluence (mic-ns1: package/PianoAudio/AudioMicNs.h, docs/drivers/audio.md section 17), made on the owner's Mac from
the owner's own copies. Their contents are never committed, printed or put in a published image.

  mic-ns-extract.py params ACDB OUT   every parameter of the default calibration (the table without calibration keys) of the TX
                                      device-pp subgraph 0xb000003c (Fluence Endfire, NS module 0x07001033; graph keys DEVICETX
                                      0xA3000000 = handset-mic 0xA3000004, STREAMTX 0xB1000000 = PCM record 0xB1000001, INSTANCE
                                      0xAB000000 = 1, DEVICEPP_TX 0xAD000000 = Endfire 0xAD000003 — the DMIC0+DMIC2 record pair),
                                      for the fourteen module instances PianoAudio opens (MFC x2 0x417a/0x417b, mux 0x417c, LOG x3
                                      0x417d/0x417e/0x417f, Endfire NS 0x4180, GAIN 0x43e7, WNR 0x43e8, HPF x3 0x43e9/0x43ea/0x43eb,
                                      AGC 0x43ec, SPLITTER 0x46fb), written as mic-ns.bin. Two entries are left out, never written:
                                      the input MFC 0x417a's output media format (the placeholder of the ACDB; the driver sends its
                                      own 48 kHz / 16 bit / 2 ch FL FR) and every persistent parameter of the PPTC table (the DSP
                                      serves those itself; 0x80011d8 of the NS). With them the file carries 54 parameters, 8564
                                      bytes, the two Endfire models among them (0x800106f 2956 B and 0x8001071 4096 B).
  mic-ns-extract.py check FILE        a mic-ns.bin's structure and the driver's checks (counts and sizes printed, no byte)
  mic-ns-extract.py --self-test       the reader, the writer and every check against a synthetic device-pp ACDB

mic-ns.bin (little endian, the shape of spk-prot.bin): u32 magic 'PMNS' (0x534e4d50), u32 version 1, u32 count, u32 0; then per
parameter u32 module instance id, u32 parameter id, u32 size, the size bytes zero-padded to 4. Nothing after the last entry. Only the
fourteen instance ids above are accepted, the input MFC's output media format and every persistent parameter are refused, and at least
one parameter of the Endfire NS 0x4180 must be there (another ACDB than the one the graph data in AudioMicNs.h came from).

The ACDB container, as the AudioReach graph services' file format (BSD-3-Clause-Clear) defines it and read here as a specification:
a 12-byte header, then chunks {4-byte id, u32 length, data}. GKVT {u32 tables; {u32 nkeys, nentries; {keyid[nkeys], GKVL offset}}}
and GKVL {nkeys, nentries; {value[nkeys], subgraph-list POOL offset, subgraph-data POOL offset}} find a graph by its keys (sorted
ascending); POOL+list {size, n; {sg, ndst, dst[]}}; POOL+data {size, n; {sg, size; u32 driver size, driver props; u32 SPF size,
{iid, pid, size, data padded to 8}}} holds the APM graph-open parameters (MODULES_LIST 0x08001002: {n; {sg, container, n;
{module, iid}}}). Calibration: CSLU {n; {sg, ntables; {CAKT offset, CDLU offset}}}, CAKT {nkeys, keyid[]}, CDLU {nkeys, nrows;
{value[nkeys], CDDE offset, CDDO offset, list offset}}, CDDE {n; {iid, pid}}, CDDO {n; POOL offset}, POOL+offset {u32 size, data};
PPTC {n; persistent pid[]}.
"""
import argparse
import struct
import sys
from pathlib import Path

MAGIC, VERSION = 0x534e4d50, 1
MAX_ENTRIES, MAX_PARAM = 64, 16384
HS_GKV = {0xA3000000: 0xA3000004, 0xB1000000: 0xB1000001, 0xAB000000: 1, 0xAD000000: 0xAD000003}
SG_HS = 0xb000003c
# the modules PianoAudio opens (AudioMicNs.c's tables): instance -> (module id, subgraph)
MODULES = {
    0x417a: (0x07001015, SG_HS), 0x417b: (0x07001015, SG_HS), 0x417c: (0x07001028, SG_HS),
    0x417d: (0x0700101A, SG_HS), 0x417e: (0x0700101A, SG_HS), 0x417f: (0x0700101A, SG_HS),
    0x4180: (0x07001033, SG_HS), 0x43e7: (0x07001002, SG_HS), 0x43e8: (0x07001068, SG_HS),
    0x43e9: (0x07001014, SG_HS), 0x43ea: (0x07001014, SG_HS), 0x43eb: (0x07001014, SG_HS),
    0x43ec: (0x07001017, SG_HS), 0x46fb: (0x07001011, SG_HS),
}
IID_MFC_IN, PID_MFC_OUTPUT = 0x417a, 0x08001024
IID_NS = 0x4180
NS_MODEL_PIDS = (0x800106f, 0x8001071)


class AcdbError(Exception):
    pass


class Acdb:
    """The ACDB reader (the same as spk-prot-extract.py's, read as a specification only)."""
    def __init__(self, data):
        self.d = data
        self.chunks = {}
        off = 12
        while off + 8 <= len(data):
            cid = data[off:off + 4].decode('latin1')
            length = self.u32(off + 4)
            if off + 8 + length > len(data):
                raise AcdbError(f'chunk {cid!r} runs past the end')
            if cid in self.chunks:
                raise AcdbError(f'duplicate chunk {cid!r}')
            self.chunks[cid] = (off + 8, length)
            off += 8 + length
        if off < len(data):
            raise AcdbError('truncated chunk header')
        for need in ('GKVT', 'GKVL', 'POOL', 'CSLU', 'CAKT', 'CDLU', 'CDDE', 'CDDO'):
            if need not in self.chunks:
                raise AcdbError(f'no {need} chunk: not an ACDB of this format')

    def u32(self, off, n=1, *, end=None):
        if end is None:
            end = len(self.d)
        if off < 0 or off + 4 * n > end:
            raise AcdbError(f'read past the end at {off:#x}')
        v = struct.unpack_from(f'<{n}I', self.d, off)
        return v if n > 1 else v[0]

    def words(self, off, n, *, end):
        if n > 1:
            return list(self.u32(off, n, end=end))
        return [self.u32(off, end=end)] if n == 1 else []

    def end(self, chunk):
        base, length = self.chunks[chunk]
        return base + length

    def at(self, chunk, off=0):
        base, length = self.chunks[chunk]
        if not 0 <= off < length:
            raise AcdbError(f'{chunk}+{off:#x} outside the chunk')
        return base + off

    def find_graph(self, gkv):
        keys = tuple(sorted(gkv))
        vals = tuple(gkv[k] for k in keys)
        o = self.at('GKVT')
        end = self.end('GKVT')
        tables = self.u32(o, end=end)
        o += 4
        for _ in range(tables):
            nk, ne = self.u32(o, 2, end=end)
            o += 8
            for e in range(ne):
                row = self.words(o + e * (nk + 1) * 4, nk + 1, end=end)
                if nk == len(keys) and tuple(row[:nk]) == keys:
                    lut = self.at('GKVL', row[nk])
                    lut_end = self.end('GKVL')
                    lk, ln = self.u32(lut, 2, end=lut_end)
                    for r in range(ln):
                        v = self.words(lut + 8 + r * (lk + 2) * 4, lk + 2, end=lut_end)
                        if tuple(v[:lk]) == vals:
                            return v[lk], v[lk + 1]
            o += ne * (nk + 1) * 4
        raise AcdbError('graph keys ' + ' '.join(f'{k:#x}={v:#x}' for k, v in sorted(gkv.items())) + ' not found')

    def subgraphs(self, list_off):
        o = self.at('POOL', list_off)
        end = self.end('POOL')
        _, n = self.u32(o, 2, end=end)
        o += 8
        out = []
        for _ in range(n):
            sg, nd = self.u32(o, 2, end=end)
            out.append(sg)
            o += 8 + 4 * nd
            if o > end:
                raise AcdbError('subgraph destinations run past POOL')
        return out

    def spf_blocks(self, data_off, want_sg):
        """Yield (parameter ID, payload offset, payload end) within a subgraph."""
        o = self.at('POOL', data_off)
        pool_end = self.end('POOL')
        _, n = self.u32(o, 2, end=pool_end)
        o += 8
        for _ in range(n):
            sg, size = self.u32(o, 2, end=pool_end)
            o += 8
            end = o + size
            if end > pool_end:
                raise AcdbError('subgraph data runs past POOL')
            if sg == want_sg:
                p = o + 4 + self.u32(o, end=end)  # past the driver properties
                spf_end = p + 4 + self.u32(p, end=end)
                if spf_end > end:
                    raise AcdbError('SPF data runs past the subgraph')
                p += 4
                while p < spf_end:
                    _, pid, psz = self.u32(p, 3, end=spf_end)
                    p += 12
                    next_block = p + psz + (-psz % 8)
                    if next_block > spf_end:
                        raise AcdbError('truncated SPF parameter')
                    yield pid, p, p + psz
                    p = next_block
                return
            o = end
        raise AcdbError(f'subgraph {want_sg:#x} has no data in this graph')

    def modules(self, data_off, want_sg):
        """The (module, iid) pairs of want_sg's MODULES_LIST."""
        mods = []
        for pid, start, end in self.spf_blocks(data_off, want_sg):
            if pid != 0x08001002:
                continue
            count = self.u32(start, end=end)
            q = start + 4
            for _ in range(count):
                _, _, nm = self.u32(q, 3, end=end)
                pairs = self.words(q + 12, 2 * nm, end=end)
                mods.extend(zip(pairs[0::2], pairs[1::2]))
                q += 12 + 8 * nm
        return mods

    def persistent(self):
        if 'PPTC' not in self.chunks:
            return set()
        o = self.at('PPTC')
        end = self.end('PPTC')
        return set(self.words(o + 4, self.u32(o, end=end), end=end))

    def default_cal(self, want_sg):
        """[(iid, pid, bytes)] of want_sg's calibration table without keys."""
        o = self.at('CSLU')
        end = self.end('CSLU')
        n = self.u32(o, end=end)
        o += 4
        for _ in range(n):
            sg, ne = self.u32(o, 2, end=end)
            o += 8
            tables = [self.u32(o + 8 * k, 2, end=end) for k in range(ne)]
            o += 8 * ne
            if sg != want_sg:
                continue
            for cakt, cdlu in tables:
                if self.u32(self.at('CAKT', cakt), end=self.end('CAKT')):
                    continue                     # keyed by a calibration key: not the default table
                lut = self.at('CDLU', cdlu)
                lut_end = self.end('CDLU')
                nk, rows = self.u32(lut, 2, end=lut_end)
                if nk or rows != 1:
                    raise AcdbError(f'subgraph {want_sg:#x}: a default table with {rows} rows')
                cdde, cddo, _ = self.u32(lut + 8, 3, end=lut_end)
                de, do = self.at('CDDE', cdde), self.at('CDDO', cddo)
                de_end, do_end, pool_end = self.end('CDDE'), self.end('CDDO'), self.end('POOL')
                nd, nt = self.u32(de, end=de_end), self.u32(do, end=do_end)
                if nt > (do_end - do - 4) // 4:
                    raise AcdbError('truncated CDDO offsets')
                out = []
                for k in range(nd):
                    iid, pid = self.u32(de + 4 + 8 * k, 2, end=de_end)
                    pool = self.u32(do + 4 + 4 * k, end=do_end) if k < nt else 0xffffffff
                    if pool == 0xffffffff:
                        continue                 # no data for this pair
                    po = self.at('POOL', pool)
                    size = self.u32(po, end=pool_end)
                    if po + 4 + size > pool_end:
                        raise AcdbError('truncated POOL parameter')
                    out.append((iid, pid, self.d[po + 4:po + 4 + size]))
                return out
            raise AcdbError(f'subgraph {want_sg:#x} has no default calibration table')
        raise AcdbError(f'subgraph {want_sg:#x} has no calibration')


def collect(acdb):
    """The device-pp subgraph's entries, in the ACDB's order, after every structural check. The input MFC's output media format
    (the driver sends its own) and the persistent parameters (the DSP serves them itself) are left out, never written."""
    list_off, data_off = acdb.find_graph(HS_GKV)
    if SG_HS not in acdb.subgraphs(list_off):
        raise AcdbError(f'subgraph {SG_HS:#x} is not in its graph')
    mods = dict((iid, mid) for mid, iid in acdb.modules(data_off, SG_HS))
    for iid, (mid, msg) in MODULES.items():
        if msg == SG_HS and mods.get(iid) != mid:
            raise AcdbError(f'subgraph {SG_HS:#x}: instance {iid:#x} is not module {mid:#x} (the graph data PianoAudio sends is not this ACDB\'s)')
    persistent = acdb.persistent()
    entries, skipped = [], []
    seen = set()
    for iid, pid, data in acdb.default_cal(SG_HS):
        if iid not in MODULES:
            continue                         # a module PianoAudio does not open
        if (iid, pid) in seen:
            raise AcdbError(f'{iid:#x}/{pid:#x} twice')
        seen.add((iid, pid))
        if (iid, pid) == (IID_MFC_IN, PID_MFC_OUTPUT):
            skipped.append(f'{iid:#x}/{pid:#x} (the driver sends its own)')
            continue
        if pid in persistent:
            skipped.append(f'{iid:#x}/{pid:#x} (persistent: the DSP serves it itself)')
            continue
        entries.append((iid, pid, bytes(data)))
    check_entries(entries)
    return entries, skipped


def check_entries(entries):
    if not 1 <= len(entries) <= MAX_ENTRIES:
        raise AcdbError(f'{len(entries)} parameters (1..{MAX_ENTRIES})')
    seen = set()
    ns = 0
    for iid, pid, data in entries:
        if iid not in MODULES:
            raise AcdbError(f'instance {iid:#x} is not in the Endfire device-pp subgraph')
        if (iid, pid) == (IID_MFC_IN, PID_MFC_OUTPUT):
            raise AcdbError('the input MFC\'s output media format (the driver sends its own)')
        if (iid, pid) in seen:
            raise AcdbError(f'{iid:#x}/{pid:#x} twice')
        seen.add((iid, pid))
        if not 1 <= len(data) <= MAX_PARAM:
            raise AcdbError(f'{iid:#x}/{pid:#x}: {len(data)} bytes (1..{MAX_PARAM})')
        ns += iid == IID_NS
    if not ns:
        raise AcdbError(f'no parameter of the Endfire NS {IID_NS:#x} (not the device-pp calibration)')


def pack(entries):
    out = bytearray(struct.pack('<4I', MAGIC, VERSION, len(entries), 0))
    for iid, pid, data in entries:
        out += struct.pack('<3I', iid, pid, len(data)) + data + bytes(-len(data) % 4)
    return bytes(out)


def unpack(blob):
    if len(blob) < 16:
        raise AcdbError('shorter than the header')
    magic, version, count, zero = struct.unpack_from('<4I', blob)
    if magic != MAGIC or version != VERSION or zero:
        raise AcdbError('not a PMNS version 1 file')
    o, entries = 16, []
    for _ in range(count):
        if o + 12 > len(blob):
            raise AcdbError('truncated')
        iid, pid, size = struct.unpack_from('<3I', blob, o)
        o += 12
        padded = size + (-size % 4)
        if o + padded > len(blob):
            raise AcdbError('truncated parameter')
        entries.append((iid, pid, blob[o:o + size]))
        o += padded
    if o != len(blob):
        raise AcdbError('bytes after the last parameter')
    check_entries(entries)
    return entries


def summary(entries, skipped=()):
    per = {}
    for iid, _, d in entries:
        per[iid] = per.get(iid, 0) + len(d)
    text = (f'{len(entries)} parameters, {sum(len(d) for _, _, d in entries)} bytes; '
            + ', '.join(f'{i:#x}: {n}' for i, n in sorted(per.items())))
    if skipped:
        text += '; left out: ' + ', '.join(skipped)
    return text


def write_private(path, data):
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(path.suffix + '.tmp')
    tmp.write_bytes(data)
    tmp.chmod(0o600)
    tmp.replace(path)


# ------------------------------------------------------------------------------------------------------------------- self-test
def synthetic_acdb(modules_override=None, cal_extra=(), keyed_only=False, ns=True):
    """A minimal ACDB in this format: the handset-Endfire graph, its module list, a default and a keyed calibration table.
    Synthetic values only."""
    pool = bytearray()

    def pool_put(b):
        off = len(pool)
        pool.extend(b)
        return off

    def sg_data(sg, mods):
        spf = bytearray()
        body = struct.pack('<I', 1) + struct.pack('<3I', sg, 0xe0000048, len(mods)) + \
            b''.join(struct.pack('<2I', m, i) for m, i in mods)
        spf += struct.pack('<3I', 1, 0x08001002, len(body)) + body + bytes(-len(body) % 8)
        spf += struct.pack('<3I', 1, 0x08001004, 4) + struct.pack('<I', 0) + bytes(4)
        drv = struct.pack('<2I', sg, 0)
        one = struct.pack('<I', len(drv)) + drv + struct.pack('<I', len(spf)) + spf
        return struct.pack('<2I', sg, len(one)) + one

    mods = [(m, i) for i, (m, s) in MODULES.items()]
    if modules_override:
        mods = modules_override
    sg_list = pool_put(struct.pack('<2I', 0, 1) + struct.pack('<2I', SG_HS, 0))
    sg_data_off = pool_put(struct.pack('<2I', 0, 1) + sg_data(SG_HS, mods))
    other = [(0x07001000, 0x40bd)]
    sgs = [(0xb0000023, other), (SG_HS, mods)]
    list2 = pool_put(struct.pack('<2I', 0, 2) + b''.join(struct.pack('<2I', s, 0) for s, _ in sgs))
    data2 = pool_put(struct.pack('<2I', 0, 2) + b''.join(sg_data(s, m) for s, m in sgs))
    # GKVT / GKVL: one table per key count
    gkvl = bytearray()
    gkvt_tables = []
    for gkv, lo, do in ((HS_GKV, sg_list, sg_data_off), ({0xA3000000: 0xA3000001}, list2, data2)):
        keys = sorted(gkv)
        off = len(gkvl)
        gkvl += struct.pack('<2I', len(keys), 1) + struct.pack(f'<{len(keys)}I', *[gkv[k] for k in keys]) + \
            struct.pack('<2I', lo, do)
        gkvt_tables.append((keys, off))
    gkvt = struct.pack('<I', len(gkvt_tables)) + b''.join(struct.pack('<2I', len(k), 1) + struct.pack(f'<{len(k)}I', *k) +
                                                          struct.pack('<I', o) for k, o in gkvt_tables)

    def val(n, seed):
        return bytes((seed * 7 + i * 13) & 0xff for i in range(n))
    ns_cal = [(IID_NS, 0x8001026, struct.pack('<I', 1)), (IID_NS, 0x800106e, val(248, 1)),
              (IID_NS, 0x800106f, val(2956, 2)), (IID_NS, 0x8001070, val(52, 3)), (IID_NS, 0x8001071, val(4096, 4)),
              (IID_NS, 0x80011d8, val(86, 5))]      # persistent in the real ACDB's PPTC (below): left out
    other_cal = [(0x417a, 0x0800101f, val(4, 6)), (0x417a, PID_MFC_OUTPUT, struct.pack('<IHH', 0xffffffff, 16, 0xffff)),
                 (0x417a, 0x0800104d, val(12, 7)), (0x417c, 0x08001a60, val(4, 8))]
    cal = ns_cal + other_cal
    if not ns:
        cal = [e for e in cal if e[0] != IID_NS]
    cal += list(cal_extra)
    cakt = bytearray(struct.pack('<I', 0))                 # offset 0: no keys
    keyed = len(cakt)
    cakt += struct.pack('<2I', 1, 0xA4000000)
    cdlu, cdde, cddo = bytearray(), bytearray(), bytearray()

    def table(entries, nkeys):
        de, do = len(cdde), len(cddo)
        cdde.extend(struct.pack('<I', len(entries)) + b''.join(struct.pack('<2I', i, p) for i, p, _ in entries))
        cddo.extend(struct.pack('<I', len(entries)) + b''.join(struct.pack('<I', pool_put(struct.pack('<I', len(d)) + d))
                                                               for _, _, d in entries))
        lo = len(cdlu)
        cdlu.extend(struct.pack('<2I', nkeys, 1) + (struct.pack('<I', 0xf) if nkeys else b'') + struct.pack('<3I', de, do, 0))
        return lo
    cslu = bytearray(struct.pack('<I', 2))
    for sg in (0xb0000023, SG_HS):
        decoy = table(cal[:1], 1)
        tables = [(keyed, decoy)] + ([] if keyed_only else [(0, table(cal, 0))])
        cslu += struct.pack('<2I', sg, len(tables)) + b''.join(struct.pack('<2I', a, b) for a, b in tables)
    chunks = [('GKVT', gkvt), ('GKVL', gkvl), ('CSLU', cslu), ('CAKT', cakt), ('CDLU', cdlu), ('CDDE', cdde), ('CDDO', cddo),
              ('PPTC', struct.pack('<2I', 2, 0x080011d4) + struct.pack('<I', 0x80011d8)), ('POOL', pool)]
    return bytes(12) + b''.join(c.encode() + struct.pack('<I', len(b)) + bytes(b) for c, b in chunks), cal


def self_test():
    checks = 0

    def check(cond, what):
        nonlocal checks
        if not cond:
            raise SystemExit(f'self-test FAILED: {what}')
        checks += 1

    blob, cal = synthetic_acdb()
    entries, skipped = collect(Acdb(blob))
    want = [(i, p, bytes(d)) for i, p, d in cal
            if (i, p) != (IID_MFC_IN, PID_MFC_OUTPUT) and p != 0x80011d8]
    check(entries == want, 'the default table, the MFC output and the persistent parameter left out, in order')
    check(len(skipped) == 2, 'both left-out entries reported')
    check(any(i == IID_NS and p in NS_MODEL_PIDS for i, p, _ in entries), 'the Endfire models are among the entries')
    packed = pack(entries)
    check(unpack(packed) == entries, 'pack/unpack round trip')
    check(packed[:4] == b'PMNS' and struct.unpack_from('<I', packed, 8)[0] == len(entries), 'the header')
    check(len(packed) == 16 + sum(12 + len(d) + (-len(d) % 4) for _, _, d in entries), 'the size')
    acdb = Acdb(blob)
    _, data_off = acdb.find_graph(HS_GKV)
    module_start = next(start for pid, start, _ in acdb.spf_blocks(data_off, SG_HS) if pid == 0x08001002)
    short_modules = bytearray(blob)
    struct.pack_into('<I', short_modules, module_start - 4, 4)
    _, _, last = cal[-1]
    last_size = len(blob) - len(last) - 4
    short_pool = bytearray(blob)
    struct.pack_into('<I', short_pool, last_size, len(last) + 1)
    short_offsets = bytearray(blob)
    last_offsets = acdb.end('CDDO') - 4 * (len(cal) + 1)
    struct.pack_into('<I', short_offsets, last_offsets, len(cal) + 1)
    for bad, why in ((short_offsets, 'truncated CDDO offsets'), (blob + b'POOL', 'truncated chunk header'),
                     (short_modules, 'read past the end'), (short_pool, 'truncated POOL parameter')):
        try:
            collect(Acdb(bad))
        except AcdbError as e:
            check(why in str(e), f'refused for {why} ({e})')
        else:
            check(False, f'refused: {why}')
    for bad, what in ((synthetic_acdb(keyed_only=True)[0], 'default calibration'),
                      (synthetic_acdb(ns=False)[0], 'no parameter of the Endfire NS'),
                      (synthetic_acdb(modules_override=[(0x07001015, 0x417a)])[0], 'is not module'),
                      (synthetic_acdb(cal_extra=[(IID_MFC_IN, PID_MFC_OUTPUT, bytes(8))])[0], 'twice'),
                      (synthetic_acdb(cal_extra=[(IID_NS, 0x800106e, bytes(248))])[0], 'twice'),
                      (synthetic_acdb(cal_extra=[(IID_NS, 0x8001000, bytes(MAX_PARAM + 1))])[0], 'bytes'),
                      ({0xA3000000: 0xA3000002}, 'graph keys')):
        try:
            if isinstance(bad, dict):
                Acdb(synthetic_acdb()[0]).find_graph(bad)
            else:
                collect(Acdb(bad))
            check(False, f'refused: {what}')
        except AcdbError as e:
            check(what in str(e), f'refused for {what} ({e})')
    for bad in (packed[:-4], packed + bytes(4), b'PMNQ' + packed[4:], packed[:8] + struct.pack('<I', 65) + packed[12:]):
        try:
            unpack(bad)
            check(False, 'a damaged file refused')
        except AcdbError:
            check(True, '')
    with_mfc = pack(entries + [(IID_MFC_IN, PID_MFC_OUTPUT, bytes(8))])
    try:
        unpack(with_mfc)
        check(False, 'a file with the driver-owned MFC output refused')
    except AcdbError as e:
        check('output media format' in str(e), f'the driver-owned MFC output refused ({e})')
    try:
        unpack(pack(entries + [(0x4190, 0x8001026, bytes(4))]))
        check(False, 'a file with a foreign instance refused')
    except AcdbError as e:
        check('not in the Endfire' in str(e), f'a foreign instance refused ({e})')
    print(f'PASS mic-ns-extract self-test: {checks} checks')


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--self-test', action='store_true')
    sub = p.add_subparsers(dest='command')
    s = sub.add_parser('params')
    s.add_argument('acdb', type=Path)
    s.add_argument('out', type=Path)
    s = sub.add_parser('check')
    s.add_argument('file', type=Path)
    a = p.parse_args()
    try:
        if a.self_test:
            return self_test()
        if a.command == 'params':
            entries, skipped = collect(Acdb(a.acdb.read_bytes()))
            data = pack(entries)
            write_private(a.out, data)
            print(f'{a.out.name}: {len(data)} bytes: {summary(entries, skipped)}')
        elif a.command == 'check':
            print(f'{a.file.name}: {summary(unpack(a.file.read_bytes()))}: the driver\'s checks pass')
        else:
            p.print_help()
            return 2
    except (AcdbError, OSError) as e:
        raise SystemExit(f'Error: {e}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
