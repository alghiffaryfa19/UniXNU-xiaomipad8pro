# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Lay out and relocate arm64 Mach-O objects for embedding as a fileset kext."""

from dataclasses import dataclass
from pathlib import Path
from struct import unpack_from, pack_into

from fileset_kc import MACH_HEADER, SECTION, SYMBOL, load_commands

SEGMENTS = ('__TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA')
ZERO_FILL = (1, 0xc, 0x12)
GOT_RELOCS = (5, 6, 7)


class LinkError(ValueError):
    pass


def align(value, alignment):
    return (value + alignment - 1) & -alignment


def signed(value, bits):
    sign = 1 << (bits - 1)
    return (value ^ sign) - sign


def output_segment(segment, section, relocations, const_to_text):
    if segment == '__TEXT':
        if section == '__text':
            return '__TEXT_EXEC'
        if section in ('__cstring', '__const', '__literal4', '__literal8', '__literal16'):
            return '__TEXT'
    elif segment in ('__DATA', '__DATA_CONST'):
        if section == '__const':
            return '__TEXT' if const_to_text and not relocations else '__DATA_CONST'
        if section in ('__kalloc_type', '__kalloc_var'):
            return '__DATA_CONST'
        if segment == '__DATA':
            if section in ('__auth_ptr', '__mod_init_func', '__mod_term_func'):
                return '__DATA_CONST'
            if section in ('__data', '__bss', '__common'):
                return '__DATA'
    return None


@dataclass
class Section:
    segment: str
    name: str
    address: int
    size: int
    alignment: int
    flags: int
    data: bytes
    relocations: tuple
    destination: str
    offset: int = 0


@dataclass
class Symbol:
    name: str
    type: int
    section: int
    value: int
    common: int | None = None


class Object:
    def __init__(self, path, const_to_text):
        self.path = path
        data = Path(path).read_bytes()
        magic, cpu, _, filetype, *_ = MACH_HEADER.unpack_from(data)
        if (magic, cpu, filetype) != (0xfeedfacf, 0x0100000c, 1):
            raise LinkError(f'{path}: expected an arm64 Mach-O object')
        self.sections = []
        self.symbols = []
        for cmd, offset, size in load_commands(data):
            if cmd == 0x19:
                count, = unpack_from('<I', data, offset + 64)
                if size != 72 + count * SECTION.size:
                    raise LinkError(f'{path}: invalid section count')
                for pos in range(offset + 72, offset + size, SECTION.size):
                    name, segment, va, length, fileoff, exponent, relocoff, nreloc, flags, *_ = SECTION.unpack_from(data, pos)
                    name = name.rstrip(b'\0').decode()
                    segment = segment.rstrip(b'\0').decode()
                    target = output_segment(segment, name, nreloc, const_to_text)
                    contents = data[fileoff:fileoff + length] if target and flags & 0xff not in ZERO_FILL else b''
                    relocs = tuple(unpack_from('<II', data, relocoff + i * 8) for i in range(nreloc)) if target else ()
                    self.sections.append(Section(segment, name, va, length, 1 << exponent, flags, contents, relocs, target))
            elif cmd == 2:
                symoff, nsyms, stroff, strsize = unpack_from('<4I', data, offset + 8)
                for index in range(nsyms):
                    strx, symbol_type, section, _, value = SYMBOL.unpack_from(data, symoff + index * SYMBOL.size)
                    start = stroff + strx
                    end = data.index(b'\0', start, stroff + strsize)
                    self.symbols.append(Symbol(data[start:end].decode(), symbol_type, section, value))


