#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
"""Audit PianoIR's setPowerState in the built kext object or a KC: every touch of the GCC map must be gGcc-guarded.

    check-pianoir-setpower.py PIANOIR.o | KC.bin [--verbose]

PianoIR's setPowerState(kOn) can run before the worker thread's run() has mapped GCC (the power tree's initial
change races the worker) and after run()'s bail-unmap, so the path must not touch the bus through gGcc.va - the
ab-0449 abort was rd32(NULL + kGccVote) from exactly this path (host-checks/20261201-pianoir/ANALYSIS.md). The
kOff path and the thread teardown already guard their touches with `if (gGcc.va)`; this check requires the same
shape - a load of the gGcc map pointer followed by cbz/cbnz (or tbz/tbnz) on the loaded register, dominating the
touch and taken to the skip side - on every path to (a) a bl of geniClocks / programS7Clock / releaseVotes, the
three out-of-line callees that deref the map, and (b) any inlined ldr/str through the map pointer, inside
setPowerState. Only setPowerState is audited: run() maps first and transmits are gated by gBusUp, which only a
successful bring-up sets.

Symbol mode (a relocatable PianoIR.o, the build gate): llvm-objdump -dr; the callees by their local symbols
(12_GLOBAL__N_1 geniClocks/programS7Clock/releaseVotes), the guard loads by the gGcc anchor relocations (clang
emits gGccE.0/gGccE.1 per-field anchors; both are null iff unmapped).

KC mode (a stripped MH_FILESET kernelcache): the entry by its fileset identifier (substring PianoIR); geniClocks
as the function holding the kGccVote constant (0x52010: movz wN, #0x2010 / movk wN, #5, lsl #16); the map global
from the crash shape it feeds (adrp/ldr of the pointer, add of the vote register, ldr through it); the
map-touching functions as those that deref the pointer directly; setPowerState as the geniClocks caller whose
prologue dispatches the state (cmp x1, #1). Disassembly is llvm-mc (PIANOIR_LLVM_MC overrides the path).
"""
import argparse
import bisect
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

GENICLOCKS = '__ZN12_GLOBAL__N_110geniClocksEv'
PROGRAMS7CLOCK = '__ZN12_GLOBAL__N_114programS7ClockEv'
RELEASEVOTES = '__ZN12_GLOBAL__N_112releaseVotesEv'
SETPOWERSTATE = '__ZN7PianoIR13setPowerStateEmP9IOService'
GCC_ANCHOR = 'gGccE'   # both gGccE.0 (the map object) and gGccE.1 (its va field) are null iff unmapped
CALLEES = {GENICLOCKS: 'geniClocks', PROGRAMS7CLOCK: 'programS7Clock', RELEASEVOTES: 'releaseVotes'}
MAX_PROLOGUE = 16   # instructions of prologue searched for the state dispatch

RE_ADRP_ABS = re.compile(r'adrp (x\d+), 0x([0-9a-f]+)$')     # llvm-objdump: absolute page target
RE_ADRP_REL = re.compile(r'adrp (x\d+), #?(-?\d+)$')           # llvm-mc: signed byte displacement
RE_LD = re.compile(r'(?:ld|st)(?:ur)?[rbh]?\s+(w\d+|x\d+), \[(x\d+)(?:, (?:#)?(?:0x[0-9a-f]+|-?\d+))?'
                   r'(?:, [a-z0-9 #]+)?\]$')
RE_CBXZ = re.compile(r'cb(n?z) ((?:w|x)\d+)')
RE_TBXZ = re.compile(r'tb(n?z) (w\d+), #\d+')
RE_BL_ABS = re.compile(r'bl 0x[0-9a-f]+$')
RE_BL_REL = re.compile(r'bl #?(-?\d+)$')
RE_BR_ABS = re.compile(r'b(?:\.\w+)? (0x[0-9a-f]+)$')
RE_BR_REL = re.compile(r'b(?:\.\w+)? #?(-?\d+)$')
RE_CBXZ_T_ABS = re.compile(r'cb(?:n?z) (?:(?:w|x)\d+), (0x[0-9a-f]+)$')
RE_CBXZ_T_REL = re.compile(r'cb(?:n?z) (?:(?:w|x)\d+), #?(-?\d+)$')
RE_TBXZ_T_ABS = re.compile(r'tb(?:n?z) w\d+, #\d+, (0x[0-9a-f]+)$')
RE_TBXZ_T_REL = re.compile(r'tb(?:n?z) w\d+, #\d+, #?(-?\d+)$')
RE_CMP1 = re.compile(r'cmp [wx]1, #1$')
RE_MOVZ = re.compile(r'movz? w(\d+), #(?:0x2010|8208)\b')
RE_MOVK = re.compile(r'movk w(\d+), #(?:0x)?5, lsl #16')
RE_ADD3 = re.compile(r'add (x\d+), (x\d+), (?:w|x)?(\d+)$')
RE_LD_IMM = re.compile(r'#(0x[0-9a-f]+|-?\d+)')


