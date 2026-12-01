#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host tests for the KC and external builder validator."""
import json
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from kc_fixture import PAGE, kc_bytes, prelink_plist

CHECK = Path(__file__).resolve().parents[1] / 'check-kc-output.py'
CODE = 'com.unixnu.driver.PianoNative'
CODELESS = 'com.unixnu.driver.PianoCodeless'


class ValidatorTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='kc validator ')
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.kc = self.root / 'linked KC.bin'
        self.builder = self.root / 'scripts/kc-build.py'
        self.builder.parent.mkdir()

    def invoke(self, *args):
        return subprocess.run([sys.executable, str(CHECK), *map(str, args)], capture_output=True, text=True, timeout=15)

    def descriptor(self, bundle, **fields):
        descriptor = self.root / f'{bundle}.json'
        descriptor.write_text(json.dumps(dict(bundle=bundle, **fields)))
        return descriptor

    def assert_refused(self, result, message):
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertIn(message, result.stderr)
        self.assertNotIn('Traceback', result.stderr)

    def test_accepts_page_padded_plist_with_native_and_codeless_identifiers(self):
        self.kc.write_bytes(kc_bytes(prelink_plist(CODE, CODELESS, 'com.apple.kernel')))
        result = self.invoke(self.kc, self.descriptor(CODE, objects='/synthetic'), self.descriptor(CODELESS))
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('2 expected bundles', result.stdout)

    def test_lists_missing_descriptors_in_sorted_order(self):
        self.kc.write_bytes(kc_bytes(prelink_plist('com.apple.kernel')))
        result = self.invoke(self.kc, self.descriptor(CODE), self.descriptor(CODELESS))
        self.assert_refused(result, f'missing native bundles: {CODELESS}, {CODE}')

    def test_requires_bundle_field_in_descriptor(self):
        self.kc.write_bytes(kc_bytes(prelink_plist(CODE)))
        descriptor = self.root / 'missing-bundle.json'
        descriptor.write_text('{}')
        self.assert_refused(self.invoke(self.kc, descriptor), 'descriptor lacks a valid bundle identifier')

    def test_refuses_binary_truncated_and_malformed_plists(self):
        xml = prelink_plist(CODE)
        for contents, message in (
            (prelink_plist(CODE, fmt=plistlib.FMT_BINARY), 'binary plist (bplist00)'),
            (b'\n' + xml, 'starting with <?xml '),
            (xml.removesuffix(b'</plist>\n'), 'invalid XML plist'),
            (xml.replace(b'</array>', b'</dict>'), 'invalid XML plist'),
            (xml + b'\0garbage', 'invalid XML plist'),
            (xml.replace(b'<plist version="1.0">', b'<other>').replace(b'</plist>', b'</other>'), 'invalid XML plist'),
            (xml.replace(b'<array>', b'<array><unexpected/>'), 'invalid plist element'),
            (plistlib.dumps({'other': []}), '_PrelinkInfoDictionary must be an array'),
            (plistlib.dumps({'_PrelinkInfoDictionary': {}}), '_PrelinkInfoDictionary must be an array'),
            (plistlib.dumps({'_PrelinkInfoDictionary': [{'CFBundleIdentifier': 42}]}), 'lacks a valid CFBundleIdentifier'),
        ):
            with self.subTest(message=message, prefix=contents[:40]):
                self.kc.write_bytes(kc_bytes(contents))
                self.assert_refused(self.invoke(self.kc), message)

    def test_refuses_corrupt_macho_and_unaligned_or_out_of_bounds_segments(self):
        good = kc_bytes(prelink_plist(CODE))
        for blob, message in ((good[:31], 'truncated 64-bit Mach-O header'),
                              (good[:45], 'truncated Mach-O load command table'),
                              (good[:-1], 'segment extent out of bounds')):
            with self.subTest(message=message):
                self.kc.write_bytes(blob)
                self.assert_refused(self.invoke(self.kc), message)
        prelink = 32 + 72
        for offset, fmt, value, message in (
            (0, '<I', 0xfeedface, '64-bit arm64 MH_FILESET'),
            (4, '<I', 0x01000007, '64-bit arm64 MH_FILESET'),
            (12, '<I', 2, '64-bit arm64 MH_FILESET'),
            (16, '<I', 1, 'count does not match table size'),
            (20, '<I', PAGE, 'load command table size or count'),
            (36, '<I', 0, 'invalid 64-bit Mach-O load command size'),
            (36, '<I', 71, 'invalid 64-bit Mach-O load command size'),
            (36, '<I', 64, 'truncated LC_SEGMENT_64'),
            (32 + 24, '<Q', 1, 'not 16 KiB aligned'),
            (prelink + 32, '<Q', PAGE + 1, 'not 16 KiB aligned'),
            (prelink + 40, '<Q', PAGE + 1, 'not 16 KiB aligned'),
            (prelink + 48, '<Q', PAGE - 1, 'not 16 KiB aligned'),
            (prelink + 64, '<I', 2, 'invalid LC_SEGMENT_64 section count'),
            (prelink + 8, '<16s', b'__OTHER', 'missing __PRELINK_INFO segment'),
            (prelink + 72 + 40, '<Q', PAGE + 1, 'section extent out of bounds'),
            (prelink + 72 + 48, '<I', PAGE + 1, 'section location'),
        ):
            with self.subTest(offset=offset, value=value):
                broken = bytearray(good)
                struct.pack_into(fmt, broken, offset, value)
                self.kc.write_bytes(broken)
                self.assert_refused(self.invoke(self.kc), message)

    def test_preflight_reads_source_without_importing_it(self):
        self.builder.write_text("raise RuntimeError('must never run')\n"
                                "# plistlib.dumps(plist, fmt=plistlib.FMT_BINARY)\n"
                                "plistlib.loads(input, fmt=plistlib.FMT_BINARY)\n"
                                "plistlib.dumps(plist, fmt=plistlib.FMT_XML)\n")
        result = self.invoke('--tree', self.root)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_preflight_refuses_binary_serializer_and_invalid_or_missing_source(self):
        for source in (
            'import plistlib\nplistlib.dumps(plist,\n    fmt=plistlib.FMT_BINARY)\n',
            'from plistlib import FMT_BINARY as binary, dump as write\nwrite(plist, file, fmt=binary)\n',
        ):
            with self.subTest(source=source):
                self.builder.write_text(source)
                self.assert_refused(self.invoke('--tree', self.root), '_PrelinkInfoDictionary requires FMT_XML')
        self.builder.write_text('def invalid(')
        self.assert_refused(self.invoke('--tree', self.root), 'kc-build.py')
        self.builder.unlink()
        self.assert_refused(self.invoke('--tree', self.root), 'kc-build.py')


if __name__ == '__main__':
    unittest.main()
