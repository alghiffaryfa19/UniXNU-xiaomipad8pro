#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Link a native arm64e kernel and kexts into a macOS 27 fileset collection."""

import argparse
from bisect import bisect_right
from collections import defaultdict
import hashlib
import hmac
import json
import os
from pathlib import Path
from struct import error as StructError, iter_unpack, pack, pack_into, unpack_from
import sys
from tempfile import TemporaryDirectory

import kc_emit
from fileset_kc import Kernelcache, MACH_HEADER, SYMBOL, load_commands
from kc_layout import BASE, PAGE, dependency_closure, kernel_segments, prelink_info, round_page
from kc_native import NativeKext, SEGMENTS, LinkError, align, branch, signed
from kc_prelink import bundle_uuid, normalize_bluetooth, rebuild

AMFI = 'com.apple.driver.AppleMobileFileIntegrity'
PAGE_SHIFT = '_PAGE_SHIFT_CONST'
PIANO_PAGE_SHIFT = '_k27_amfi_page_shift'
KERNEL = 'com.apple.kernel'
STACK_LIMIT_CHECK = (0x12800009, 0x1ac82128, 0x2a2803e8, 0x910003e9, 0x8a090108, 0xf102011f)


def segment_map(entry):
    return {segment['name']: segment for segment in entry['segments']}


def symtab_lookup(data, symtab):
    symoff, count, stroff, strsize = symtab
    lookup = defaultdict(list)
    for i in range(count):
        strx, kind, _, _, value = SYMBOL.unpack_from(data, symoff + i * SYMBOL.size)
        if kind & 0xee == 0x0e:
            start = stroff + strx
            stop = data.index(b'\0', start, stroff + strsize)
            lookup[data[start:stop].decode(errors='replace')].append(value)
    return lookup


def in_ranges(value, ranges):
    return any(lo <= value < hi for lo, hi in ranges)


def segment_ranges(entry):
    return [(seg['va'], seg['va'] + seg['size']) for seg in entry['segments']
            if seg['size'] and seg['name'] != '__LINKEDIT']


def branch_destination(word, pc):
    if word & 0x7c000000 == 0x14000000:
        return pc + signed(word & 0x3ffffff, 26) * 4
    return None


def clear(image, offset, size):
    image[offset:offset + size] = bytes(size)


def threaded_rebases(image, kernel, text):
    section = next(sec for sec in text['sections'] if sec['name'] == '__thread_starts')
    offset = section['fileoff']
    locations = iter_unpack('<I', kernel[offset:offset + section['size']])
    stride = 8 if next(locations)[0] & 1 else 4
    for first, in locations:
        if first == 0xffffffff:
            break
        at = text['va'] - BASE + first
        while True:
            word, = unpack_from('<Q', image, at)
            if word & (1 << 62):
                raise LinkError(f'threaded bind at {BASE + at:#x} is unsupported')
            if word >> 63:
                yield (BASE + at, text['va'] + (word & 0xffffffff), True, (word >> 32) & 0xffff,
                       bool(word & (1 << 48)), (word >> 49) & 3)
            else:
                low = signed(word & ((1 << 43) - 1), 43) & ((1 << 56) - 1)
                top = (word >> 43) & 0xff
                if top != 0xff:
                    raise LinkError(f'plain threaded pointer at {BASE + at:#x} has top-byte flags')
                yield BASE + at, top << 56 | low, False, 0, False, 0
            delta = (word >> 51) & 0x7ff
            if not delta:
                break
            at += delta * stride