def num(text):
    return int(text, 16) if text.startswith('0x') else int(text, 0)


def strip_comment(text):
    return re.sub(r'\s+', ' ', text.split(';', 1)[0]).strip()


# ---------------------------------------------------------------------------------------------------------- the IR model
class Block:
    def __init__(self, start):
        self.start = start
        self.insns = []      # (addr, text)
        self.succ = {}       # 't' / 'f' -> target addr


class Function:
    def __init__(self, name, start):
        self.name = name
        self.start = start
        self.blocks = []

    def block_of(self, addr):
        return next((b for b in self.blocks if b.start <= addr < b.start + 4 * len(b.insns)), None)


def branch_of(text, addr, absolute):
    """(taken, fallthrough) of a terminator; (None, addr+4) for a non-terminator (bl falls through)."""
    if text == 'ret' or text.startswith(('br ', 'braa ', 'blraa ', 'brk')):
        return None, None
    for pattern, rel in ((RE_CBXZ_T_ABS, False), (RE_CBXZ_T_REL, True),
                         (RE_TBXZ_T_ABS, False), (RE_TBXZ_T_REL, True)):
        m = pattern.match(text)
        if m:
            target = num(m.group(1)) if not rel else addr + int(m.group(1))
            return target, addr + 4
    for pattern, rel in ((RE_BR_ABS, False), (RE_BR_REL, True)):
        m = pattern.match(text)
        if m:
            target = num(m.group(1)) if not rel else addr + int(m.group(1))
            return target, None
    return None, addr + 4


def build_blocks(items, entry, absolute):
    """items: [(addr, text)] of one function in address order -> the Function with its CFG blocks."""
    fn = Function('', entry)
    leaders = {entry}
    for addr, text in items:
        taken, fall = branch_of(text, addr, absolute)
        if taken is not None:
            leaders.add(taken)
            if fall is not None:
                leaders.add(fall)   # a conditional branch's fallthrough always starts its own block
        elif fall is not None and fall != addr + 4:
            leaders.add(fall)
    blocks = {a: Block(a) for a in sorted(leaders) if a <= items[-1][0]}
    current = None
    for addr, text in items:
        if addr in blocks:
            if current is not None:   # the open block falls through into this leader
                current.succ['f'] = addr
                fn.blocks.append(current)
            current = blocks[addr]
        if current is None:
            continue
        current.insns.append((addr, text))
        taken, fall = branch_of(text, addr, absolute)
        if taken is not None:
            current.succ['t'] = taken
            if fall is not None:
                current.succ['f'] = fall
        if taken is not None or fall is None:   # a terminator: a branch, or ret / no successor
            fn.blocks.append(current)
            current = None
    if current is not None:
        fn.blocks.append(current)
    return fn


def dominators(fn):
    entry = fn.blocks[0].start
    starts = {b.start for b in fn.blocks}
    dom = {s: set(starts) for s in starts}
    dom[entry] = {entry}
    changed = True
    while changed:
        changed = False
        for b in fn.blocks:
            if b.start == entry:
                continue
            new = set(starts)
            for p in fn.blocks:
                if b.start in p.succ.values():
                    new &= dom[p.start]
            new |= {b.start}
            if new != dom[b.start]:
                dom[b.start] = new
                changed = True
    return dom


_GCC = {'map': None, 'geniclocks': None, 'touch_fns': set()}


def gcc_map():
    return _GCC['map']


