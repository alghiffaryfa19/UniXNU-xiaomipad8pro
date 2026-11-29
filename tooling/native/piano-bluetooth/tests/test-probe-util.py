#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026 Leo Zhang. All rights reserved.
"""Host checks of piano-bt-probe's test-peer modes without a controller.

1. probe-util.h (pure C) through a small C driver: address parsing and matching (also bluetoothd's IOHIDUserDevice forms:
   SerialNumber and LocationID, either byte order; the Product fallback; the address shape for a log line), bounds, the keyboard
   usage table against the test peer's keymap (mirrored below), the interrupt-report decoder and the text escaping.
   probe.m's own registry matcher (dictNames) on property dictionaries shaped as 27.3 bluetoothd's IOHIDUserDevice.
2. The real probe.m, built as build-runtime.py builds it but signed ad hoc WITHOUT the private entitlement (AMFI kills that one
   off the tablet): every new mode's argument errors exit 2 before any framework call, and --hid-watch (IOKit only) completes on
   this Mac for an address no device has. No mode that pages, pairs or scans is run here.
"""
import os
import platform
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
UTIL_DRIVER = r'''
#include <stdio.h>
#include "probe-util.h"
int main(int argc, char **argv)
{
    if (argc < 2) return 2;
    const char *op = argv[1];
    uint8_t a[6], b[6];
    if (!strcmp(op, "parse")) {
        if (!pbp_parse_addr(argv[2], a)) { puts("bad"); return 0; }
        char s[18], t[6]; pbp_format_addr(a, s); pbp_addr_tail(a, t); printf("%s %s\n", s, t); return 0;
    }
    if (!strcmp(op, "find")) {
        if (!pbp_find_addr(argv[2], a)) { puts("none"); return 0; }
        char s[18]; pbp_format_addr(a, s); puts(s); return 0;
    }
    if (!strcmp(op, "has")) { pbp_parse_addr(argv[2], a); printf("%d\n", pbp_text_has_addr(a, argv[3])); return 0; }
    if (!strcmp(op, "bytes")) {
        pbp_parse_addr(argv[2], a);
        size_t n = strlen(argv[3]) / 2;
        uint8_t raw[16];
        for (size_t i = 0; i < n && i < 16; i++) raw[i] = (uint8_t)(pbp_hex(argv[3][2 * i]) << 4 | pbp_hex(argv[3][2 * i + 1]));
        printf("%d\n", pbp_addr_matches_bytes(a, raw, n)); (void)b; return 0;
    }
    if (!strcmp(op, "bounded")) { printf("%ld\n", pbp_bounded(argv[2], atol(argv[3]), atol(argv[4]))); return 0; }
    if (!strcmp(op, "hidtext")) { pbp_parse_addr(argv[2], a); printf("%d\n", pbp_hid_text_names_addr(a, argv[3])); return 0; }
    if (!strcmp(op, "locid")) { pbp_parse_addr(argv[2], a); printf("%u\n", pbp_bt_location_id(a)); return 0; }
    if (!strcmp(op, "loc")) { pbp_parse_addr(argv[2], a); printf("%d\n", pbp_location_names_addr(a, atoll(argv[3]))); return 0; }
    if (!strcmp(op, "form")) {
        char tail[6]; const char *f = pbp_addr_text_form(strcmp(argv[2], "NULL") ? argv[2] : NULL, tail); printf("%s %s\n", f, tail);
        return 0;
    }
    if (!strcmp(op, "product")) { printf("%d\n", pbp_product_matches(argv[2], argv[3])); return 0; }
    if (!strcmp(op, "fallback")) { printf("%d\n", pbp_hid_fallback_ok((unsigned)atoi(argv[2]), (unsigned)atoi(argv[3]))); return 0; }
    if (!strcmp(op, "usage")) { printf("%d\n", pbp_usage_char((unsigned)strtoul(argv[2], NULL, 16), atoi(argv[3]))); return 0; }
    if (!strcmp(op, "escape")) { char buf[64] = ""; for (const char *p = argv[2]; *p; p++) pbp_text_append(buf, sizeof buf, *p); puts(buf); return 0; }
    if (!strcmp(op, "reports")) {  /* hex reports, one per argument */
        struct pbp_hid_state s; memset(&s, 0, sizeof s);
        for (int i = 2; i < argc; i++) {
            size_t n = strlen(argv[i]) / 2; uint8_t r[64];
            for (size_t j = 0; j < n && j < 64; j++) r[j] = (uint8_t)(pbp_hex(argv[i][2 * j]) << 4 | pbp_hex(argv[i][2 * j + 1]));
            pbp_hid_report(&s, r, n);
        }
        printf("reports=%lu kb=%lu mouse=%lu other=%lu downs=%lu text=%s dx=%ld dy=%ld wheel=%ld buttons=%lu\n", s.reports,
               s.keyboard_reports, s.mouse_reports, s.other_reports, s.key_downs, s.text, s.dx, s.dy, s.wheel, s.button_presses);
        return 0;
    }
    return 2;
}
'''