class StockBindings:
    def __init__(self, kc, kernel_symbols, entries, retained):
        self.kc = kc
        self.shift = BASE - kc.base
        self.kernel_symbols = kernel_symbols
        self.old_symbols = defaultdict(list)
        for name, kind, _, _, value in kc.symbols(entries[KERNEL]):
            if kind & 0xee == 0x0e and name not in self.old_symbols[value]:
                self.old_symbols[value].append(name)
        self.addresses = sorted(self.old_symbols)
        self.kernel_ranges = segment_ranges(entries[KERNEL])
        linkinfo = segment_map(entries[KERNEL])['__LINKINFO']
        self.kernel_ranges.remove((linkinfo['va'], linkinfo['va'] + linkinfo['size']))
        self.retained_ranges = [span for name in retained for span in segment_ranges(entries[name])]
        self.amfi_ranges = segment_ranges(entries[AMFI]) if AMFI in retained else []
        self.shift_targets = {value for value, names in self.old_symbols.items() if PAGE_SHIFT in names}
        self.amfi_site = None

    def resolve(self, address):
        i = bisect_right(self.addresses, address) - 1
        if i >= 0:
            previous = self.addresses[i]
            for name in self.old_symbols[previous]:
                matches = self.kernel_symbols.get(name, ())
                if len(matches) == 1:
                    return matches[0] + address - previous
        names = self.old_symbols[self.addresses[i]] if i >= 0 else []
        raise LinkError(f'no unique kernel symbol for {address:#x} ({names})')

    def retarget_branches(self, image, name, segments):
        text = segments['__TEXT_EXEC']
        offset, size = text['va'] - self.kc.base, text['size']
        changes = 0
        words = list(word for word, in iter_unpack('<I', image[offset:offset + size]))
        for i, word in enumerate(words):
            pc = text['va'] + i * 4
            target = branch_destination(word, pc)
            if target in self.old_symbols and in_ranges(target, self.kernel_ranges):
                pack_into('<I', image, offset + i * 4, branch(word, pc + self.shift, self.resolve(target)))
                changes += 1
            if word == STACK_LIMIT_CHECK[-1] and i >= 5 and tuple(words[i - 5:i + 1]) == STACK_LIMIT_CHECK:
                pack_into('<I', image, offset + i * 4, 0xf100011f)
        holder = next((sec for sec in segments['__TEXT']['sections'] if sec['name'] == '__fips_hmacs'), None)
        if holder is not None:
            code = next(sec for sec in text['sections'] if sec['name'] == '__text')
            start = code['va'] - self.kc.base
            digest = hmac.digest(b'\0', memoryview(image)[start:start + code['size']], 'sha256')
            at = holder['va'] - self.kc.base
            image[at:at + len(digest)] = digest
        print(f'{name}: {changes} branches retargeted')

    def rebase(self):
        retained, kext_targets = [], set()
        for site, _, target, *auth in self.kc.chained_sites():
            if not in_ranges(site, self.retained_ranges):
                continue
            if target in self.shift_targets and in_ranges(site, self.amfi_ranges):
                replacements = self.kernel_symbols.get(PIANO_PAGE_SHIFT, ())
                if self.amfi_site is not None or len(replacements) != 1:
                    raise LinkError(f'AMFI _PAGE_SHIFT_CONST at {site:#x}: needs one slot and one {PIANO_PAGE_SHIFT}')
                self.amfi_site = site
                print(f'AMFI {PAGE_SHIFT} slot {site:#x} -> {PIANO_PAGE_SHIFT}')
                address = replacements[0]
            elif in_ranges(target, self.kernel_ranges):
                address = self.resolve(target)
            else:
                address = target + self.shift
                kext_targets.add(site + self.shift)
            retained.append((site + self.shift, address, *auth))
        if self.amfi_ranges and self.amfi_site is None:
            raise LinkError(f'AMFI has no pointer to {PAGE_SHIFT}')
        return retained, kext_targets


class NativePlacement:
    def __init__(self, regions, occupied, placement):
        self.regions = regions
        self.occupied = list(occupied)
        self.placement = placement

    def gaps(self, segment):
        start, end = self.regions[segment]
        for low, high in sorted(self.occupied):
            if low >= end:
                break
            if high <= start:
                continue
            if low > start:
                yield start, low
            start = max(start, high)
        if start < end:
            yield start, end

    def room(self, segment):
        free = [high - low for low, high in self.gaps(segment)]
        return f'largest gap {max(free, default=0):#x}, {sum(free):#x} free in {len(free)} gaps'

    def reserve(self, segment, size, label):
        if self.placement == 'first-fit':
            low, high = self.regions[segment]
            address = low
            for start, end in sorted(self.occupied):
                if end <= address:
                    continue
                if start >= address + size:
                    break
                address = align(end, NativeKext.ALIGNMENT)
            if address + size <= high:
                self.occupied.append((address, address + size))
                return address + BASE
            raise LinkError(f'{label}: no room for its {size:#x}-byte native {segment} ({self.room(segment)})')
        options = []
        for low, high in self.gaps(segment):
            address = align(low, NativeKext.ALIGNMENT)
            if address + size <= high:
                options.append((high - address, address))
        if options:
            _, address = min(options)
        else:
            raise LinkError(f'{label}: no room for its {size:#x}-byte native {segment} ({self.room(segment)})')
        self.occupied.append((address, address + size))
        return address + BASE

    def plan(self, kexts):
        result = [{} for _ in kexts]
        if self.placement == 'best-fit':
            for segment in SEGMENTS:
                order = sorted(range(len(kexts)), key=lambda i: -kexts[i][1].sizes[segment])
                for index in order:
                    spec, kext = kexts[index]
                    result[index][segment] = self.reserve(segment, kext.sizes[segment], spec['bundle'])
        else:
            for index, (spec, kext) in enumerate(kexts):
                for segment in SEGMENTS:
                    result[index][segment] = self.reserve(segment, kext.sizes[segment], spec['bundle'])
        return result