def reg_number(name):
    return int(name[1:])


NO_DST = {'str', 'stp', 'stur', 'cmp', 'ccmp', 'cbz', 'cbnz', 'tbz', 'tbnz', 'bl', 'blr', 'b', 'b.eq', 'b.ne', 'ret',
          'adrp', 'nop', 'pacibsp', 'dsb', 'isb'}


def dst_reg(text):
    """The register a written-back instruction's destination (number), or None (str/cmp/branches write no register)."""
    m = re.match(r'([a-z][\w.]*) ((?:w|x)\d+)', text)
    if m and m.group(1) not in NO_DST:
        return reg_number(m.group(2))
    return None


def adrp_of(text, addr, mode, relocs):
    """adrp reg -> (number, page value): an anchor name in symbol mode, a page address in KC mode."""
    m = RE_ADRP_ABS.match(text) if mode == 'symbol' else RE_ADRP_REL.match(text)
    if not m:
        return None
    if mode == 'symbol':
        anchor = relocs.get(addr, {}).get('PAGE21') or relocs.get(addr, {}).get('GOT_LOAD_PAGE21') or ''
        return reg_number(m.group(1)), (anchor if GCC_ANCHOR in anchor else None)
    return reg_number(m.group(1)), (addr & ~0xfff) + int(m.group(2))


def idom_parents(fn, dom):
    """The dominator tree: each block's immediate dominator (the dominating block with the largest dom set)."""
    parent = {}
    for b in fn.blocks:
        others = dom[b.start] - {b.start}
        parent[b.start] = max(others, key=lambda d: len(dom[d])) if others else None
    return parent


def chain_kills_reg(block_start, def_start, reg, parent, block_kill_sets):
    """Whether any block on the dominator chain strictly between def_start and block_start writes reg."""
    at = block_start
    while at is not None and at != def_start:
        if at != block_start and reg in block_kill_sets.get(at, ()):
            return True
        at = parent.get(at)
    return False


def gcc_loads(fn, mode, relocs, dom=None, parent=None):
    """Loads of the map pointer: (block, addr, loaded reg number, the adrps' (block, value) per register).

    A load is trusted when its base register's adrp is in the same block before it, or in a block that dominates it
    with no write of that register on the dominator chain in between.
    """
    kills = {}
    sites = []
    for b in fn.blocks:
        killed = set()
        for addr, text in b.insns:
            m = adrp_of(text, addr, mode, relocs)
            if m:
                sites.append((b, addr, m[0], m[1], True))
                killed.add(m[0])
                continue
            written = dst_reg(text)
            if written is not None:
                killed.add(written)
        for r in killed:
            kills.setdefault(r, set()).add(b.start)
    loads = []
    for b in fn.blocks:
        same_block = {}   # reg number -> the adrp value seen in this block so far
        for addr, text in b.insns:
            m = adrp_of(text, addr, mode, relocs)
            if m:
                same_block[m[0]] = m[1]
                continue
            m = RE_LD.match(text)
            if not m or not m.group(1).startswith(('w', 'x')):
                continue
            off_m = RE_LD_IMM.search(text)
            off = num(off_m.group(1)) if off_m else 0
            value = None
            if mode == 'symbol':
                if GCC_ANCHOR in relocs.get(addr, {}).get('PAGEOFF12', ''):
                    value = 'gcc-load'
            else:
                base = reg_number(m.group(2))
                page = same_block.get(base)
                if page is None and dom is not None:   # the audited function also resolves dominating adrp bases
                    for db, da, dr, dv, is_adrp in sites:
                        if is_adrp and dr == base and db.start in dom[b.start] \
                                and not chain_kills_reg(b.start, db.start, base, parent, kills):
                            page = dv
                            break
                if page is not None and gcc_map() == (page, off):
                    value = 'gcc-load'
            if value:
                loads.append((b, addr, reg_number(m.group(1))))
    return loads


def guards(fn, mode, relocs, dom, parent):
    """(block, skip_target) for every block that loads the map pointer and branches on the loaded register."""
    result = []
    for b, load_addr, reg in gcc_loads(fn, mode, relocs, dom, parent):
        for addr, text in b.insns:
            if addr <= load_addr:
                continue
            if dst_reg(text) == reg:
                break   # the loaded pointer is overwritten before the test: not a guard on this load
            mc, mt = RE_CBXZ.match(text), RE_TBXZ.match(text)
            tested = mc.group(2) if mc else (mt.group(2) if mt else None)
            if tested and reg_number(tested) == reg:
                result.append((b, b.succ.get('t')))
                break
    return result