class NativeKext:
    ALIGNMENT = 16
    HEADER_RESERVE = 0x1000
    KMOD_RESERVE = 0xd0

    def __init__(self, objects, const_to_text=False):
        self.objects = [Object(path, const_to_text) for path in objects]
        self.groups = {segment: {} for segment in SEGMENTS}
        self.got = {}
        self.sections = {segment: [] for segment in SEGMENTS}
        self.sizes = {}
        for obj in self.objects:
            for section in obj.sections:
                if section.destination is None:
                    continue
                self.groups[section.destination].setdefault(section.name, []).append(section)
                for _, word in section.relocations:
                    if word >> 28 in GOT_RELOCS:
                        self.got.setdefault(obj.symbols[word & 0xffffff].name, 0)
        for segment in SEGMENTS:
            self.measure(segment)

    def measure(self, segment):
        cursor = {'__TEXT': self.HEADER_RESERVE, '__DATA': self.KMOD_RESERVE}.get(segment, 0)
        for name, sections in self.groups[segment].items():
            start = align(cursor, sections[0].alignment)
            for section in sections:
                section.offset = align(cursor, section.alignment)
                cursor = section.offset + section.size
            if cursor > start:
                self.sections[segment].append((name, start, cursor - start, sections[0].flags))
        if segment == '__DATA_CONST' and self.got:
            cursor = align(cursor, 8)
            self.sections[segment].append(('__got', cursor, 8 * len(self.got), 6))
            for name in self.got:
                self.got[name] = cursor
                cursor += 8
        if segment == '__DATA':
            for obj in self.objects:
                for symbol in obj.symbols:
                    if symbol.type & 0x0f == 1 and symbol.value:
                        symbol.common = align(cursor, self.ALIGNMENT)
                        cursor = symbol.common + symbol.value
        self.sizes[segment] = align(cursor, self.ALIGNMENT)

    def at(self, symbol, obj, bases):
        if symbol.type & 0x0e == 0x0e:
            section = obj.sections[symbol.section - 1]
            if section.destination is None:
                raise LinkError(f'{symbol.name} lives in a dropped section')
            return bases[section.destination] + section.offset + symbol.value - section.address
        if symbol.common is not None:
            return bases['__DATA'] + symbol.common
        return None

    def link(self, bases, resolve, start, stop):
        buffers = {name: bytearray(size) for name, size in self.sizes.items()}
        definitions = {}
        references = {}
        sites = []
        for obj in self.objects:
            for symbol in obj.symbols:
                references.setdefault(symbol.name, []).append((obj, symbol))
                if symbol.common is not None or (symbol.type & 0xef == 0x0f and
                                                  obj.sections[symbol.section - 1].destination is not None):
                    definitions[symbol.name] = self.at(symbol, obj, bases)
        for entry in (start, stop):
            if entry not in definitions:
                raise LinkError(f'the kext does not define {entry}')

        def resolve_symbol(obj, symbol):
            result = self.at(symbol, obj, bases)
            if result is None:
                result = definitions.get(symbol.name)
            if result is None:
                result = resolve(symbol.name)
            if result is None:
                raise LinkError(f'unresolved symbol {symbol.name}')
            return result

        got = {name: bases['__DATA_CONST'] + offset for name, offset in self.got.items()}
        for obj in self.objects:
            for section in obj.sections:
                segment = section.destination
                if segment is None:
                    continue
                buffer = buffers[segment]
                offset = section.offset
                buffer[offset:offset + len(section.data)] = section.data
                addend = 0
                for address, word in section.relocations:
                    symbol_index = word & 0xffffff
                    kind = word >> 28
                    if kind == 10:  # ARM64_RELOC_ADDEND
                        addend = signed(symbol_index, 24)
                        continue
                    if word & (1 << 27) == 0:
                        raise LinkError(f'{obj.path}: local relocation in {section.name}')
                    symbol = obj.symbols[symbol_index]
                    at = offset + address
                    pc = bases[segment] + at
                    target = got[symbol.name] if kind in (5, 6) else resolve_symbol(obj, symbol)
                    site = apply_relocation(buffer, at, pc, target, addend, kind, (word >> 25) & 3)
                    if site is not None:
                        sites.append(site)
                    addend = 0
        for name, address in got.items():
            for obj, symbol in references[name]:
                try:
                    target = resolve_symbol(obj, symbol)
                except LinkError:
                    continue
                sites.append((address, target, False, 0, False, 0))
                break
            else:
                raise LinkError(f'unresolved GOT symbol {name}')
        segments = {name: dict(va=bases[name], data=buffers[name],
                               sections=[(sec, bases[name] + off, size, flags)
                                         for sec, off, size, flags in self.sections[name]]) for name in SEGMENTS}
        return segments, sites, definitions


def branch(instruction, pc, target):
    delta = target - pc
    if delta % 4 or not -(1 << 27) <= delta < (1 << 27):
        raise LinkError(f'branch at {pc:#x} out of range')
    return (instruction & 0xfc000000) | ((delta // 4) & 0x3ffffff)


def apply_relocation(data, offset, pc, target, addend, kind, length):
    if (kind, length) == (0, 3) or kind == 11:
        bits, = unpack_from('<Q', data, offset)
        pack_into('<Q', data, offset, 0)
        if kind == 0:
            return pc, target + bits, False, 0, False, 0
        return (pc, target + signed(bits & 0xffffffff, 32), True, (bits >> 32) & 0xffff,
                bool(bits & (1 << 48)), (bits >> 49) & 3)
    instruction, = unpack_from('<I', data, offset)
    if kind == 2:  # BRANCH26
        patched = branch(instruction, pc, target + addend)
    elif kind in (3, 5):  # PAGE21 / GOT_LOAD_PAGE21
        displacement = ((target + (0 if kind == 5 else addend)) >> 12) - (pc >> 12)
        if not -(1 << 20) <= displacement < (1 << 20):
            raise LinkError(f'adrp at {pc:#x} out of range')
        immlo = (displacement & 3) << 29
        immhi = ((displacement >> 2) & 0x7ffff) << 5
        patched = (instruction & 0x9f00001f) | immlo | immhi
    elif kind in (4, 6):  # PAGEOFF12 / GOT_LOAD_PAGEOFF12
        low = (target + (0 if kind == 6 else addend)) & 0xfff
        if instruction & 0x3b000000 == 0x39000000:
            scale = instruction >> 30
            if instruction & (1 << 26) and not scale and instruction & (1 << 23):
                scale = 4
            if low % (1 << scale):
                raise LinkError(f'page offset {low:#x} is unaligned at {pc:#x}')
            low >>= scale
        elif instruction & 0x7f800000 != 0x11000000:
            raise LinkError(f'unexpected page offset instruction {instruction:#x} at {pc:#x}')
        patched = (instruction & ~(0xfff << 10)) | (low << 10)
    else:
        raise LinkError(f'unsupported relocation type {kind} at {pc:#x}')
    pack_into('<I', data, offset, patched)
    return None
