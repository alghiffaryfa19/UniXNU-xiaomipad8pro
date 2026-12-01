# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Write the Mach-O headers and chained rebases of a flat arm64e fileset."""

from collections import defaultdict
from struct import pack, pack_into, unpack_from

from fileset_kc import MACH_HEADER, SECTION, SEGMENT, SYMBOL, load_commands
from kc_layout import BASE, PAGE
from kc_native import ZERO_FILL, align

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 2
LC_DYSYMTAB = 0xb
LC_UNIXTHREAD = 5
LC_FILESET_ENTRY = 0x80000035
LC_CHAINED_FIXUPS = 0x80000034
SEGMENT_ORDER = ('__TEXT', '__PRELINK_TEXT', '__DATA_CONST', '__TEXT_EXEC', '__PRELINK_INFO', '__DATA', '__LINKEDIT')


def header(subtype, filetype, flags, commands):
    commands = list(commands)
    body = b''.join(commands)
    return MACH_HEADER.pack(0xfeedfacf, 0x0100000c, subtype, filetype, len(commands), len(body), flags, 0) + body


def append_aligned(image, data, alignment):
    start = align(len(image), alignment)
    image.extend(bytes(start - len(image)))
    image.extend(data)
    return start


def put_chains(image, top, sites):
    per_segment = defaultdict(dict)
    targets = dict((va, (target, auth, diversity, addr_div, key)) for va, target, auth, diversity, addr_div, key in sites)
    for va, fields in targets.items():
        target = fields[0] - BASE
        if not 0 <= target < 1 << 30:
            raise ValueError(f'pointer at {va:#x} targets {fields[0]:#x}, outside the 1 GiB collection window')
        offset = va - BASE
        for name in ('__DATA_CONST', '__DATA'):
            start, size = top[name]
            if start <= offset < start + size:
                per_segment[name][offset] = (target, *fields[1:])
                break
        else:
            raise ValueError(f'pointer at {va:#x} is outside __DATA_CONST/__DATA')

    offsets = []
    body = bytearray()
    for segment in SEGMENT_ORDER:
        values = per_segment.get(segment)
        if values is None:
            offsets.append(0)
            continue
        offsets.append(4 * (1 + len(SEGMENT_ORDER)) + len(body))
        start, size = top[segment]
        pages = defaultdict(list)
        for location in sorted(values):
            pages[(location - start) // PAGE].append(location)
        starts = [0xffff] * (size // PAGE)
        for page, chain in pages.items():
            starts[page] = (chain[0] - start) % PAGE
            for location, following in zip(chain, chain[1:] + [chain[-1]]):
                delta = following - location
                if delta & 3 or delta // 4 > 0xfff:
                    raise ValueError(f'chain step {delta:#x} at {location:#x} does not fit')
                target, auth, diversity, addr_div, key = values[location]
                word = target | (delta // 4) << 51
                if auth:
                    word |= diversity << 32 | int(addr_div) << 48 | key << 49 | 1 << 63
                pack_into('<Q', image, location, word)
        segment_start = pack('<IHHQIH', 22 + 2 * len(starts), PAGE, 8, start, 0, len(starts))
        segment_start += pack(f'<{len(starts)}H', *starts)
        body.extend(segment_start.ljust(align(len(segment_start), 8), b'\0'))
    starts = pack(f'<{len(offsets) + 1}I', len(offsets), *offsets) + body
    end = 28 + len(starts)
    blob = pack('<7I', 0, 28, end, end, 0, 1, 0) + starts + bytes(8)
    blob = blob.ljust(align(len(blob), 8), b'\0')
    at = append_aligned(image, blob, 8)
    image.extend(bytes(align(len(image), PAGE) - len(image)))
    return pack('<4I', LC_CHAINED_FIXUPS, 16, at, len(blob)), len(targets)


def fileset_entry(identifier, va):
    size = align(33 + len(identifier.encode()), 8)
    return pack('<IIQQII', LC_FILESET_ENTRY, size, va, va - BASE, 32, 0) + identifier.encode().ljust(size - 32, b'\0')


def set_extent(data, command, start, end):
    pack_into('<4Q', data, command + 24, BASE + start, end - start, start, end - start)


def move_kept_entry(image, kc, entry, shared, end, kmod):
    shift = BASE - kc.base
    for cmd, pos, _ in load_commands(kc.data, entry['header_at']):
        if cmd == LC_SEGMENT_64:
            va, = unpack_from('<Q', kc.data, pos + 24)
            if kc.data[pos + 8:pos + 24].rstrip(b'\0') == b'__LINKEDIT':
                set_extent(image, pos, shared, end)
            else:
                pack_into('<Q', image, pos + 24, va + shift)
                count, = unpack_from('<I', kc.data, pos + 64)
                for i in range(count):
                    at = pos + SEGMENT.size + i * SECTION.size + 32
                    address, = unpack_from('<Q', kc.data, at)
                    pack_into('<Q', image, at, address + shift)
        elif cmd == LC_SYMTAB:
            symoff, count, _, _ = unpack_from('<4I', kc.data, pos + 8)
            for i in range(count):
                at = symoff + i * SYMBOL.size
                _, kind, _, _, value = SYMBOL.unpack_from(kc.data, at)
                if kind & 0xee == 0x0e:
                    pack_into('<Q', image, at + 8, value + shift)
    location = (kmod & ((1 << 64) - 1)) - kc.base + 156
    address, = unpack_from('<Q', image, location)
    if address != entry['header_va']:
        raise ValueError(f'{entry["name"]}: kmod_info.address {address:#x} does not match its fileset entry')
    pack_into('<Q', image, location, address + shift)


def kernel_header(kernel, segments, shared, end, symtab):
    _, _, subtype, _, _, _, flags, _ = MACH_HEADER.unpack_from(kernel)
    commands = []
    for cmd, pos, size in load_commands(kernel):
        raw = bytearray(kernel[pos:pos + size])
        if cmd == LC_SEGMENT_64:
            name = raw[8:24].rstrip(b'\0').decode()
            if name == '__LINKEDIT':
                set_extent(raw, 0, shared, end)
            else:
                seg = segments[name]
                va = seg['va']
                pack_into('<4Q', raw, 24, va, seg['size'], va - BASE, seg['size'])
                for sec in seg['sections']:
                    sect = sec['command_offset']
                    at = sect - pos
                    fields = SECTION.unpack_from(kernel, sect)
                    address = sec['va']
                    fileoff = 0 if fields[8] & 0xff in ZERO_FILL else address - BASE
                    pack_into('<Q', raw, at + 32, address)
                    pack_into('<I', raw, at + 48, fileoff)
                    pack_into('<2I', raw, at + 56, 0, 0)
        elif cmd == LC_SYMTAB:
            pack_into('<4I', raw, 8, *symtab)
        elif cmd == LC_DYSYMTAB:
            raw[32:80] = bytes(48)
        elif cmd in (0x1e, 0x26):  # split info and function starts
            continue
        commands.append(raw)
    return header(subtype, 2, flags | 0x80000000, commands)


def native_header(segments, uuid, shared, end):
    commands = []
    for name, prot in (('__TEXT', 1), ('__TEXT_EXEC', 5), ('__DATA', 3), ('__DATA_CONST', 3)):
        seg = segments[name]
        va, size = seg['va'], len(seg['data'])
        sections = bytearray()
        for section, address, length, flags in seg['sections']:
            offset = 0 if flags & 0xff in ZERO_FILL else address - BASE
            sections += SECTION.pack(section.encode(), name.encode(), address, length, offset, 4, 0, 0, flags, 0, 0, 0)
        commands.append(SEGMENT.pack(LC_SEGMENT_64, SEGMENT.size + len(sections), name.encode(),
                                     va, size, va - BASE, size, prot, prot, len(seg['sections']), 0) + sections)
    commands.extend((
        SEGMENT.pack(LC_SEGMENT_64, SEGMENT.size, b'__LINKEDIT', BASE + shared, end - shared,
                     shared, end - shared, 1, 1, 0, 0),
        pack('<6I', LC_SYMTAB, 24, shared, 0, shared, 0),
        pack('<II16s', 0x1b, 24, uuid),
    ))
    return header(0xc0000002, 11, 0x80000085, commands)


def collection_header(kc, top, entries, natives, thread, fixups, occupied):
    commands = []
    emitted_fixups = False
    source_segments = {seg['command_offset']: seg for seg in kc.segments}
    for cmd, pos, size in load_commands(kc.data):
        raw = bytearray(kc.data[pos:pos + size])
        if cmd == LC_FILESET_ENTRY:
            name_offset, = unpack_from('<I', raw, 24)
            name = raw[name_offset:].split(b'\0', 1)[0].decode()
            if name not in entries:
                continue
            raw = fileset_entry(name, entries[name])
        elif cmd == LC_SEGMENT_64:
            source = source_segments[pos]
            name = source['name']
            if name not in top:
                start = source['va'] - kc.base
                end = start + source['size']
                used = sorted({label for low, high, label in occupied if low < end and start < high})
                if used:
                    raise ValueError(f'top-level segment {name} is not rebuilt, but holds {used[:4]}')
                print(f'top-level segment {name} ({source["va"]:#x}-{source["va"] + source["size"]:#x}) left out: nothing kept in it')
                continue
            start, length = top[name]
            set_extent(raw, 0, start, start + length)
            for sec in source['sections']:
                at = sec['command_offset'] - pos
                length = top[name][1] if name == '__PRELINK_INFO' else sec['size']
                pack_into('<QQ', raw, at + 32, BASE + sec['va'] - kc.base, length)
        elif cmd == LC_UNIXTHREAD:
            if thread is None:
                raise ValueError('linked kernel has no LC_UNIXTHREAD')
            raw = thread
        elif cmd == LC_CHAINED_FIXUPS:
            raw = fixups
            emitted_fixups = True
        commands.append(raw)
    if not emitted_fixups:
        commands.append(fixups)
    commands.extend(fileset_entry(name, address) for name, address in natives)
    flags = MACH_HEADER.unpack_from(kc.data)[6]
    blob = header(kc.subtype, 12, flags, commands)
    if len(blob) > PAGE:
        raise ValueError('collection header does not fit its page')
    return blob.ljust(PAGE, b'\0')