def map_touches(fn, mode, relocs, dom=None, parent=None):
    """Inlined ldr/str THROUGH the map pointer: a pointer load (gcc_loads) followed by access through it,
    within one block; an add through the pointer keeps it. The audit's sites are the callee bls; this is the
    safety net for any future inlined deref."""
    touches = []
    loads_by_block = {}
    for b, addr, reg in gcc_loads(fn, mode, relocs, dom, parent):
        loads_by_block.setdefault(b.start, {})[addr] = reg
    for b in fn.blocks:
        ptr = set()   # register numbers currently holding the map pointer value
        for addr, text in b.insns:
            m = adrp_of(text, addr, mode, relocs)
            if m:
                ptr.discard(m[0])
                continue
            m = RE_ADD3.match(text)
            if m:
                dst, src = reg_number(m.group(1)), reg_number(m.group(2))
                if src in ptr:
                    ptr.add(dst)
                else:
                    ptr.discard(dst)
                continue
            m = RE_LD.match(text)
            if m:
                dst, base = reg_number(m.group(1)), reg_number(m.group(2))
                if base in ptr:
                    touches.append(addr)   # a load THROUGH the held pointer: the bus access
                ptr.discard(dst)
                if loads_by_block.get(b.start, {}).get(addr) == dst:
                    ptr.add(dst)   # this instruction loads the pointer itself
                continue
            m = re.match(r'(?:st|stur)[rbh]? \w+, \[(x\d+)', text)
            if m and reg_number(m.group(1)) in ptr:
                touches.append(addr)
                continue
            written = dst_reg(text)
            if written is not None:
                ptr.discard(written)
    return touches


def call_sites(fn, mode, relocs):
    """bls of the map-touching callees -> [(addr, label, block)]."""
    sites = []
    for b in fn.blocks:
        for addr, text in b.insns:
            if mode == 'symbol':
                if RE_BL_ABS.match(text) and relocs.get(addr, {}).get('BRANCH26') in CALLEES:
                    sites.append((addr, CALLEES[relocs[addr]['BRANCH26']], b))
            else:
                m = RE_BL_REL.match(text)
                if m:
                    target = addr + int(m.group(1))
                    if target == _GCC['geniclocks'] or target in _GCC['touch_fns']:
                        sites.append((addr, f'{target:#x}', b))
    return sites


def audit(fn, mode, relocs=None, verbose=False):
    """Every map touch in fn must be dominated by a gGcc guard taken to its skip side elsewhere."""
    dom = dominators(fn)
    by_start = {b.start: b for b in fn.blocks}
    reachable = set()
    stack = [fn.blocks[0].start]
    while stack:
        start = stack.pop()
        if start in reachable:
            continue
        reachable.add(start)
        for target in by_start[start].succ.values() if start in by_start else ():
            if target in by_start:
                stack.append(target)
    parent = idom_parents(fn, dom)
    guard_list = guards(fn, mode, relocs or {}, dom, parent)
    sites = call_sites(fn, mode, relocs or {})
    for addr in map_touches(fn, mode, relocs or {}, dom, parent):
        block = fn.block_of(addr)
        if block:
            sites.append((addr, 'inline map deref', block))
    findings = []
    for addr, label, site_block in sites:
        if site_block.start not in reachable:
            continue   # not executable from the entry: no path, nothing to guard
        ok = any(g.start in dom[site_block.start] and not (skip is not None and skip in by_start
                                                           and skip in dom[site_block.start])
                 for g, skip in guard_list)
        if not ok:
            findings.append(f'setPowerState+{addr - fn.start:#x} ({addr:#x}): unguarded {label}')
        elif verbose:
            print(f'  guarded: {label} at setPowerState+{addr - fn.start:#x}')
    return sorted(sites, key=lambda s: s[0]), findings