# The test peer's ASCII -> (usage, shift) table (its HID emulator's keymap), the inverse of pbp_usage_char.
PEER = {'0': (0x27, 0), ' ': (0x2c, 0), '\n': (0x28, 0), '\t': (0x2b, 0), '-': (0x2d, 0), '_': (0x2d, 1), '=': (0x2e, 0),
        '+': (0x2e, 1), '.': (0x37, 0), ',': (0x36, 0), '/': (0x38, 0), '?': (0x38, 1), ';': (0x33, 0), ':': (0x33, 1),
        "'": (0x34, 0), '"': (0x34, 1), '!': (0x1e, 1), '@': (0x1f, 1), '#': (0x20, 1), '$': (0x21, 1), '%': (0x22, 1),
        '*': (0x25, 1), '(': (0x26, 1), ')': (0x27, 1), '[': (0x2f, 0), ']': (0x30, 0), '\\': (0x31, 0), '<': (0x36, 1),
        '>': (0x37, 1)}
for i in range(26):
    PEER[chr(97 + i)] = (4 + i, 0)
    PEER[chr(65 + i)] = (4 + i, 1)
for i in range(9):
    PEER[chr(49 + i)] = (0x1e + i, 0)


def peer_type(text):
    """The interrupt reports the test peer sends for `hid type TEXT` (key down, key up per character)."""
    out = []
    for ch in text:
        usage, shift = PEER[ch]
        out.append('a101%02x00%02x0000000000' % (0x02 if shift else 0, usage))
        out.append('a101' + '00' * 8)
    return out


