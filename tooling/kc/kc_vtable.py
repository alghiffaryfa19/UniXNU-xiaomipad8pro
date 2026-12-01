#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Inspect the targets and pointer-authentication diversities of a fileset vtable."""

import argparse
from bisect import bisect_right
from pathlib import Path

from fileset_kc import Kernelcache


class Vtables:
    def __init__(self, kc):
        self.symbols = []
        self.owners = {}
        for entry in kc.entries:
            for name, _, section, _, address in kc.symbols(kc.macho(entry)):
                if section and address:
                    self.symbols.append((address, name))
                    self.owners[address] = entry
        self.symbols.sort()
        self.addresses = [address for address, _ in self.symbols]
        self.tables = {}
        for address, name in self.symbols:
            if name.startswith('__ZTV'):
                self.tables.setdefault(name, address)
        self.pointers = {site: (target, diversity) for site, _, target, _, diversity, _, _ in kc.chained_sites()}

    def symbol_at(self, address):
        index = bisect_right(self.addresses, address)
        if index == 0:
            return hex(address)
        base, name = self.symbols[index - 1]
        return f'{name}+{address - base:#x}' if address != base else name

    def raw(self, cls):
        name = f'__ZTV{len(cls)}{cls}'
        if name not in self.tables:
            raise ValueError(f'no {name} in the collection')
        start = self.tables[name]
        index = bisect_right(self.addresses, start)
        if index == len(self.addresses):
            raise ValueError(f'no following symbol to bound {name}')
        # The address point follows the offset-to-top and RTTI fields.
        count = (self.addresses[index] - start) // 8 - 2
        slots = [self.pointers.get(start + 16 + i * 8, (None, 0)) for i in range(count)]
        while slots and slots[-1][0] is None:
            slots.pop()
        return start, slots

    def slots(self, cls):
        _, entries = self.raw(cls)
        return [(i, diversity, self.symbol_at(target) if target is not None else '-')
                for i, (target, diversity) in enumerate(entries)]


def instance_size(kc, cls, kext):
    constructor = f'__ZN{len(cls)}{cls}9MetaClassC2Ev'
    addresses = [va for name, _, _, _, va in kc.symbols(kc.macho(kext)) if name == constructor]
    if addresses:
        start = kc.file_offset(addresses[0])
        for offset in range(start, start + 128, 4):
            word = int.from_bytes(kc.data[offset:offset + 4], 'little')
            if word & 0xffe0001f == 0x52800003:  # movz w3, #imm
                return (word >> 5) & 0xffff
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kc', type=Path)
    parser.add_argument('cls')
    parser.add_argument('--base')
    args = parser.parse_args()
    try:
        table = Vtables(Kernelcache(args.kc.read_bytes()))
        address, slots = table.raw(args.cls)
        base = table.raw(args.base)[1] if args.base else None
    except (OSError, ValueError) as error:
        parser.exit(1, f'{error}\n')
    heading = f'{args.cls}: {len(slots)} slots at {address:#x} ({table.owners[address]})'
    print(heading + (f', base {args.base}: {len(base)} slots' if base else ''))
    for index, (target, diversity) in enumerate(slots):
        marker = ''
        if base is not None:
            marker = '+ ' if index >= len(base) else ('  ' if target == base[index][0] else '* ')
        symbol = table.symbol_at(target) if target is not None else '-'
        print(f'{marker}{index:4d} {diversity:#06x} {symbol}')


if __name__ == '__main__':
    main()