# ---------------------------------------------------------------------------------------------------------- symbol mode
RE_FUNC = re.compile(r'^([0-9a-f]+) <(.+)>:$')
RE_RELOC = re.compile(r'^\s*([0-9a-f]+):\s+ARM64_RELOC_(\S+)\s+(\S+)')
RE_INSN = re.compile(r'^\s*([0-9a-f]+):\s+(\S.*)$')
ANGLE = re.compile(r' <[^>]*>')


def symbol_functions(path):
    dis = subprocess.run(['xcrun', 'llvm-objdump', '-dr', '--no-show-raw-insn', str(path)],
                         capture_output=True, text=True, check=True).stdout
    functions, relocs = {}, {}
    current = None
    for line in dis.split('\n'):
        m = RE_FUNC.match(line)
        if m:
            current = Function(m.group(2), int(m.group(1), 16))
            current.items = []
            functions[current.name] = current
            continue
        m = RE_RELOC.match(line)
        if m:
            relocs.setdefault(int(m.group(1), 16), {})[m.group(2)] = m.group(3)
            continue
        m = RE_INSN.match(line)
        if m and current is not None:
            current.items.append((int(m.group(1), 16), strip_comment(ANGLE.sub('', m.group(2)))))
    for fn in functions.values():
        fn.blocks = build_blocks(fn.items, fn.start, absolute=True).blocks
    return functions, relocs


# ------------------------------------------------------------------------------------------------------------- KC mode
def find_llvm_mc():
    override = os.environ.get('PIANOIR_LLVM_MC')
    if override:
        return override
    found = shutil.which('llvm-mc') or shutil.which('llvm-mc', path='/opt/homebrew/opt/llvm/bin:/usr/local/opt/llvm/bin')
    return found or next((p for p in ('/opt/homebrew/opt/llvm/bin/llvm-mc', '/usr/local/opt/llvm/bin/llvm-mc')
                          if Path(p).exists()), None)


def kc_text(path):
    sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'kc'))
    from fileset_kc import Kernelcache
    data = Path(path).read_bytes()
    kc = Kernelcache(data)
    entries = [name for name in kc.entries if 'PianoIR' in name]
    if len(entries) != 1:
        sys.exit(f'pianoir setpower audit: expected one PianoIR fileset entry, found {entries}')
    macho = kc.macho(entries[0])
    section = next((s for seg in macho['segments'] for s in seg['sections']
                    if s['segment'] == '__TEXT_EXEC' and s['name'] == '__text'), None)
    if section is None:
        sys.exit('pianoir setpower audit: no __TEXT_EXEC __text in the PianoIR entry')
    raw = kc.data[section['fileoff']:section['fileoff'] + section['size']]
    mc = find_llvm_mc()
    if not mc:
        sys.exit('pianoir setpower audit: llvm-mc not found (set PIANOIR_LLVM_MC)')
    pcs, texts = [], []
    for base in range(0, len(raw), 4 * 2048):
        chunk = raw[base:base + 4 * 2048]
        out = subprocess.run([mc, '--disassemble', '--triple=arm64e-apple-darwin'],
                             input=' '.join(f'0x{b:02x}' for b in chunk), text=True,
                             capture_output=True, check=True).stdout
        lines = [strip_comment(l) for l in out.splitlines() if l.strip()]
        if len(lines) != len(chunk) // 4:
            sys.exit(f'pianoir setpower audit: llvm-mc decoded {len(lines)} of {len(chunk) // 4} words')
        pcs += [section['va'] + base + 4 * i for i in range(len(lines))]
        texts += lines
    return pcs, texts


def kc_functions(pcs, texts):
    """Split by the arm64e prologue: pacibsp starts a function."""
    starts = [pc for pc, t in zip(pcs, texts) if t == 'pacibsp']
    fns = []
    for i, start in enumerate(starts):
        end = starts[i + 1] if i + 1 < len(starts) else pcs[-1] + 4
        lo, hi = bisect.bisect_left(pcs, start), bisect.bisect_left(pcs, end)
        fns.append(build_blocks(list(zip(pcs[lo:hi], texts[lo:hi])), start, absolute=False))
    return fns


def containing(fns, addr):
    return next((f for f in reversed(fns) if f.start <= addr), None)


