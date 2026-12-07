#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline check of XNU's RAM window for an image's inputs: what DarwinBoot (firmware/patches/darwinboot/0001) will place, against
the ADT's DRAM range, the FD's bound and the k27 kernel's limits. No device is touched.

    check-ram-window.py --adt ADT --kc KC [--fd FD] [--unit-run-top HEX]

DarwinBoot takes the first free run that holds the request at the kernel collection's offset in its 2 MiB block (AllocateWindow);
with the whole run free, that is the ADT's DRAM base + the offset (0x8c0000000 on every SKU: tooling/adt/ram_profiles.py; 16g's
run is dts/piano.dts's 0x8c0000000..0xc00000000). A request no run holds whole is shrunk to the largest run, never below 8 GiB
(DarwinWindowFit). Exit 1 when the window cannot be what the ADT says.

The run is the ADT's own /chosen dram-base/dram-size (the SKU's: make-piano-adt.py --ram). --unit-run-top is the DDR top the
unit's own device tree reports (ram_profiles.py --dt-reg, read on Android without root): the ADT's DRAM, the window and /pram
must then stay below it, so a 16g ADT is refused for a 12 GB unit before anything is booted.
"""
import argparse
import importlib.util
import struct
import sys
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[2]
BLOCK = 0x200000
DARWIN_WINDOW_MAX, OLD_MAX = 0x340000000, 0x200000000
BOOTSTRAP_PAGES = 48                        # k27 0051: BOOTSTRAP_TABLE_SIZE, 2 + 2 x (1 GiB regions) used


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def pram(adt_path):
    """The ADT's /pram reg (base, size) if it has one: the panic region XNU maps at every boot."""
    adt = load('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    _, children = adt.parse_tree(Path(adt_path).read_bytes())
    for props, _ in children:
        named = dict(props)
        if named.get('name', b'').rstrip(b'\0') == b'pram' and len(named.get('reg', b'')) == 16:
            return struct.unpack('<QQ', named['reg'])
    return None


def chosen(adt_path):
    adt = load('adt_dump', DEVICE / 'tooling/adt/adt-dump.py')
    _, children = adt.parse_tree(Path(adt_path).read_bytes())
    keys = ('dram-base', 'dram-size', 'darwinboot-memory-size')
    for props, _ in children:
        named = dict(props)
        if named.get('name', b'').rstrip(b'\0') == b'chosen':
            values = {k: named[k] for k in keys if k in named}
            if not all(k in values for k in keys[:2]) or any(len(v) != 8 for v in values.values()):
                raise ValueError(f'{adt_path}: missing or invalid /chosen DRAM window properties')
            return {k: struct.unpack('<Q', v)[0] for k, v in values.items()}
    raise ValueError(f'{adt_path}: no /chosen')


def kc_span(kc_path):
    segments = []
    with Path(kc_path).open('rb') as stream:
        header = stream.read(32)
        if len(header) != 32:
            raise ValueError(f'{kc_path}: truncated Mach-O header')
        magic, count, commands_size = struct.unpack('<I12xII8x', header)
        if magic != 0xfeedfacf:
            raise ValueError(f'{kc_path}: expected a 64-bit Mach-O')
        offset, end = 32, 32 + commands_size
        if end > stream.seek(0, 2) or count > commands_size // 8:
            raise ValueError(f'{kc_path}: truncated Mach-O load commands')
        for _ in range(count):
            stream.seek(offset)
            command = stream.read(8)
            if len(command) != 8 or end - offset < 8:
                raise ValueError(f'{kc_path}: truncated Mach-O load command header')
            cmd, size = struct.unpack('<II', command)
            if size < 8 or size % 8 or size > end - offset:
                raise ValueError(f'{kc_path}: invalid Mach-O load command size')
            if cmd == 0x19:
                segment = stream.read(64) if size >= 72 else b''
                if len(segment) != 64:
                    raise ValueError(f'{kc_path}: short LC_SEGMENT_64')
                vmaddr, vmsize = struct.unpack_from('<QQ', segment, 16)
                if vmaddr + vmsize >= 1 << 64:
                    raise ValueError(f'{kc_path}: LC_SEGMENT_64 address overflow')
                if vmsize:
                    segments.append((vmaddr, vmaddr + vmsize))
            offset += size
    if offset != end:
        raise ValueError(f'{kc_path}: Mach-O load commands do not fill the declared size')
    if not segments:
        raise ValueError(f'{kc_path}: no nonempty LC_SEGMENT_64')
    return min(s for s, _ in segments), max(e for _, e in segments)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--adt', type=Path, required=True)
    p.add_argument('--kc', type=Path, required=True)
    p.add_argument('--fd', type=Path)
    p.add_argument('--unit-run-top', type=lambda v: int(v, 0),
                   help='the DDR top the unit\'s own DT reports (tooling/adt/ram_profiles.py --dt-reg): the ADT must fit below it')
    a = p.parse_args()
    try:
        c = chosen(a.adt)
        base, end = kc_span(a.kc)
        pram_reg = pram(a.adt)
    except (OSError, ValueError) as error:
        sys.exit(str(error))
    request = c.get('darwinboot-memory-size', 0x10000000)
    dram = (c['dram-base'], c['dram-base'] + c['dram-size'])
    top = min(dram[1], a.unit_run_top) if a.unit_run_top else dram[1]
    start = (dram[0] + BLOCK - 1) // BLOCK * BLOCK + (base & (BLOCK - 1))
    avail = top - start
    if avail >= request:
        window = request
    elif request > OLD_MAX and avail // BLOCK * BLOCK >= OLD_MAX:
        window = avail // BLOCK * BLOCK
    else:
        window = 0
    bound = OLD_MAX
    if a.fd:
        bound = load('persist_common', DEVICE / 'tooling/persist/common.py').fd_ram_window(a.fd)
    regions = (start + window - 1) // (1 << 30) - start // (1 << 30) + 1 if window else 0
    problems = []
    if request % BLOCK or not 0x10000000 <= request <= DARWIN_WINDOW_MAX:
        problems.append(f'request {request:#x} is outside DarwinBoot\'s bound or not in 2 MiB steps')
    if request > bound:
        problems.append(f'request {request:#x} is past the FD\'s DarwinBoot bound {bound:#x}: that DarwinBoot refuses the ADT')
    if not window:
        problems.append('no window: DarwinBoot would draw NO WINDOW')
    if window and not (dram[0] <= start and start + window <= dram[1]):
        problems.append(f'window {start:#x}..{start + window:#x} is outside the ADT\'s DRAM {dram[0]:#x}..{dram[1]:#x}')
    if window and end - base > window - BLOCK:
        problems.append('the kernel collection alone does not fit the window')
    if window and pram_reg and start + window > pram_reg[0]:
        problems.append(f'window {start:#x}..{start + window:#x} covers /pram at {pram_reg[0]:#x}: the panic region must stay above it')
    if 2 + 2 * regions > BOOTSTRAP_PAGES:
        problems.append(f'{2 + 2 * regions} bootstrap table pages needed, the kernel has {BOOTSTRAP_PAGES}')
    if pram_reg and not (dram[0] <= pram_reg[0] and pram_reg[0] + pram_reg[1] <= top):
        where = 'the unit\'s DDR run' if top != dram[1] else f'the ADT\'s DRAM {dram[0]:#x}..{dram[1]:#x}'
        problems.append(f'/pram {pram_reg[0]:#x}..{pram_reg[0] + pram_reg[1]:#x} is outside {where}')
    if a.unit_run_top and top < dram[1]:
        row = load('ram_profiles', DEVICE / 'tooling/adt/ram_profiles.py').detect(a.unit_run_top)[0]
        problems.append(f'the ADT\'s DRAM {dram[0]:#x}..{dram[1]:#x} is above the unit\'s DDR top {a.unit_run_top:#x}: '
                        + (f'a {row.name} unit: make its ADT with make-piano-adt.py --ram {row.name}' if row else
                           'no RAM profile has that top (tooling/adt/ram_profiles.py)'))
    print(f'ADT: request {request:#x} ({request >> 20} MiB), DRAM {dram[0]:#x}..{dram[1]:#x}; FD bound {bound:#x}; '
          f'KC {base:#x} (block offset {base & (BLOCK - 1):#x}), {(end - base) >> 20} MiB')
    print(f'window with the run whole: {start:#x}..{start + window:#x} ({window >> 20} MiB), {2 + 2 * regions} of {BOOTSTRAP_PAGES} '
          f'bootstrap table pages; the console line to expect: NativeRamBlock: RAM window {start:#x}..{start + window:#x} '
          f'({window >> 20} MiB)')
    for problem in problems:
        print('PROBLEM: ' + problem)
    sys.exit(1 if problems else 0)


if __name__ == '__main__':
    main()
