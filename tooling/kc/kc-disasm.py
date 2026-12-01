#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Disassemble a fileset address or symbol using llvm-mc and annotate arm64 references."""

import argparse
from bisect import bisect_right
from collections import defaultdict
from pathlib import Path
import re
from struct import iter_unpack
import subprocess

from fileset_kc import Kernelcache
from kc_native import signed
from ptrauth_disc import discriminator

ENCODED = re.compile(r'^\s*(.*?)\s*; encoding: \[(.*?)\]\s*$')


def decode(data):
    listing = subprocess.run(['llvm-mc', '--disassemble', '--show-encoding',
                              '--triple=arm64e-apple-darwin', '-mattr=+v8.5a,+pauth'],
                             input=' '.join(f'0x{byte:02x}' for byte in data),
                             text=True, capture_output=True, check=True).stdout
    instructions = defaultdict(list)
    for line in listing.splitlines():
        match = ENCODED.fullmatch(line)
        if match:
            word = int.from_bytes(bytes(int(part, 16) for part in match[2].split(',')), 'little')
            instructions[word].append(match[1])
    return instructions


class Listing:
    def __init__(self, kc):
        self.kc = kc
        self.named = {}
        self.symbols = []
        for entry in kc.entries:
            for name, _, section, _, va in kc.symbols(kc.macho(entry)):
                if va and section:
                    self.named.setdefault(name, va)
                    self.symbols.append((va, entry.rsplit('.', 1)[-1], name))
        self.symbols.sort()
        self.addresses = [address for address, _, _ in self.symbols]
        self.pointers = {site: target for site, _, target, *_ in kc.chained_sites()}
        self.methods = None

    def label(self, address):
        index = bisect_right(self.addresses, address)
        if index:
            va, entry, name = self.symbols[index - 1]
            return f'{entry}:{name}+{address - va:#x}'
        return hex(address)

    def describe(self, address):
        if address in self.pointers:
            return f'&-> {self.label(self.pointers[address])}'
        try:
            pos = self.kc.file_offset(address)
        except ValueError:
            return self.label(address)
        raw = self.kc.data[pos:pos + 96].partition(b'\0')
        if raw[1] and len(raw[0]) >= 3 and all(32 <= byte <= 126 or byte in (9, 10) for byte in raw[0]):
            return repr(raw[0].decode())
        return self.label(address)

    def methods_at(self, diversity):
        if self.methods is None:
            self.methods = defaultdict(list)
            for name in sorted(self.named):
                if name.startswith('__ZN'):
                    self.methods[discriminator(name[1:])].append(name)
        names = self.methods[diversity]
        return ' '.join(names[:3] + (['...'] if len(names) > 3 else []))

    def show(self, address, count):
        start = self.kc.file_offset(address, count * 4)
        raw = self.kc.data[start:start + count * 4]
        decoded = decode(raw)
        seen = defaultdict(int)
        pages = {}
        slot_offset = diversity = None
        print(f'{address:#x} {self.label(address)}')
        for i, (word,) in enumerate(iter_unpack('<I', raw)):
            pc = address + 4 * i
            descriptions = decoded.get(word)
            line = descriptions[min(seen[word], len(descriptions) - 1)] if descriptions else f'.word {word:#x}'
            seen[word] += 1
            note = ''
            register = (word >> 5) & 31
            immediate = (word >> 10) & 0xfff
            if word & 0x7c000000 == 0x14000000:
                branch = signed(word & 0x3ffffff, 26)
                note = self.label(pc + branch * 4)
            elif word & 0x9f000000 == 0x90000000:
                displacement = signed(((word >> 5) & 0x7ffff) << 2 | (word >> 29) & 3, 21)
                pages[word & 31] = (pc & ~0xfff) + (displacement << 12)
            elif word & 0xffc00000 == 0x91000000 and register in pages:
                note = self.describe(pages[register] + immediate)
            elif word & 0xffc00000 == 0xf9400000:
                if register in pages:
                    note = self.describe(pages[register] + 8 * immediate)
                elif register == 16 and immediate:
                    slot_offset = 8 * immediate
            elif match := re.match(r'mov\s+x17, #([0-9a-fx]+)', line):
                slot_offset = int(match[1], 0)
            elif match := re.match(r'movk\s+x1[67], #([0-9a-fx]+), lsl #48', line):
                diversity = int(match[1], 0)
            elif re.match(r'b(?:l)?ra[ab]\s', line) and diversity is not None:
                note = (' ' if slot_offset is None else f'slot {slot_offset // 8} ') + self.methods_at(diversity)
                slot_offset = diversity = None
            print(f'{pc:#x}  {line}' + (f'   ; {note}' if note else ''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kc', type=Path)
    parser.add_argument('address')
    parser.add_argument('count', type=int, nargs='?', default=40)
    args = parser.parse_args()
    if args.count < 1:
        parser.error('count must be positive')
    try:
        listing = Listing(Kernelcache(args.kc.read_bytes()))
        address = int(args.address, 16) if args.address.startswith('0x') else listing.named[args.address]
        listing.show(address, args.count)
    except (KeyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'KC disassembly: {error}\n')


if __name__ == '__main__':
    main()