def kc_calibrate(fns):
    """setPowerState and the map global for KC mode. The kGccVote constant (0x52010, exceeding every ldr/str
    immediate, so each use materializes movz/movk and adds it to the map pointer) marks every function that
    touches the vote register - geniClocks, run()'s survey and releaseVotes alike; they all derive the same
    (page, off) of gGcc.va from the add-of-the-vote-register shape. setPowerState is the one state-dispatching
    caller (cmp x1, #1 in the prologue) of those functions."""
    votes = {}
    for fn in fns:
        for b in fn.blocks:
            for i, (_, text) in enumerate(b.insns):
                m = RE_MOVZ.match(text)
                if m and any(RE_MOVK.match(t) for _, t in b.insns[i:i + 4]):
                    votes.setdefault(fn.start, set()).add(m.group(1))
    if not votes:
        sys.exit('pianoir setpower audit: the kGccVote constant (0x52010) is nowhere in the entry')
    vote_fns = {fn for fn in fns if fn.start in votes}
    candidates = set()
    for fn in vote_fns:
        vregs = votes[fn.start]
        for b in fn.blocks:
            track = {}
            for addr, text in b.insns:
                m = RE_ADRP_REL.match(text)
                if m:
                    track[m.group(1)] = (addr & ~0xfff) + int(m.group(2))
                    continue
                m = RE_LD.match(text)
                if m and m.group(2) in track and m.group(1).startswith('x'):
                    off_m = RE_LD_IMM.search(text)
                    track[m.group(1)] = (track[m.group(2)], num(off_m.group(1)) if off_m else 0)
                    continue
                m = RE_ADD3.match(text)
                if m and isinstance(track.get(m.group(2)), tuple) and m.group(3) in vregs:
                    candidates.add(track[m.group(2)])
    if len(candidates) != 1:
        sys.exit(f'pianoir setpower audit: the gGcc map global is ambiguous: {sorted(candidates)}')
    _GCC['map'] = next(iter(candidates))
    callers = set()
    for fn in fns:
        prologue = [t for b in fn.blocks for _, t in b.insns][:MAX_PROLOGUE]
        if not any(RE_CMP1.match(t) for t in prologue):
            continue
        for b in fn.blocks:
            for addr, text in b.insns:
                m = RE_BL_REL.match(text)
                if m and addr + int(m.group(1)) in votes:
                    callers.add(fn.start)
    if len(callers) != 1:
        sys.exit(f'pianoir setpower audit: expected one state-dispatching kGccVote-function caller, found {sorted(callers)}')
    setpower = next(fn for fn in fns if fn.start == next(iter(callers)))
    _GCC['touch_fns'] = {f.start for f in fns if map_touches(f, 'kc', {})}
    return setpower