def peer_mouse(dx, dy, btn=0):
    steps = max(1, (max(abs(dx), abs(dy)) + 126) // 127)
    out = []
    for k in range(steps):
        sx = dx // steps + (1 if k < dx % steps else 0) if dx >= 0 else -((-dx) // steps + (1 if k < (-dx) % steps else 0))
        sy = dy // steps + (1 if k < dy % steps else 0) if dy >= 0 else -((-dy) // steps + (1 if k < (-dy) % steps else 0))
        out.append('a102%02x%02x%02x00' % (btn, sx & 0xff, sy & 0xff))
    return out


def escape(text):
    return ''.join(c if c.isascii() and (c.isalnum() or c in '._-') else '%%%02X' % ord(c) for c in text)


@unittest.skipUnless(platform.system() == 'Darwin' and shutil.which('xcrun'), 'needs the macOS SDK')
class ProbeUtilTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='bt-probe-util ')
        src = Path(cls.tmp.name) / 'driver.c'
        src.write_text(UTIL_DRIVER)
        cls.exe = Path(cls.tmp.name) / 'driver'
        subprocess.run(['xcrun', 'clang', '-O1', '-Wall', '-Wextra', '-Werror', '-I', str(HERE), str(src), '-o', str(cls.exe)],
                       check=True, timeout=120)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_util(self, *args):
        return subprocess.run([str(self.exe), *args], check=True, capture_output=True, text=True, timeout=30).stdout.strip()

    def test_parse(self):
        self.assertEqual(self.run_util('parse', '0A-1B-2C-3D-4E-5F'), '0a-1b-2c-3d-4e-5f 4e-5f')
        self.assertEqual(self.run_util('parse', '0a:1b:2c:3d:4e:5f'), '0a-1b-2c-3d-4e-5f 4e-5f')
        for bad in ('0A-1B-2C-3D-4E-5', '0A-1B-2C-3D-4E-5F9', '0A-1B:2C-3D-4E-5F', 'G0-1B-2C-3D-4E-5F', '0A.1B.2C.3D.4E.5F', ''):
            self.assertEqual(self.run_util('parse', bad), 'bad', bad)

    def test_find_and_match(self):
        self.assertEqual(self.run_util('find', 'Public 0A:1B:2C:3D:4E:5F'), '0a-1b-2c-3d-4e-5f')
        self.assertEqual(self.run_util('find', 'no address here'), 'none')
        self.assertEqual(self.run_util('find', 'a0A:1B:2C:3D:4E:5F'), 'none')  # a 13th hex digit: not an address
        target = '0A-1B-2C-3D-4E-5F'
        for text, want in (('0a-1b-2c-3d-4e-5f', '1'), ('0A1B2C3D4E5F', '1'), ('0a:1b:2c:3d:4e:5f', '1'),
                           ('Bluetooth 0a-1b-2c-3d-4e-5f', '1'), ('0a-1b-2c-3d-4e-5e', '0'), ('Bluetooth', '0'),
                           ('0A1B2C3D4E5F00', '0'), ('', '0')):
            self.assertEqual(self.run_util('has', target, text), want, text)
        self.assertEqual(self.run_util('bytes', target, '0a1b2c3d4e5f'), '1')
        self.assertEqual(self.run_util('bytes', target, '5f4e3d2c1b0a'), '1')  # HCI little-endian order
        self.assertEqual(self.run_util('bytes', target, '5f4e3d2c1b0b'), '0')
        self.assertEqual(self.run_util('bytes', target, '0a1b2c3d4e5f00'), '0')

    def test_bluetoothd_hid_forms(self):
        # 27.3 bluetoothd: SerialNumber "%02X:%02X:%02X:%02X:%02X:%02X" of the device's address bytes, LocationID their last
        # four with the third byte's top bit cleared; the HID profile's lookup key DeviceAddress uses '-' (HardwareAddressToCString).
        # The target is a documentation address: its third and fourth bytes have the top bit set (the clear is seen in both
        # byte orders) and every byte has letters (the case forms differ).
        target = 'AA-BB-CC-DD-EE-FF'
        for text, want in (('AA:BB:CC:DD:EE:FF', '1'), ('aa:bb:cc:dd:ee:ff', '1'), ('aa-bb-cc-dd-ee-ff', '1'), ('AABBCCDDEEFF', '1'),
                           ('FF:EE:DD:CC:BB:AA', '2'), ('ff-ee-dd-cc-bb-aa', '2'), ('FFEEDDCCBBAA', '2'),
                           ('AA:BB:CC:DD:EE:FE', '0'), ('FE:EE:DD:CC:BB:AA', '0'), ('Test Peer', '0'), ('', '0')):
            self.assertEqual(self.run_util('hidtext', target, text), want, text)
        # a palindrome-free address: the forward form never reads as reversed
        self.assertEqual(self.run_util('hidtext', '0A-1B-2C-3D-4E-5F', '0a:1b:2c:3d:4e:5f'), '1')
        loc = (0xCC & 0x7F) << 24 | 0xDD << 16 | 0xEE << 8 | 0xFF
        self.assertEqual(self.run_util('locid', target), str(loc))
        rloc = (0xDD & 0x7F) << 24 | 0xCC << 16 | 0xBB << 8 | 0xAA
        for value, want in ((loc, '1'), (rloc, '2'), (loc + 1, '0'), (loc | 0x80000000, '0'), (-1, '0'), (0, '0')):
            self.assertEqual(self.run_util('loc', target, str(value)), want, value)
        # the formula held on every Bluetooth IOHIDUserDevice of a macOS 26 lab Mac (LocationID == its SerialNumber's last four
        # octets, the third's top bit cleared; never the reversed order); here on a synthetic address
        self.assertEqual(self.run_util('locid', '00-00-b2-e4-63-18'), str(0x32e46318))

    def test_address_form_for_the_log(self):
        for text, want in (('AA:BB:CC:DD:EE:FF', 'colon-upper ee-ff'), ('aa:bb:cc:dd:ee:ff', 'colon-lower ee-ff'),
                           ('AA-BB-CC-DD-EE-FF', 'dash-upper ee-ff'), ('aa-bb-cc-dd-ee-ff', 'dash-lower ee-ff'),
                           ('AABBCCDDEEFF', 'plain-upper ee-ff'), ('12:34:56:78:90:12', 'colon-upper 90-12'),
                           ('AA:BB:cc:DD:EE:FF', 'mixed ee-ff'), ('AA:BB-CC:DD:EE:FF', 'mixed ee-ff'),
                           ('AA:BB:CC:DD:EE', 'other none'), ('AA:BB:CC:DD:EE:FF:00', 'other none'), ('ABC123XYZ', 'other none'),
                           ('AA:BB:CC:DDEE:FF', 'other none'), ('NULL', 'none none')):
            self.assertEqual(self.run_util('form', text), want, text)

    def test_product_fallback(self):
        for a, b, want in (('Test Peer', 'Test Peer', '1'), ('test peer', 'Test Peer', '1'),
                           ('Test Peer', 'Test', '0'), ('Test', 'Test Peer', '0'),
                           ('', 'x', '0'), ('x', '', '0')):
            self.assertEqual(self.run_util('product', a, b), want, (a, b))
        for address, candidates, want in ((0, 1, '1'), (0, 0, '0'), (0, 2, '0'), (1, 1, '0'), (2, 0, '0')):
            self.assertEqual(self.run_util('fallback', str(address), str(candidates)), want, (address, candidates))

    def test_bounded(self):
        self.assertEqual(self.run_util('bounded', '30', '5', '120'), '30')
        for bad in ('4', '121', '30s', '', '-5'):
            self.assertEqual(self.run_util('bounded', bad, '5', '120'), '0', bad)

    def test_usage_table_inverts_the_peer_keymap(self):
        for ch, (usage, shift) in PEER.items():
            self.assertEqual(self.run_util('usage', '%x' % usage, str(shift)), str(ord(ch)), repr(ch))
        self.assertEqual(self.run_util('usage', 'e1', '0'), '0')  # a modifier has no character

    def test_escape(self):
        self.assertEqual(self.run_util('escape', 'Hello piano-1.x_y'), 'Hello%20piano-1.x_y')
        self.assertEqual(self.run_util('escape', 'a=b%c'), 'a%3Db%25c')

    def test_peer_type_and_mouse(self):
        text = 'Hello, Pad 8! a-b_c'
        line = self.run_util('reports', *peer_type(text), *peer_mouse(300, -40, 0), 'a10201000000', 'a10200000000')
        self.assertEqual(line, 'reports=%d kb=%d mouse=5 other=0 downs=%d text=%s dx=300 dy=-40 wheel=0 buttons=1'
                         % (2 * len(text) + 5, 2 * len(text), len(text), escape(text)))

    def test_held_key_short_and_other_reports(self):
        # The same key held in two reports is one key down; a report too short for its ID or of another ID is counted as
        # other, and a frame that is not DATA|Input (0xa1) or has no ID is not a report.
        held = 'a1010000040000000000'
        line = self.run_util('reports', held, held, 'a101' + '00' * 8, 'a1', 'a10102', 'a103010203', 'a2010000050000000000')
        self.assertEqual(line, 'reports=5 kb=3 mouse=0 other=2 downs=1 text=a dx=0 dy=0 wheel=0 buttons=0')
        # Shift (left 0x02 or right 0x20) selects the shifted character; two keys in one report are two key downs.
        line = self.run_util('reports', 'a1012000041e00000000', 'a101' + '00' * 8, 'a1010000050600000000')
        self.assertIn('downs=4 text=A%21bc', line)