def check_vtable(kc, spec, definitions, sites, segments, stock):
    base_name, native_name = spec['base'], spec['class']
    base_symbol = f'__ZTV{len(base_name)}{base_name}'
    native_symbol = f'__ZTV{len(native_name)}{native_name}'
    symbols = kc.symbols(kc.macho(spec['base_kext']))
    base = next((value + BASE - kc.base for name, _, _, _, value in reversed(symbols) if name == base_symbol), None)
    if base is None or native_symbol not in definitions:
        raise LinkError(f'vtable check: cannot find {base_symbol} / {native_symbol}')
    ours = definitions[native_symbol]
    text = segments['__TEXT_EXEC']
    code_start, code_end = text['va'], text['va'] + len(text['data'])
    targets = {site: (target, *auth) for site, target, *auth in sites}
    problems = 0
    for slot in range(spec['slots']):
        if slot in spec.get('ignore_slots', ()):
            continue
        offset = 16 + slot * 8
        original, proposed = stock.get(base + offset), targets.get(ours + offset)
        original_target = original[0] if original else None
        proposed_target = proposed[0] if proposed else None
        if proposed_target is None or (proposed_target != original_target and not code_start <= proposed_target < code_end):
            print(f'  vtable slot {slot}: driver {proposed_target and hex(proposed_target)}, '
                  f'base {original_target and hex(original_target)}')
            problems += 1
        elif spec.get('check_pac') and (not original or proposed[1:] != original[1:]):
            print(f'  vtable slot {slot}: driver PAC {proposed[1:]}, base PAC {original and original[1:]}')
            problems += 1
    print(f'vtable check {native_name} vs {base_name}: {problems} problem slots')
    if problems and spec.get('check_pac'):
        raise LinkError(f'{native_name}: strict vtable check failed')


