#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build synthetic collections through the local layout, native linker and emitter."""

import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import plistlib
import runpy
from struct import pack, pack_into
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))

from fileset_kc import Kernelcache, load_commands
from kc_layout import BASE, PAGE, prelink_info
from kc_native import LinkError
from ptrauth_disc import discriminator, siphash24

STOCK = 0xfffffe0007004000
AMFI = 'com.apple.driver.AppleMobileFileIntegrity'
KERNEL = 'com.apple.kernel'
IMPORT, SHIFT, REPLACEMENT = '_fixture_import', '_PAGE_SHIFT_CONST', '_k27_amfi_page_shift'
EXPECTED_SHA256 = {
    ('first-fit', '0'): '60924c781a8c50e7a1163a5a52060c06608298f588ea77d073ea47ff596b39c3',
    ('best-fit', '0'): 'd96bf10a1751f3e08477ece5c49ba1c8d4243441b157b9519337c8698d1556df',
    ('best-fit', '1'): '5c4a56930c3afe97dd4c91b922ddf903826a4327192bc664a702d0c05e6457cd',
}


def header(kind, commands):
    body = b''.join(commands)
    return pack('<8I', 0xfeedfacf, 0x0100000c, 2, kind, len(commands), len(body), 0, 0) + body


def segment(address, name, size, sections=(), offset=None):
    offset = address if offset is None else offset
    body = b''.join(pack('<16s16sQQ8I', sec.encode(), name.encode(), va, length, fileoff,
                         0, 0, 0, 0, 0, 0, 0) for sec, va, length, fileoff in sections)
    return pack('<2I16s4Q4I', 0x19, 72 + len(body), name.encode(), address, size,
                offset, size, 5, 5, len(sections), 0) + body


def entry(identifier, offset):
    name = identifier.encode() + b'\0'
    name = name.ljust((len(name) + 7) & -8, b'\0')
    return pack('<IIQQII', 0x80000035, 32 + len(name), STOCK + offset, offset, 32, 0) + name


def put(data, offset, contents):
    data[offset:offset + len(contents)] = contents


def symbols(data, offset, items):
    table, strings = bytearray(), bytearray(b'\0')
    for name, kind, section, value in items:
        table.extend(pack('<IBBHQ', len(strings), kind, section, 0, value))
        strings.extend(name.encode() + b'\0')
    put(data, offset, table + strings)
    return pack('<6I', 2, 24, offset, len(items), offset + len(table), len(strings))


