# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Read arm64 Mach-O filesets and the Mach-O entries, symbols and rebases they contain."""

import plistlib
import struct

MACH_HEADER = struct.Struct('<8I')
COMMAND = struct.Struct('<II')
SEGMENT = struct.Struct('<II16s4Q4I')
SECTION = struct.Struct('<16s16sQQ8I')
SYMBOL = struct.Struct('<IBBHQ')
CHAIN_SEGMENT = struct.Struct('<IHHQIH')


def name_at(data, start, end):
    return data[start:end].split(b'\0', 1)[0].decode(errors='replace')


def load_commands(data, offset=0):
    magic, _, _, _, count, size, _, _ = MACH_HEADER.unpack_from(data, offset)
    pos = offset + MACH_HEADER.size
    end = pos + size
    if magic != 0xfeedfacf or end > len(data):
        raise ValueError('invalid 64-bit Mach-O load command table')
    for _ in range(count):
        if pos + COMMAND.size > end:
            raise ValueError('truncated Mach-O load command')
        cmd, length = COMMAND.unpack_from(data, pos)
        if length < COMMAND.size or length % 8 or pos + length > end:
            raise ValueError('invalid Mach-O load command length')
        yield cmd, pos, length
        pos += length
    if pos != end:
        raise ValueError('Mach-O load command count does not match table size')


def segment_at(data, offset, length):
    _, _, name, va, size, fileoff, filesize, maxprot, initprot, count, _ = SEGMENT.unpack_from(data, offset)
    if length != SEGMENT.size + count * SECTION.size:
        raise ValueError('invalid Mach-O section count')
    sections = []
    start = offset + SEGMENT.size
    for pos in range(start, offset + length, SECTION.size):
        section, owner, address, extent, file_offset, *_ = SECTION.unpack_from(data, pos)
        sections.append(dict(name=name_at(section, 0, 16), segment=name_at(owner, 0, 16), va=address,
                             size=extent, fileoff=file_offset, command_offset=pos))
    return dict(name=name_at(name, 0, 16), va=va, size=size, fileoff=fileoff, filesize=filesize,
                maxprot=maxprot, initprot=initprot, sections=sections, command_offset=offset)


class Kernelcache:
    def __init__(self, data):
        self.data = data
        magic, cpu, self.subtype, filetype, *_ = MACH_HEADER.unpack_from(data)
        if (magic, cpu, filetype) != (0xfeedfacf, 0x0100000c, 12):
            raise ValueError('expected an arm64 MH_FILESET kernelcache')
        self.entries = {}
        self.segments = []
        self.fixups_cmd = None
        for cmd, pos, length in load_commands(data):
            if cmd == 0x19:
                self.segments.append(segment_at(data, pos, length))
            elif cmd == 0x80000034:
                self.fixups_cmd = struct.unpack_from('<II', data, pos + COMMAND.size)
            elif cmd == 0x80000035:
                va, fileoff, string_offset = struct.unpack_from('<QQI', data, pos + COMMAND.size)
                if not 32 <= string_offset < length or fileoff >= len(data):
                    raise ValueError('invalid LC_FILESET_ENTRY')
                identifier = name_at(data, pos + string_offset, pos + length)
                self.entries[identifier] = dict(va=va, fileoff=fileoff)
        self.base = min(seg['va'] for seg in self.segments if seg['name'] == '__TEXT')

    def macho(self, name):
        entry = self.entries[name]
        start = entry['fileoff']
        kind = MACH_HEADER.unpack_from(self.data, start)[3]
        segments = []
        symtab = None
        for cmd, pos, length in load_commands(self.data, start):
            if cmd == 0x19:
                segments.append(segment_at(self.data, pos, length))
            elif cmd == 2:
                symtab = struct.unpack_from('<4I', self.data, pos + COMMAND.size)
        return dict(name=name, header_at=start, header_va=entry['va'], kind=kind, segments=segments, symtab=symtab)

    def symbols(self, macho):
        table = macho['symtab']
        if table is None:
            return []
        offset, count, strings, string_size = table
        end = strings + string_size
        if end > len(self.data) or offset + count * SYMBOL.size > len(self.data):
            raise ValueError('Mach-O symbol table is outside the file')
        result = []
        for index in range(count):
            strx, kind, section, desc, value = SYMBOL.unpack_from(self.data, offset + index * SYMBOL.size)
            start = strings + strx
            terminator = self.data.find(b'\0', start, end)
            if terminator < 0:
                raise ValueError('invalid Mach-O symbol name offset')
            result.append((self.data[start:terminator].decode(errors='replace'), kind, section, desc, value))
        return result

    def section_data(self, section):
        offset, length = section['fileoff'], section['size']
        if offset + length > len(self.data):
            raise ValueError(f'{section["name"]}: section extends outside the fileset')
        return self.data[offset:offset + length]

    def info_plist(self, macho):
        for segment in macho['segments']:
            for section in segment['sections']:
                if section['name'] == '__info_plist':
                    return plistlib.loads(self.section_data(section).split(b'\0', 1)[0])
        return None

    def file_offset(self, va, length=1):
        for seg in self.segments:
            relative = va - seg['va']
            if 0 <= relative and relative + length <= seg['filesize']:
                return seg['fileoff'] + relative
        raise ValueError(f'unbacked address {va:#x}')

    def chained_sites(self):
        """Yield site, bits, target, auth, diversity, addr_div and key for format-8 rebases."""
        if self.fixups_cmd is None:
            return
        offset, size = self.fixups_cmd
        blob = self.data[offset:offset + size]
        _, starts = struct.unpack_from('<II', blob)
        count, = struct.unpack_from('<I', blob, starts)
        for entry in struct.unpack_from(f'<{count}I', blob, starts + 4):
            if not entry:
                continue
            pos = starts + entry
            _, page_size, fmt, segment_offset, _, pages = CHAIN_SEGMENT.unpack_from(blob, pos)
            if fmt != 8:
                raise ValueError(f'unsupported chained pointer format {fmt}')
            segment = next((seg for seg in self.segments if seg['fileoff'] == segment_offset), None)
            if segment is None:
                raise ValueError(f'unknown chained pointer segment at file offset {segment_offset:#x}')
            page_starts = struct.unpack_from(f'<{pages}H', blob, pos + CHAIN_SEGMENT.size)
            for page, start in enumerate(page_starts):
                if start == 0xffff:
                    continue
                if start & 0x8000:
                    raise ValueError('multi-start chain pages are not supported')
                page_offset = page * page_size
                relative = page_offset + start
                page_end = page_offset + page_size
                # Format 8 has a four-byte stride. A final pointer can straddle a page.
                while relative < page_end and relative + 8 <= segment['filesize']:
                    bits, = struct.unpack_from('<Q', self.data, segment_offset + relative)
                    yield (segment['va'] + relative, bits, self.base + (bits & 0x3fffffff),
                           bool(bits >> 63), (bits >> 32) & 0xffff, bool(bits & (1 << 48)), (bits >> 49) & 3)
                    step = (bits >> 51) & 0xfff
                    if not step:
                        break
                    relative += step * 4
                else:
                    raise ValueError('chained pointer extends outside its page')
