#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Plan a native kernel relink into an Apple KC, or check a linked kernel's addresses."""

import argparse
import hashlib
import json
import plistlib
import sys
from pathlib import Path
from struct import error as StructError
from tempfile import TemporaryDirectory

from fileset_kc import Kernelcache, load_commands, segment_at

HERE = Path(__file__).resolve().parent
PAGE = 0x4000
BASE = 0xfffffff007004000
GROWTH = 0x10000
GROWABLE = ('__TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA', '__BOOTDATA')
DATA_PARTS = ('__KLDDATA', '__DATA', '__BOOTDATA')
MARKERS = ('__PRELINK_DATA', '__PRELINK_INFO', '__PLK_TEXT_EXEC', '__PLK_DATA_CONST', '__PLK_LLVM_COV', '__PLK_LINKEDIT')
RELINK_ORDER = ('__TEXT', '__DATA_CONST', '__LASTDATA_CONST', '__TEXT_EXEC', '__KLD', '__LAST',
                *DATA_PARTS, '__PRELINK_TEXT', *MARKERS, '__LINKINFO')
RENAME_CSTRING = '-Wl,-rename_section,__TEXT,__cstring,__TEXT_EXEC,__cstring'
DISK_IMAGES = ('com.apple.driver.DiskImages', *(f'com.apple.driver.DiskImages.{name}' for name in (
    'FileBackingStore', 'KernelBacked', 'RAMBackingStore', 'ReadWriteDiskImage', 'UDIFDiskImage',
)))


def round_page(size):
    return (size + PAGE - 1) & -PAGE


def kernel_segments(data):
    segments = [segment_at(data, pos, length) for cmd, pos, length in load_commands(data) if cmd == 0x19]
    return {seg['name']: seg for seg in segments}


def prelink_info(kc):
    segment = next(seg for seg in kc.segments if seg['name'] == '__PRELINK_INFO')
    section = next(sec for sec in segment['sections'] if sec['name'] == '__info')
    return plistlib.loads(kc.section_data(section).split(b'\0', 1)[0])


def dependency_closure(info, roots, excluded=()):
    libraries = {entry['CFBundleIdentifier']: entry.get('OSBundleLibraries', {}) for entry in info}
    excluded = set(excluded)
    seen, pending = set(), set(roots) - excluded
    while pending:
        identifier = pending.pop()
        if identifier in libraries:
            seen.add(identifier)
            pending.update(lib for lib in libraries[identifier] if lib not in seen and lib not in excluded)
    return seen