def collection(two_pages=False, overlap=False):
    data = bytearray(0x290000)
    kernel_map = {
        '__TEXT': (0x8000, PAGE), '__DATA_CONST': (0x40000, PAGE), '__LASTDATA_CONST': (0x54000, PAGE),
        '__TEXT_EXEC': (0xd0000, PAGE), '__KLD': (0xf4000, PAGE), '__LAST': (0xf8000, PAGE),
        '__KLDDATA': (0x230000, PAGE), '__DATA': (0x234000, PAGE), '__BOOTDATA': (0x244000, PAGE),
        '__LINKINFO': (0x280000, PAGE), '__LINKEDIT': (0x284000, 3 * PAGE),
    }
    text = 0x90000 if overlap else 0xac000
    amfi_map = {'__TEXT': (0x38000, PAGE), '__TEXT_EXEC': (text, PAGE),
                '__DATA_CONST': (0x58000, PAGE), '__DATA': (0x260000, PAGE), '__LINKEDIT': (0x284000, 3 * PAGE)}
    amfi_const, amfi_data = amfi_map['__DATA_CONST'][0], amfi_map['__DATA'][0]
    meta = [{'CFBundleIdentifier': AMFI, '_PrelinkExecutableLoadAddr': STOCK + 0x38000 - (1 << 64),
             '_PrelinkKmodInfo': STOCK + amfi_data - (1 << 64), 'OSBundleLibraries': {}}]
    info = plistlib.dumps({'_PrelinkInfoDictionary': meta})
    put(data, 0x100000, info)
    apple = [segment(STOCK + start, name, size, offset=start) for name, (start, size) in kernel_map.items()]
    apple.append(symbols(data, 0x284000, [(IMPORT, 0xf, 1, STOCK + 0xd0000), (SHIFT, 0xf, 1, STOCK + 0x40000)]))
    put(data, 0x8000, header(2, apple))
    amfi = [segment(STOCK + start, name, size, offset=start) for name, (start, size) in amfi_map.items()]
    put(data, 0x38000, header(11, amfi))
    pack_into('<Q', data, amfi_data + 156, STOCK + 0x38000)
    pack_into('<I', data, text, 0x94000000 | (0xd0000 - text) // 4)
    pack_into('<Q', data, amfi_const, 0x40000 | 0x81231234 << 32)
    starts = [0xffff] * 12
    starts[(amfi_const - 0x40000) // PAGE] = 0
    fixups = pack('<7I', 0, 28, 0, 0, 0, 1, 0) + pack('<II', 1, 8)
    fixups += pack('<IHHQIH', 46, PAGE, 8, 0x40000, 0, len(starts)) + pack('<12H', *starts)
    put(data, 0x284400, fixups)
    head_size = PAGE * (2 if two_pages else 1)
    top = [
        segment(STOCK, '__TEXT', head_size, offset=0),
        segment(STOCK + head_size, '__PRELINK_TEXT', 0x40000 - head_size, offset=head_size),
        segment(STOCK + 0x40000, '__DATA_CONST', 0x30000, offset=0x40000),
        segment(STOCK + 0x74000, '__TEXT_EXEC', 0x8c000, offset=0x74000),
        segment(STOCK + 0x100000, '__PRELINK_INFO', 0x120000,
                [('__info', STOCK + 0x100000, len(info), 0x100000)], offset=0x100000),
        segment(STOCK + 0x220000, '__DATA', 0x60000, offset=0x220000),
        segment(STOCK + 0x280000, '__LINKEDIT', 0x10000, offset=0x280000),
    ]
    if two_pages:
        top.insert(3, segment(STOCK + (text if overlap else 0x70000), '__DATA_SPTM', PAGE,
                              offset=text if overlap else 0x70000))
    top.extend((entry(KERNEL, 0x8000), entry(AMFI, 0x38000), pack('<4I', 0x80000034, 16, 0x284400, len(fixups))))
    put(data, 0, header(12, top))
    return data


def replacement_kernel():
    data = bytearray(0x40000)
    layout = [
        ('__TEXT', 0x4000, PAGE), ('__DATA_CONST', 0x40000, PAGE), ('__LASTDATA_CONST', 0x54000, PAGE),
        ('__TEXT_EXEC', 0xe0000, PAGE), ('__KLD', 0xf4000, PAGE), ('__LAST', 0xf8000, PAGE),
        ('__KLDDATA', 0x21c000, PAGE), ('__DATA', 0x220000, PAGE), ('__BOOTDATA', 0x234000, PAGE),
        ('__PRELINK_DATA', 0x248000, 0), ('__LINKINFO', 0x280000, PAGE), ('__LINKEDIT', 0x284000, PAGE),
    ]
    commands = []
    for i, (name, start, size) in enumerate(layout):
        fileoff = i * PAGE
        sections = [('__thread_starts', BASE + start + 0x800, 8, 0x800)] if name == '__TEXT' else []
        commands.append(segment(BASE + start, name, size, sections, fileoff))
    commands.append(symbols(data, 0x3c000, [
        (IMPORT, 0xf, 1, BASE + 0xe0000), (SHIFT, 0xf, 1, BASE + 0x40100), (REPLACEMENT, 0xf, 1, BASE + 0x40108),
    ]))
    put(data, 0, header(2, commands))
    put(data, 0x800, pack('<2I', 0, 0xffffffff))
    return data


def native_object(size, log_format=None):
    data = bytearray(0x1000)
    specs = [
        ('__text', '__TEXT', 0, pack('<2I', 0x94000000, 0xd65f03c0), 0x400, 0x700, 1),
        ('__const', '__DATA', 8, b'f' * size, 0x420, 0, 0),
        ('__data', '__DATA', 8 + size, pack('<Q', 0), 0x650, 0x708, 1),
    ]
    if log_format is not None:
        specs.append(('__cstring', '__TEXT', 16 + size, log_format + b'\0', 0x600, 0, 0))
    sections = []
    for name, seg, address, contents, offset, relocoff, count in specs:
        sections.append(pack('<16s16sQQ8I', name.encode(), seg.encode(), address, len(contents),
                             offset, 3, relocoff, count, 0, 0, 0, 0))
        put(data, offset, contents)
    reloc = 3 | 1 << 27
    put(data, 0x700, pack('<4I', 0, reloc | 2 << 28 | 2 << 25 | 1 << 24, 0, reloc | 3 << 25))
    raw = pack('<2I16s4Q4I', 0x19, 72 + 80 * len(sections), b'', 0, 0, 0, 0, 7, 7, len(sections), 0)
    symtab = symbols(data, 0x800, [('_start', 0xf, 1, 0), ('_stop', 0xf, 1, 4),
                                  ('_firmware', 0xf, 2, 8), (IMPORT, 1, 0, 0)])
    put(data, 0, header(1, [raw + b''.join(sections), symtab]))
    return data


class OwnedKCTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.base = self.root / 'base.bin'
        self.kernel = self.root / 'kernel.macho'
        self.kernel.write_bytes(replacement_kernel())
        self.descriptors = []
        for name, size in (('Small', 24), ('Large', 384), ('Codeless', 0)):
            spec = dict(name=name, bundle=f'com.unixnu.driver.{name}', libraries={}, personalities={})
            if size:
                obj, objects = self.root / f'{name}.o', self.root / f'{name}.objects'
                obj.write_bytes(native_object(size))
                objects.write_text(json.dumps([str(obj)]))
                spec.update(objects=str(objects), start='_start', stop='_stop')
            descriptor = self.root / f'{name}.json'
            descriptor.write_text(json.dumps(spec))
            self.descriptors.append(descriptor)

    def run_tool(self, file, *args, **options):
        env = {name: value for name, value in os.environ.items() if not name.startswith(('KC_', 'PIANO_'))}
        return subprocess.run([sys.executable, HERE / file, *args], capture_output=True, text=True,
                              env=env | options, timeout=20)

    def test_layout_pair_has_relink_flags_and_input_hashes(self):
        self.base.write_bytes(collection(two_pages=True))
        shell = self.root / 'segaddrs.sh'
        result = self.run_tool('kc_layout.py', self.base, self.kernel, '--write', shell)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        layout = json.loads(shell.with_suffix('.json').read_text())
        self.assertEqual(layout['base_kc_sha256'], hashlib.sha256(self.base.read_bytes()).hexdigest())
        self.assertEqual(layout['layout_reference_kernel_sha256'], hashlib.sha256(self.kernel.read_bytes()).hexdigest())
        self.assertEqual(layout['DATA_CONST_START'], 0x40000)
        self.assertEqual(layout['DATA_START'], 0x21c000)
        flags = subprocess.check_output(['bash', shell], text=True)
        self.assertIn(f'-Wl,-segaddr,__TEXT,{BASE + PAGE:#x}', flags)
        self.assertIn(f'-Wl,-segaddr,__KLDDATA,{BASE + 0x21c000:#x}', flags)

    def test_xml_fixups_imports_and_native_placement(self):
        for two_pages in (False, True):
            self.base.write_bytes(collection(two_pages))
            for mode, const in EXPECTED_SHA256:
                with self.subTest(two_pages=two_pages, mode=mode, const=const):
                    output = self.root / 'owned.bin'
                    result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI, '--native',
                                           *self.descriptors, KC_NATIVE_PLACEMENT=mode, KC_NATIVE_CONST_TO_TEXT=const)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    checked = self.run_tool('check-kc-output.py', output, *self.descriptors)
                    self.assertEqual(checked.returncode, 0, checked.stdout + checked.stderr)
                    data = output.read_bytes()
                    self.assertEqual(hashlib.sha256(data).hexdigest(), EXPECTED_SHA256[mode, const])
                    kc = Kernelcache(data)
                    rows = {row['CFBundleIdentifier']: row for row in prelink_info(kc)['_PrelinkInfoDictionary']}
                    meta = next(seg for seg in kc.segments if seg['name'] == '__PRELINK_INFO')
                    self.assertTrue(kc.section_data(meta['sections'][0]).startswith(b'<?xml '))
                    self.assertNotIn('com.unixnu.driver.Codeless', kc.entries)
                    self.assertNotIn('_PrelinkExecutableLoadAddr', rows['com.unixnu.driver.Codeless'])
                    self.assertNotIn('__DATA_SPTM', {seg['name'] for seg in kc.segments})
                    chains = {site: (target, auth, diversity) for site, _, target, auth, diversity, *_ in kc.chained_sites()}
                    self.assertEqual(chains[BASE + 0x58000], (BASE + 0x40108, True, 0x1234))
                    for name in ('Small', 'Large'):
                        macho = kc.macho(f'com.unixnu.driver.{name}')
                        segs = {seg['name']: seg for seg in macho['segments']}
                        expected = '__TEXT' if const == '1' else '__DATA_CONST'
                        self.assertIn('__const', {sec['name'] for sec in segs[expected]['sections']})
                        data_address = segs['__DATA']['va']
                        self.assertEqual(chains[data_address + 0xd0], (BASE + 0xe0000, False, 0))
                        self.assertEqual(chains[data_address + 180], (segs['__TEXT_EXEC']['va'], True, 0xe4fe))

    def test_kext_uuid_tracks_log_string_changes(self):
        self.base.write_bytes(collection())
        bundle = 'com.unixnu.driver.Small'
        output = self.root / 'owned.bin'
        uuids = []
        for log_format in (b'Small: %u', b'Small: %u', b'Small: %s'):
            (self.root / 'Small.o').write_bytes(native_object(24, log_format))
            result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI,
                                   '--native', *self.descriptors)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            kc = Kernelcache(output.read_bytes())
            macho = kc.macho(bundle)
            uuid = next(kc.data[pos + 8:pos + 24]
                        for cmd, pos, _ in load_commands(kc.data, macho['header_at']) if cmd == 0x1b)
            row = next(row for row in prelink_info(kc)['_PrelinkInfoDictionary'] if row['CFBundleIdentifier'] == bundle)
            self.assertEqual(uuid, row['OSBundleUUID'])
            cstrings = next(sec for seg in macho['segments'] for sec in seg['sections'] if sec['name'] == '__cstring')
            self.assertEqual(kc.section_data(cstrings), log_format + b'\0')
            uuids.append(uuid)
        self.assertEqual(uuids[0], uuids[1])
        self.assertNotEqual(uuids[1], uuids[2])

    def test_space_caps_data_const_gap_at_region_end(self):
        for low, occupied_start, occupied_end, gap_end in (
            (0x58000, 0x58000, 0x5cdf0, 0x70000),
            (0x5cde9, 0x6fff9, 0x70000, 0x6fff0),
        ):
            with self.subTest(low=hex(low)):
                data = collection()
                put(data, 0x8000, header(2, [
                    segment(STOCK + offset, name, size, offset=offset)
                    for name, offset, size in (
                        ('__LASTDATA_CONST', 0x54000, low - 0x54000), ('__TEXT_EXEC', 0xd0000, PAGE),
                        ('__PRELINK_DATA', 0x248000, 0),
                    )
                ]))
                put(data, 0x38000, header(11, [
                    segment(STOCK + occupied_start, '__DATA_CONST', occupied_end - occupied_start, offset=occupied_start),
                    segment(STOCK + 0x74000, '__TEXT_EXEC', PAGE, offset=0x74000),
                ]))
                self.base.write_bytes(data)
                report = self.root / 'space.json'
                gap_size = gap_end - 0x5cdf0
                result = self.run_tool('../k27/kc-space.py', self.base, '--top', '0', '--json', report,
                                       '--fit', f'DATA_CONST={gap_size}', '--fit', f'DATA_CONST={gap_size + 16}')
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                space = json.loads(report.read_text())
                region = space['regions']['__DATA_CONST']
                self.assertEqual(region['high'], '0x70000')
                self.assertEqual(region['largest_gap'], gap_size)
                self.assertEqual(region['top_gaps'], [{'at': '0x5cdf0', 'bytes': gap_size}])
                self.assertEqual([fit['at'] for fit in space['fit']], ['0x5cdf0', None])

    def test_explicit_layout_is_bound_to_its_base(self):
        self.base.write_bytes(collection())
        shell = self.root / 'segaddrs.sh'
        result = self.run_tool('kc_layout.py', self.base, self.kernel, '--write', shell)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        output = self.root / 'owned.bin'
        layout = str(shell.with_suffix('.json'))
        result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI, KC_SEGADDRS_JSON=layout)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.base.write_bytes(collection(two_pages=True))
        result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI, KC_SEGADDRS_JSON=layout)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn('refers to a different base KC', result.stderr)

    def test_unused_top_level_segment_cannot_contain_a_retained_kext(self):
        self.base.write_bytes(collection(two_pages=True, overlap=True))
        output = self.root / 'bad.bin'
        result = self.run_tool('kc-build.py', self.base, self.kernel, output, '--keep', AMFI)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn('top-level segment __DATA_SPTM is not rebuilt, but holds', result.stderr)
        self.assertFalse(output.exists())

    def test_pac_discriminator(self):
        self.assertEqual(siphash24(bytes(range(16)), bytes(range(15))), 0xa129ca6149be45e5)
        self.assertEqual(discriminator('_ZN10IOService5startEPS_'), 0x9d8a)

    def test_strict_vtable_rejects_wrong_declaration_discriminator(self):
        check = runpy.run_path(str(HERE / 'kc-build.py'))['check_vtable']
        kc = SimpleNamespace(base=STOCK, macho=lambda name: name,
                             symbols=lambda _: [('__ZTV4Base', 0xf, 1, 0, STOCK + 0x100)])
        spec = dict(base='Base', base_kext='fixture', **{'class': 'Demo'}, slots=1, check_pac=True)
        definitions = {'__ZTV4Demo': BASE + 0x200}
        segments = {'__TEXT_EXEC': {'va': BASE + 0x400, 'data': b'\0' * 32}}
        stock = {BASE + 0x110: (BASE + 0x300, True, 0x6497, True, 0)}
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            check(kc, spec, definitions, [(BASE + 0x210, BASE + 0x400, True, 0x6497, True, 0)], segments, stock)
            with self.assertRaisesRegex(LinkError, 'Demo: strict vtable check failed'):
                check(kc, spec, definitions, [(BASE + 0x210, BASE + 0x400, True, 0xa9a3, True, 0)], segments, stock)
        self.assertIn('0 problem slots', output.getvalue())
        self.assertIn('vtable slot 0: driver PAC', output.getvalue())


if __name__ == '__main__':
    unittest.main()