MATCH_DRIVER = r'''
#define main probe_main
#include "probe.m"
#undef main
/* dictNames on a property dictionary given as a plist (argv[2]), against the address argv[1]: the key or "none" */
int main(int argc, const char *argv[])
{
    @autoreleasepool {
        if (argc != 3) return 2;
        uint8_t a[6];
        if (!pbp_parse_addr(argv[1], a)) return 2;
        NSData *data = [NSData dataWithContentsOfFile:@(argv[2])];
        NSDictionary *d = [NSPropertyListSerialization propertyListWithData:data options:0 format:NULL error:NULL];
        if (![d isKindOfClass:[NSDictionary class]]) return 3;
        char key[80];
        puts(dictNames(d, a, key, sizeof key) ? key : "none");
    }
    return 0;
}
'''


@unittest.skipUnless(platform.system() == 'Darwin' and shutil.which('xcrun'), 'needs the macOS SDK')
class ProbeMatcherTests(unittest.TestCase):
    """probe.m's dictNames on dictionaries shaped as a Bluetooth IOHIDUserDevice's registry properties."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='bt-probe-match ')
        src = Path(cls.tmp.name) / 'match.m'
        src.write_text(MATCH_DRIVER)
        cls.exe = Path(cls.tmp.name) / 'match'
        sdk = subprocess.run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-isysroot', sdk, '-O1', '-Wall', '-Wno-unused-function',
                        '-Wno-deprecated-declarations', '-fobjc-arc', '-fblocks', '-I', str(HERE), '-framework', 'Foundation',
                        '-framework', 'IOBluetooth', '-framework', 'CoreBluetooth', '-framework', 'IOKit', str(src), '-o', str(cls.exe)],
                       check=True, timeout=300)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def match(self, props, address='AA-BB-CC-DD-EE-FF'):
        import plistlib
        f = Path(self.tmp.name) / 'props.plist'
        f.write_bytes(plistlib.dumps(props))
        return subprocess.run([str(self.exe), address, str(f)], check=True, capture_output=True, text=True, timeout=30).stdout.strip()

    # the property set of a macOS 26 Bluetooth IOHIDUserDevice (lab Mac, ioreg), with the address and the numbers replaced
    BASE = {'Transport': 'Bluetooth', 'Product': 'Test Peer', 'Manufacturer': 'Apple Inc.', 'VendorID': 0x1234,
            'ProductID': 0x5678, 'VersionNumber': 785, 'VendorIDSource': 1, 'PrimaryUsagePage': 1, 'PrimaryUsage': 6,
            'RequestTimeout': 5000000, 'HIDVirtualDevice': False, 'Authenticated': True, 'RegisterService': False,
            'ExtendedData': [67043328, 66060288], 'IOGeneralInterest': 'IOCommand is not serializable',
            'IOCFPlugInTypes': {'FA12FA38-6F1A-11D4-BA0C-0005028F18D5': 'IOHIDFamily.kext/Contents/PlugIns/IOHIDLib.plugin'},
            'ReportDescriptor': bytes.fromhex("05010906a1018501050719"), 'MaxInputReportSize': 9}

    def test_bluetoothd_serial_number(self):
        self.assertEqual(self.match(dict(self.BASE, SerialNumber='AA:BB:CC:DD:EE:FF')), 'SerialNumber')
        self.assertEqual(self.match(dict(self.BASE, SerialNumber='FF:EE:DD:CC:BB:AA')), 'SerialNumber.reversed')
        self.assertEqual(self.match(dict(self.BASE, DeviceAddress='aa-bb-cc-dd-ee-ff')), 'DeviceAddress')
        self.assertEqual(self.match(dict(self.BASE, SerialNumber='12:34:56:78:9A:BC')), 'none')   # another device

    def test_location_id_only_on_bluetooth(self):
        loc = (0xCC & 0x7F) << 24 | 0xDD << 16 | 0xEE << 8 | 0xFF
        rloc = (0xDD & 0x7F) << 24 | 0xCC << 16 | 0xBB << 8 | 0xAA
        self.assertEqual(self.match(dict(self.BASE, LocationID=loc)), 'LocationID')
        self.assertEqual(self.match(dict(self.BASE, LocationID=rloc)), 'LocationID.reversed')
        self.assertEqual(self.match(dict(self.BASE, Transport='USB', LocationID=loc)), 'none')
        self.assertEqual(self.match(dict(self.BASE, LocationID=loc + 1)), 'none')
        self.assertEqual(self.match(dict(self.BASE, VendorID=loc)), 'none')   # a number elsewhere is not an address

    def test_raw_bytes_and_nested_values(self):
        self.assertEqual(self.match(dict(self.BASE, BD_ADDR=bytes.fromhex('aabbccddeeff'))), 'BD_ADDR')
        self.assertEqual(self.match(dict(self.BASE, BD_ADDR=bytes.fromhex('ffeeddccbbaa'))), 'BD_ADDR')
        self.assertEqual(self.match(dict(self.BASE, HIDServiceProperties={'DeviceAddress': 'AA:BB:CC:DD:EE:FF'})), 'HIDServiceProperties')
        self.assertEqual(self.match(dict(self.BASE, Pairs=[{'Address': 'AA-BB-CC-DD-EE-FF'}])), 'Pairs')
        self.assertEqual(self.match(dict(self.BASE, Deep={'a': {'b': {'c': 'AA:BB:CC:DD:EE:FF'}}})), 'none')   # two levels at most

    def test_nothing_names_it(self):
        self.assertEqual(self.match(self.BASE), 'none')


@unittest.skipUnless(platform.system() == 'Darwin' and shutil.which('xcrun'), 'needs the macOS SDK')
class ProbeEntitlementTests(unittest.TestCase):
    """build-runtime.py signs the probe with the private TCC grants the unattended modes need (this tool only; the CDHash goes into the
    ESP trust cache; no TCC database or policy change): Bluetooth (CBManager's scan) and Input Monitoring (--hid-watch of a keyboard)."""

    def test_probe_tcc_services(self):
        text = (HERE / 'build-runtime.py').read_text()
        self.assertIn("PROBE_TCC_SERVICES = ['kTCCServiceBluetoothAlways', 'kTCCServiceListenEvent']", text)
        self.assertIn("'com.apple.private.tcc.allow': PROBE_TCC_SERVICES", text)
        # one grant in the whole builder (the probe's): no other binary of the runtime gets one, and no TCC database is written
        self.assertEqual(text.count("'com.apple.private.tcc.allow'"), 1)
        self.assertNotIn('TCC.db', text)


class ProbeBinaryTests(unittest.TestCase):
    """The probe itself, ad hoc signed without entitlements: argument errors and the IOKit-only mode."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='bt-probe-bin ')
        cls.exe = Path(cls.tmp.name) / 'piano-bt-probe'
        sdk = subprocess.run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], check=True, capture_output=True, text=True).stdout.strip()
        subprocess.run(['xcrun', '--sdk', 'macosx', 'clang', '-target', 'arm64e-apple-macos27.0', '-isysroot', sdk, '-O2', '-Wall',
                        '-Wextra', '-Werror', '-Wno-deprecated-declarations', '-fstack-protector-strong', '-fobjc-arc', '-fblocks',
                        '-framework', 'Foundation', '-framework', 'IOBluetooth', '-framework', 'CoreBluetooth', '-framework', 'IOKit',
                        str(HERE / 'probe.m'), '-o', str(cls.exe)], check=True, timeout=300)
        subprocess.run(['codesign', '--force', '--sign', '-', str(cls.exe)], check=True, capture_output=True, timeout=60)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def probe(self, *args, timeout=60):
        return subprocess.run([str(self.exe), *args], capture_output=True, text=True, timeout=timeout)

    def test_argument_errors_exit_before_any_framework_call(self):
        for args in (('--pair',), ('--pair', '0A-1B-2C-3D-4E-5F'), ('--pair', '0A-1B-2C-3D-4E-5F', '4'),
                     ('--pair', 'bad', '30'), ('--unpair', '0A-1B-2C-3D-4E-5'), ('--unpair', '0A-1B-2C-3D-4E-5F', 'x'),
                     ('--paired', 'bad'), ('--paired', '0A-1B-2C-3D-4E-5F', 'x'), ('--hid-connect', '0A-1B-2C-3D-4E-5F', '30', 'seize'),
                     ('--hid-connect', '0A-1B-2C-3D-4E-5F', '121'), ('--hid-watch', '0A-1B-2C-3D-4E-5F', '301'),
                     ('--hid-watch', '0A-1B-2C-3D-4E-5F'), ('--le-pair', 'bad', '30'), ('--le-pair', '0A-1B-2C-3D-4E-5F', '200'),
                     ('--le-read', '0A-1B-2C-3D-4E-5F', '30'), ('--hid-watch', 'entry=0x', '30'),
                     ('--hid-watch', 'entry=0xzz', '30'), ('--hid-watch', 'entry=0x10', '0'),
                     ('--hid-watch', '0A-1B-2C-3D-4E-5F', '30', 'product='), ('--hid-watch', '0A-1B-2C-3D-4E-5F', '30', 'name=x'),
                     ('--hid-watch', 'entry=0x10', '30', 'product=x'), ('--hid-watch', '0A-1B-2C-3D-4E-5F', '30', 'product=' + 'x' * 65),
                     ('--hid-watch', '0A-1B-2C-3D-4E-5F', '30', 'product=x', 'y')):
            r = self.probe(*args)
            self.assertEqual(r.returncode, 2, args)
            self.assertEqual(r.stdout, '', args)
            self.assertIn('usage: piano-bt-probe --status', r.stderr, args)
            self.assertIn('--hid-connect ADDR SECONDS', r.stderr, args)

    def test_hid_watch_runs_on_this_mac(self):
        # IOKit only; 02-00-00-00-00-01 names no device here, so nothing is opened. Exit 4 = no input values.
        r = self.probe('--hid-watch', '02-00-00-00-00-01', '5', timeout=60)
        self.assertEqual(r.returncode, 4, r.stdout + r.stderr)
        lines = r.stdout.splitlines()
        self.assertEqual(lines[0], 'piano-bt-path1 hid-watch: started=1 seconds=5 by=address')
        self.assertTrue(lines[-1].startswith('piano-bt-path1 hid-watch: complete=1 armed=1 devices=0 opened=0 refused=0 '), lines[-1])
        fields = dict(f.split('=', 1) for f in lines[-1].split(': ', 1)[1].split())
        self.assertEqual(fields['text'], '')
        self.assertGreaterEqual(float(fields['idle_start_ms']), 0)  # IOHIDSystem's HIDIdleTime is readable here
        self.assertEqual(fields['fallback'], '0')                    # ad hoc, no Bluetooth grant: never a Product fallback
        self.assertTrue(lines[-1].endswith(' fallback=0 bt_hid_seen=%s' % fields['bt_hid_seen']), lines[-1])
        fb = [l for l in lines if l.startswith('piano-bt-path1 hid-watch: fallback=0 ')]
        self.assertEqual(len(fb), 1, lines)
        self.assertRegex(fb[0], r'name_source=(skipped|unauthorized) ')
        for other in (l for l in lines if 'bt_hid_other=1' in l):   # a Mac with Bluetooth HID devices lists them, no address
            self.assertRegex(other, r' name=\S+ serial_form=\S+ serial_tail=\S+$')

    def test_hid_watch_with_a_product_name(self):
        r = self.probe('--hid-watch', '02-00-00-00-00-01', '5', 'product=No-Such-Device-Here', timeout=60)
        self.assertEqual(r.returncode, 4, r.stdout + r.stderr)
        lines = r.stdout.splitlines()
        self.assertEqual(lines[0], 'piano-bt-path1 hid-watch: started=1 seconds=5 by=address')
        self.assertIn(' fallback=0 bt_hid_seen=', lines[-1])
        fb = [l for l in lines if l.startswith('piano-bt-path1 hid-watch: fallback=0 ')]
        self.assertEqual(len(fb), 1, lines)
        self.assertRegex(fb[0], r'name_source=(skipped|argument) ')

    def test_hid_watch_by_entry(self):
        r = self.probe('--hid-watch', 'entry=0x1', '5', timeout=60)  # no IOHIDDevice has registry entry ID 1
        self.assertEqual(r.returncode, 4, r.stdout + r.stderr)
        lines = r.stdout.splitlines()
        self.assertEqual(lines[0], 'piano-bt-path1 hid-watch: started=1 seconds=5 by=entry')
        self.assertTrue(lines[-1].startswith('piano-bt-path1 hid-watch: complete=1 armed=1 devices=0 opened=0 '), lines[-1])


if __name__ == '__main__':
    unittest.main()