class Layout:
    def __init__(self, kc, descriptors, keep):
        self.kc = kc
        self.top = {seg['name']: self.span(seg) for seg in kc.segments}
        self.apple = {seg['name']: self.span(seg) for seg in kc.macho('com.apple.kernel')['segments'] if seg['size']}
        roots = set(keep)
        excluded = set()
        for path in descriptors:
            descriptor = json.loads(path.read_text())
            roots.update(descriptor.get('libraries', {}))
            excluded.update(descriptor.get('stands_in_for', ()))
        info = prelink_info(kc)['_PrelinkInfoDictionary']
        retained = dependency_closure(info, roots, excluded) & kc.entries.keys()
        print(f'{len(retained)} kexts may be kept')
        self.retained = sorted((*self.span(seg), name) for name in retained for seg in kc.macho(name)['segments']
                               if seg['size'] and seg['name'] != '__LINKEDIT')

    def span(self, seg):
        start = seg['va'] - self.kc.base
        return start, start + seg['size']

    def relink(self, segments):
        sizes = {name: seg['size'] for name, seg in segments.items()}
        cstring = sum(sec['size'] for sec in segments['__TEXT']['sections'] if sec['name'] == '__cstring')
        if cstring:
            sizes['__TEXT'] = round_page(sizes['__TEXT'] - cstring)
            sizes['__TEXT_EXEC'] = round_page(sizes['__TEXT_EXEC'] + cstring)
        reserved = {name: round_page(size + (GROWTH if name in GROWABLE else 0)) for name, size in sizes.items()}
        starts = {name: self.apple[name][0] for name in ('__DATA_CONST', '__LASTDATA_CONST', '__KLD', '__LAST', '__LINKINFO')}
        starts['__TEXT'] = PAGE
        starts['__PRELINK_TEXT'] = self.top['__PRELINK_INFO'][0]
        starts['__TEXT_EXEC'] = starts['__KLD'] - reserved['__TEXT_EXEC']
        cursor = self.apple['__BOOTDATA'][1]
        for name in reversed(DATA_PARTS):
            cursor -= reserved[name]
            starts[name] = cursor
        marker = round_page(self.apple['__BOOTDATA'][1])
        starts.update((name, marker + i * PAGE) for i, name in enumerate(MARKERS))
        self.check(starts, reserved, sizes)
        return starts

    def linked(self, segments):
        sizes = {name: seg['size'] for name, seg in segments.items()}
        starts = {name: seg['va'] - BASE for name, seg in segments.items()}
        self.check(starts, sizes, sizes)
        if starts['__TEXT'] != PAGE or starts['__DATA_CONST'] != self.top['__DATA_CONST'][0]:
            raise ValueError('linked kernel has incompatible __TEXT or __DATA_CONST start')
        if starts['__LINKINFO'] != self.apple['__LINKINFO'][0]:
            raise ValueError('linked kernel has an incompatible __LINKINFO start')
        return starts

    def check(self, starts, reserved, actual):
        const = self.top['__DATA_CONST']
        exec_range = self.top['__TEXT_EXEC']
        data = self.top['__PRELINK_INFO'][0], self.top['__DATA'][1]
        regions = {
            '__TEXT': (PAGE, self.top['__PRELINK_TEXT'][1]),
            '__DATA_CONST': const, '__LASTDATA_CONST': const,
            '__TEXT_EXEC': exec_range, '__KLD': exec_range, '__LAST': exec_range,
            '__KLDDATA': data, '__DATA': data, '__BOOTDATA': self.top['__DATA'],
            '__LINKINFO': self.apple['__LINKINFO'],
        }
        occupied = []
        failed = False
        for name, (low, high) in regions.items():
            start, end = starts[name], starts[name] + reserved[name]
            hits = sorted({kext for a, b, kext in self.retained if a < end and start < b}) if end > start else []
            fits = low <= start <= end <= high and not hits
            print(f'{name:18} {start:#10x}-{end:#10x} ours {actual[name]:#9x} {"ok" if fits else "CONFLICT"}'
                  + (f' kexts {hits[:4]}' if hits else ''))
            failed |= not fits
            if end > start:
                occupied.append((start, end, name))
        occupied.sort()
        for (_, end, left), (start, _, right) in zip(occupied, occupied[1:]):
            if start < end:
                print(f'overlap {left} / {right}')
                failed = True
        if starts['__KLDDATA'] < data[0] + 0x100000:
            print('less than 1 MiB left for the pruned prelink info')
            failed = True
        if failed:
            raise ValueError('layout does not fit')
        print(f'kc-layout: DATA_CONST_START={const[0]:#x} DATA_START={starts["__KLDDATA"]:#x}; '
              f'kext __DATA from {starts["__PRELINK_DATA"]:#x}')

    def write(self, shell, starts, kernel):
        flags = ' '.join(f'-Wl,-segaddr,{name},{BASE + starts[name]:#x}' for name in RELINK_ORDER)
        script = f'# Generated by tooling/kc/kc_layout.py\nprintf \'%s\\n\' \'{RENAME_CSTRING} {flags}\'\n'
        addresses = {
            'DATA_CONST_START': self.top['__DATA_CONST'][0],
            'DATA_START': starts['__KLDDATA'],
            'base_kc_sha256': hashlib.sha256(self.kc.data).hexdigest(),
            'layout_reference_kernel_sha256': hashlib.sha256(kernel).hexdigest(),
        }
        with TemporaryDirectory(dir=shell.parent) as staging:
            staged = Path(staging) / shell.name
            staged.write_text(script)
            staged.with_suffix('.json').write_text(json.dumps(addresses) + '\n')
            staged.replace(shell)
            staged.with_suffix('.json').replace(shell.with_suffix('.json'))
        print('wrote', shell, 'and', shell.with_suffix('.json'))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('kc', type=Path)
    parser.add_argument('kernel', type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--check-linked', action='store_true')
    mode.add_argument('--write', type=Path, metavar='SEGADDRS.sh')
    parser.add_argument('--natives', type=Path, help='directory of native descriptors')
    parser.add_argument('--native', type=Path, nargs='*', default=(), help='individual native descriptors')
    args = parser.parse_args()
    if args.write and args.write.suffix != '.sh':
        parser.error('--write needs a .sh path for the shell and JSON pair')
    descriptors = list(args.native)
    if args.natives:
        descriptors.extend(sorted(args.natives.glob('*.json')))
    try:
        data = args.kernel.read_bytes()
        layout = Layout(Kernelcache(args.kc.read_bytes()), descriptors,
                        (HERE / 'kc-keep.txt').read_text().split() + list(DISK_IMAGES))
        segments = kernel_segments(data)
        if args.check_linked:
            layout.linked(segments)
        else:
            starts = layout.relink(segments)
            if args.write:
                layout.write(args.write, starts, data)
    except (OSError, ValueError, KeyError, StopIteration, StructError) as error:
        print(f'KC layout: {error}', file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