class CollectionLink:
    def __init__(self, kc, kernel, specs, keep):
        self.kc = kc
        self.source = kernel
        self.image = bytearray(kc.data)
        self.shift = BASE - kc.base
        self.top = segment_map({'segments': kc.segments})
        self.kernel = kernel_segments(kernel)
        self.entries = {name: kc.macho(name) for name in kc.entries}
        self.info = prelink_info(kc)
        normalize_bluetooth(self.info, kc.entries)
        self.natives = [spec for spec in specs if 'objects' in spec]
        self.codeless = [spec for spec in specs if 'objects' not in spec]
        self.stand_ins = {bundle: spec for spec in self.natives for bundle in spec.get('stands_in_for', ())}
        roots = [*keep, *(lib for spec in specs for lib in spec['libraries'])]
        self.keep = dependency_closure(self.info['_PrelinkInfoDictionary'], roots, self.stand_ins) & self.entries.keys()
        self.symbols = {}
        self.stock_kernel = segment_map(self.entries[KERNEL])
        self.exports = defaultdict(list)
        self.local_symbols = defaultdict(dict)
        self.native_exports = defaultdict(list)
        self.occupied = []
        print(f'keeping {len(self.keep)} kexts: {sorted(self.keep)}')

    def install_kernel(self):
        for name, entry in self.entries.items():
            for segment in entry['segments']:
                tag = segment['name']
                start, size = segment['va'] - self.kc.base, segment['size']
                if not size or tag == '__LINKEDIT':
                    continue
                if name in self.keep:
                    self.occupied.append((start, start + size, name))
                elif tag != '__LINKINFO':
                    clear(self.image, start, size)
        old_linkinfo = self.stock_kernel['__LINKINFO']
        linkinfo = self.kernel['__LINKINFO']
        if linkinfo['size'] > old_linkinfo['size']:
            raise LinkError('kernel __LINKINFO outgrew its slot')
        clear(self.image, old_linkinfo['va'] - self.kc.base, old_linkinfo['size'])
        shift = old_linkinfo['va'] + self.shift - linkinfo['va']
        self.kernel['__LINKINFO'] = dict(linkinfo, va=linkinfo['va'] + shift,
                                        sections=[dict(sec, va=sec['va'] + shift) for sec in linkinfo['sections']])
        prelink = self.top['__PRELINK_INFO']
        clear(self.image, prelink['va'] - self.kc.base, prelink['size'])
        for name, segment in self.kernel.items():
            size = segment['size']
            if not size or name == '__LINKEDIT':
                continue
            start = segment['va'] - BASE
            if not 0 <= start <= start + size <= len(self.image):
                raise LinkError(f'kernel {name} is outside the collection')
            self.occupied.append((start, start + size, name))
            clear(self.image, start, size)
            fileoff, length = segment['fileoff'], segment['filesize']
            self.image[start:start + length] = self.source[fileoff:fileoff + length]

    def append_kernel_symbols(self, symtab):
        symoff, count, stroff, size = symtab
        table = self.source[symoff:symoff + count * SYMBOL.size]
        strings = self.source[stroff:stroff + size]
        new_symoff = kc_emit.append_aligned(self.image, table, 16)
        new_stroff = kc_emit.append_aligned(self.image, strings, 1)
        return new_symoff, count, new_stroff, size

    def resolve_native(self, name, libraries):
        groups = (self.symbols.get(name, ()), self.exports.get(name, ()),
                  [self.local_symbols[lib][name] for lib in libraries if name in self.local_symbols[lib]],
                  self.native_exports.get(name, ()))
        for group in groups:
            if len(group) == 1:
                return group[0]
        return None

    def install_natives(self, sites, placement, const_to_text):
        if not self.natives:
            return [], {}
        for name in sorted(self.keep):
            for symbol, kind, _, _, va in self.kc.symbols(self.entries[name]):
                if kind & 0xef == 0x0f:
                    self.exports[symbol].append(va + self.shift)
                elif kind & 0xef == 0x0e:
                    self.local_symbols[name][symbol] = va + self.shift

        def end(name):
            segment = self.top[name]
            return segment['va'] - self.kc.base + segment['size']

        last = self.kernel['__LASTDATA_CONST']
        regions = {
            '__TEXT': (PAGE, end('__PRELINK_TEXT')),
            '__TEXT_EXEC': (self.top['__TEXT_EXEC']['va'] - self.kc.base, self.kernel['__TEXT_EXEC']['va'] - BASE),
            '__DATA_CONST': (last['va'] - BASE + last['size'], end('__DATA_CONST')),
            '__DATA': (self.kernel['__PRELINK_DATA']['va'] - BASE, end('__DATA')),
        }
        allocator = NativePlacement(regions, [(lo, hi) for lo, hi, _ in self.occupied], placement)
        kexts = []
        for spec in self.natives:
            try:
                paths = json.loads(Path(spec['objects']).read_text())
                kexts.append((spec, NativeKext(paths, const_to_text)))
            except LinkError as error:
                raise LinkError(f'{spec["bundle"]}: {error}') from None
        # Placement may reorder segments. Linking still follows descriptor order for native imports.
        layout = allocator.plan(kexts)
        linked = []
        definitions_by_bundle = {}
        stock = {site: (target, *auth) for site, target, *auth in sites}
        for (spec, kext), addresses in zip(kexts, layout):
            name = spec['bundle']
            try:
                segments, pointers, definitions = kext.link(addresses, lambda symbol: self.resolve_native(symbol, spec['libraries']),
                                                             spec['start'], spec['stop'])
            except LinkError as error:
                raise LinkError(f'{name}: {error}') from None
            text, data = segments['__TEXT'], segments['__DATA']
            for segment in segments.values():
                at = segment['va'] - BASE
                length = len(segment['data'])
                self.image[at:at + length] = segment['data']
                if length:
                    self.occupied.append((at, at + length, name))
            # Darwin's packed kmod_info_t prefix ends at the start and stop pointers.
            kmod = pack('<QiI64s64si4Q', 0, 1, 0xffffffff, name.encode(), spec.get('version', '1.0.0').encode(),
                        -1, 0, text['va'], len(text['data']), 0)
            at = data['va'] - BASE
            self.image[at:at + len(kmod)] = kmod
            for offset, fn in ((180, spec['start']), (188, spec['stop'])):
                pointers.append((data['va'] + offset, definitions[fn], True, 0xe4fe, False, 0))
            if spec.get('vtable'):
                check_vtable(self.kc, spec['vtable'], definitions, pointers, segments, stock)
            for symbol, value in definitions.items():
                self.native_exports[symbol].append(value)
            definitions_by_bundle[name] = definitions
            linked.append((spec, segments, bundle_uuid(name, text)))
            sites.extend(pointers)
            print(f'{name}: linked, header at {text["va"]:#x}, {len(pointers)} pointers')
        for segment in SEGMENTS:
            print(f'native placement ({placement}) {segment}: {allocator.room(segment)}')
        return linked, definitions_by_bundle

    def rebind_stand_ins(self, sites, kext_targets, definitions):
        if not self.stand_ins:
            return
        ranges, names = [], defaultdict(list)
        for old_id, descriptor in self.stand_ins.items():
            entry = self.entries[old_id]
            for lo, hi in segment_ranges(entry):
                ranges.append((lo + self.shift, hi + self.shift, descriptor['bundle']))
            for name, _, section, _, va in self.kc.symbols(entry):
                if va and section:
                    names[va + self.shift].append(name)

        def translate(target):
            for lo, hi, name in ranges:
                if lo <= target < hi:
                    for symbol in names.get(target, ()):
                        if symbol in definitions[name]:
                            return definitions[name][symbol]
                    missing.add('/'.join(names.get(target, (hex(target),))))
            return target

        missing = set()
        for index, (site, target, *auth) in enumerate(sites):
            if site in kext_targets:
                sites[index] = (site, translate(target), *auth)
        for name in sorted(self.keep):
            text = segment_map(self.entries[name])['__TEXT_EXEC']
            start = text['va'] - self.kc.base
            for i, (word,) in enumerate(iter_unpack('<I', self.image[start:start + text['size']])):
                pc = BASE + start + i * 4
                target = branch_destination(word, pc)
                if target in names:
                    address = translate(target)
                    if address != target:
                        pack_into('<I', self.image, start + i * 4, branch(word, pc, address))
        if missing:
            raise LinkError('stand-ins lack: ' + ', '.join(sorted(missing)))
        print(f'stand-ins for {sorted(self.stand_ins)}: bindings checked')

    def link(self, placement, const_to_text, layout_json):
        magic, cpu, _, filetype, *_ = MACH_HEADER.unpack_from(self.source)
        if (magic, cpu, filetype) != (0xfeedfacf, 0x0100000c, 2):
            raise LinkError('kernel is not an arm64 MH_EXECUTE')
        commands = {cmd: self.source[pos:pos + size] for cmd, pos, size in load_commands(self.source)}
        symtab = unpack_from('<4I', commands[kc_emit.LC_SYMTAB], 8)
        self.symbols = symtab_lookup(self.source, symtab)
        self.install_kernel()
        kernel_sites = list(threaded_rebases(self.image, self.source, self.kernel['__TEXT']))
        print(f'kernel: {len(kernel_sites)} threaded pointers')
        bindings = StockBindings(self.kc, self.symbols, self.entries, self.keep)
        for name in sorted(self.keep):
            bindings.retarget_branches(self.image, name, segment_map(self.entries[name]))
        sites, kext_targets = bindings.rebase()
        print(f'kexts: {len(sites)} chained pointers')
        linked, definitions = self.install_natives(sites, placement, const_to_text)
        self.rebind_stand_ins(sites, kext_targets, definitions)

        const_start = self.top['__DATA_CONST']['va'] - self.kc.base
        data_start = self.kernel['__KLDDATA']['va'] - BASE
        if layout_json:
            layout = json.loads(layout_json.read_text())
            if (layout['DATA_CONST_START'], layout['DATA_START']) != (const_start, data_start):
                raise LinkError('KC_SEGADDRS_JSON disagrees with the base or linked kernel')
            pinned = layout.get('base_kc_sha256')
            if pinned and pinned != hashlib.sha256(self.kc.data).hexdigest():
                raise LinkError('KC_SEGADDRS_JSON refers to a different base KC')
        kmods = {row['CFBundleIdentifier']: row['_PrelinkKmodInfo'] for row in self.info['_PrelinkInfoDictionary']
                 if '_PrelinkKmodInfo' in row}
        xml = rebuild(self.info, self.keep, self.stand_ins, linked, self.codeless, self.shift)
        info_start = self.top['__PRELINK_INFO']['va'] - self.kc.base
        if info_start + round_page(len(xml)) > data_start:
            raise LinkError('pruned prelink info does not fit before __DATA')
        self.image[info_start:info_start + len(xml)] = xml
        top = {name: (seg['va'] - self.kc.base, seg['size']) for name, seg in self.top.items()
               if name in kc_emit.SEGMENT_ORDER}
        pretext_start, pretext_size = top['__PRELINK_TEXT']
        top.update({
            '__TEXT': (0, PAGE),
            '__PRELINK_TEXT': (PAGE, pretext_start + pretext_size - PAGE),
            '__PRELINK_INFO': (info_start, round_page(len(xml))),
            '__DATA': (data_start, sum(top['__DATA']) - data_start),
        })
        new_symtab = self.append_kernel_symbols(symtab)
        fixups, pointer_count = kc_emit.put_chains(self.image, top, kernel_sites + sites)
        linkedit_start = top['__LINKEDIT'][0]
        end = len(self.image)
        top['__LINKEDIT'] = (linkedit_start, end - linkedit_start)
        shared = self.stock_kernel['__LINKEDIT']['va'] - self.kc.base
        entries = {name: self.entries[name]['header_va'] + self.shift for name in self.keep}
        for name in self.keep:
            kc_emit.move_kept_entry(self.image, self.kc, self.entries[name], shared, end, kmods[name])
        kernel_text = self.kernel['__TEXT']
        entries[KERNEL] = kernel_text['va']
        kernel_header = kc_emit.kernel_header(self.source, self.kernel, shared, end, new_symtab)
        limit = kernel_text['sections'][0]['fileoff']
        if len(kernel_header) > limit:
            raise LinkError('kernel header outgrew the space before its first section')
        at = kernel_text['va'] - BASE
        self.image[at:at + limit] = kernel_header.ljust(limit, b'\0')
        native_entries, native_symbols = [], {}
        for spec, segments, image_uuid in linked:
            name = spec['bundle']
            va = segments['__TEXT']['va']
            hdr = kc_emit.native_header(segments, image_uuid, shared, end)
            if len(hdr) > NativeKext.HEADER_RESERVE:
                raise LinkError(f'{name}: header outgrew its reserve')
            at = va - BASE
            self.image[at:at + len(hdr)] = hdr
            native_entries.append((name, va))
            native_symbols.update(definitions[name])
        thread = commands.get(kc_emit.LC_UNIXTHREAD)
        self.image[:PAGE] = kc_emit.collection_header(self.kc, top, entries, native_entries, thread, fixups, self.occupied)
        return native_symbols, pointer_count


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kc', type=Path)
    parser.add_argument('kernel', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--keep', nargs='*', default=[])
    parser.add_argument('--native', nargs='*', type=Path, default=[])
    args = parser.parse_args()
    if args.output.resolve() in (args.kc.resolve(), args.kernel.resolve()):
        parser.error('output must differ from the inputs')
    placement = os.environ.get('KC_NATIVE_PLACEMENT', 'first-fit')
    if placement not in ('first-fit', 'best-fit'):
        parser.error(f'KC_NATIVE_PLACEMENT={placement}: best-fit or first-fit')
    layout = os.environ.get('KC_SEGADDRS_JSON')
    try:
        specs = [json.loads(path.read_text()) for path in args.native]
        link = CollectionLink(Kernelcache(args.kc.read_bytes()), args.kernel.read_bytes(), specs, args.keep)
        symbols, pointers = link.link(placement, os.environ.get('KC_NATIVE_CONST_TO_TEXT') == '1', Path(layout) if layout else None)
        with TemporaryDirectory(dir=args.output.parent) as tmp:
            staged = Path(tmp) / args.output.name
            staged.write_bytes(link.image)
            staged.with_suffix('.natives.json').write_text(json.dumps(symbols))
            staged.replace(args.output)
            staged.with_suffix('.natives.json').replace(args.output.with_suffix('.natives.json'))
        print(f'wrote {args.output}: {len(link.image):#x} bytes, base {BASE:#x}, {pointers} chained pointers')
    except (OSError, ValueError, KeyError, StopIteration, StructError) as error:
        print(f'KC link: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