# -------------------------------------------------------------------------------------------------------------- self-test
def self_test():
    """Synthetic functions in the same IR: the fixed shape passes, the ab-0449 shape fails, the skip side fails."""
    def fn(items):
        return build_blocks([(0x1000 + 4 * i, t) for i, t in enumerate(items)], 0x1000, absolute=True)

    anchor = '__ZN12_GLOBAL__N_14gGccE.1'
    # 1: guarded (the fixed kOn shape): load the map, cbz to the skip block, bl on the fallthrough.
    good = fn(['adrp x8, 0x3000', 'ldr x8, [x8]', 'cbz x8, 0x1014', 'bl 0x1020', 'b 0x1024', 'ret', 'bl 0x1028', 'ret'])
    relocs = {0x1000: {'PAGE21': anchor}, 0x1004: {'PAGEOFF12': anchor}, 0x100c: {'BRANCH26': GENICLOCKS}}
    _, findings = audit(good, 'symbol', relocs)
    assert not findings, findings

    # 2: unguarded (the ab-0449 kOn shape): the bl with no map test on its path.
    bad = fn(['adrp x8, 0x3000', 'str wzr, [x8]', 'bl 0x1010', 'ret'])
    _, findings = audit(bad, 'symbol', {0x1004: {'PAGE21': 'gSourceHz'}, 0x1008: {'BRANCH26': GENICLOCKS}})
    assert len(findings) == 1 and 'geniClocks' in findings[0], findings

    # 3: the guard's SKIP side reaches the touch: the test is there but the call is on the null path.
    inverted = fn(['adrp x8, 0x3000', 'ldr x8, [x8]', 'cbz x8, 0x1010', 'b 0x1018', 'bl 0x0', 'ret', 'nop', 'ret'])
    # blocks: 0x1000 (the guard, taken = the skip side), 0x100c (the safe side), 0x1010 (the touch), 0x1018
    relocs3 = {0x1000: {'PAGE21': anchor}, 0x1004: {'PAGEOFF12': anchor}, 0x1010: {'BRANCH26': GENICLOCKS}}
    _, findings = audit(inverted, 'symbol', relocs3)
    assert len(findings) == 1, findings

    # 4: the cbz tests a different register: not a guard.
    other = fn(['adrp x8, 0x3000', 'ldr x8, [x8]', 'cbz x9, 0x1014', 'bl 0x1018', 'ret', 'ret'])
    _, findings = audit(other, 'symbol', {0x1000: {'PAGE21': anchor}, 0x1004: {'PAGEOFF12': anchor},
                                          0x100c: {'BRANCH26': GENICLOCKS}})
    assert len(findings) == 1, findings

    # 5: the kOff shape stays clean: two touches, each behind its own guard.
    koff = fn(['adrp x8, 0x3000', 'ldr x8, [x8]', 'cbz x8, 0x1010', 'bl 0x1014', 'b 0x1018', 'ret',
               'adrp x9, 0x3000', 'ldr x9, [x9]', 'cbz x9, 0x1028', 'bl 0x102c', 'ret', 'ret'])
    relocs5 = {0x1000: {'PAGE21': anchor}, 0x1004: {'PAGEOFF12': anchor}, 0x100c: {'BRANCH26': RELEASEVOTES},
               0x101c: {'PAGE21': anchor}, 0x1020: {'PAGEOFF12': anchor}, 0x1028: {'BRANCH26': RELEASEVOTES}}
    _, findings = audit(koff, 'symbol', relocs5)
    assert not findings, findings

    # 6: an inline deref through the map pointer without a guard is a finding.
    deref = fn(['adrp x8, 0x3000', 'ldr x8, [x8, #48]', 'ldr w9, [x8, #20]', 'ret'])
    _, findings = audit(deref, 'symbol', {0x1000: {'PAGE21': anchor}, 0x1004: {'PAGEOFF12': anchor}})
    assert len(findings) == 1 and 'inline' in findings[0], findings


# ------------------------------------------------------------------------------------------------------------------- main
def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path, nargs='?')
    parser.add_argument('--verbose', action='store_true')
    parser.add_argument('--self-test', action='store_true')
    args = parser.parse_args()
    self_test()
    if args.self_test:
        print('pianoir setpower audit self-test: guarded, unguarded, skip-side, wrong-register, kOff and inline-deref '
              'shapes judged correctly')
        return
    if args.binary is None:
        parser.error('BINARY (a PianoIR object or a kernelcache) required unless --self-test')
    magic, _, _, filetype = struct.unpack_from('<4I', args.binary.read_bytes()[:32])
    if magic == 0xfeedfacf and filetype == 12:
        pcs, texts = kc_text(args.binary)
        fns = kc_functions(pcs, texts)
        fn = kc_calibrate(fns)
        label = f'KC PianoIR entry setPowerState at {fn.start:#x}'
        sites, findings = audit(fn, 'kc', {}, args.verbose)
    else:
        functions, relocs = symbol_functions(args.binary)
        fn = functions.get(SETPOWERSTATE)
        if fn is None:
            sys.exit(f'pianoir setpower audit: {SETPOWERSTATE} is not in {args.binary}')
        label = f'{args.binary.name} setPowerState'
        sites, findings = audit(fn, 'symbol', relocs, args.verbose)
    touches = ', '.join(f'{c} at {a:#x}' for a, c, _ in sites)
    if findings:
        print(f'pianoir setpower audit FAILED: {label}: the GCC map is touched unguarded', file=sys.stderr)
        for f in findings:
            print(f'  {f}', file=sys.stderr)
        sys.exit(1)
    print(f'pianoir setpower audit: {label}: {len(sites)} map touch(es) ({touches or "none"}), all gGcc-guarded')


if __name__ == '__main__':
    main()
