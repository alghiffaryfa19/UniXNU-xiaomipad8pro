#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only tests for tooling/repro/detect-unit.py: profile detection on SAVED getvar/getprop/meminfo files — no device, no
fastboot/adb is ever invoked. The synthetic fixtures use a made-up serial and the committed known-set fingerprints; the saved
facts of the second unit (the uncommitted 2026-11-30 host-checks notes) are used when present on this machine."""
import importlib.util
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

D = Path(__file__).resolve().parents[2]
SCRIPT = D / 'tooling/repro/detect-unit.py'
SAVED_GETVAR = D / 'the private evidence notes'

spec = importlib.util.spec_from_file_location('detect_unit', SCRIPT)
du = importlib.util.module_from_spec(spec)
spec.loader.exec_module(du)

# Synthetic stand-ins for `fastboot getvar all`, `adb shell getprop` and `adb shell cat /proc/meminfo`.
GETVAR = """(bootloader) crc:1
(bootloader) unlocked:yes
(bootloader) battery-soc-ok:yes
(bootloader) battery-voltage:3924
(bootloader) erase-block-size: 0x1000
(bootloader) logical-block-size: 0x1000
(bootloader) partition-size:userdata: 0xF2853FB000
(bootloader) partition-size:super: 0x340000000
(bootloader) current-slot:a
(bootloader) slot-unbootable:a:no
(bootloader) slot-unbootable:b:yes
(bootloader) serialno:0123abcd
(bootloader) product:piano
(bootloader) is-userspace:no
"""
OS4_FP = du.KNOWN_SETS['os4.0.5']['fingerprint']
GETPROP = f"""[ro.build.display.id]: [CP2A.260605.016]
[ro.build.fingerprint]: [{OS4_FP}:user/release-keys]
[ro.build.version.incremental]: [OS4.0.5.0.XPYCNXM]
[ro.build.version.release]: [17]
[ro.product.model]: [25091RP04C]
[ro.product.device]: [piano]
[ro.crypto.state]: [encrypted]
[ro.crypto.type]: [file]
"""
MEMINFO = 'MemTotal:       23852148 kB\nMemAvailable:   18000000 kB\n'


class DetectUnit(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.tmp.name)
        cls.getvar, cls.getprop = cls.dir / 'getvar.txt', cls.dir / 'getprop.txt'
        cls.getvar.write_text(GETVAR)
        cls.getprop.write_text(GETPROP)
        cls.meminfo = cls.dir / 'meminfo.txt'
        cls.meminfo.write_text(MEMINFO)

    def run_detect(self, *flags, expect=0):
        out = self.dir / f'profile-{abs(hash(flags))}.json'
        r = subprocess.run([sys.executable, str(SCRIPT), *flags, '--out', str(out)], capture_output=True, text=True,
                           timeout=120)
        self.assertEqual(r.returncode, expect, r.stdout + r.stderr)
        return json.loads(out.read_text()) if out.exists() else r.stdout

    def test_profile_from_saved_files(self):
        p = self.run_detect('--getvar', str(self.getvar), '--getprop', str(self.getprop), '--meminfo', str(self.meminfo))
        self.assertEqual(p['verdict'], 'OK')
        self.assertEqual(p['source'], 'files')
        self.assertEqual(p['serial'], '0123abcd')
        self.assertEqual((p['capacity'], p['lun0_blocks'], p['ram_class'], p['known_set']), ('1TB', 257933312, 24, 'os4.0.5'))
        self.assertEqual(p['set_selector'], 'os4.0.5')
        self.assertEqual((p['unlocked'], p['current_slot'], p['crypto_state'], p['crypto_type']), ('yes', 'a', 'encrypted', 'file'))
        self.assertEqual(p['layout']['data_store_lba'], 54491135)
        self.assertEqual(p['layout']['esp_first'], 37187584)
        self.assertEqual(tuple(p['layout']['store_bounds']), (54491135, 188975103))
        self.assertEqual(p['userdata_bytes'], 0xF2853FB000)
        self.assertEqual(p['super_bytes'], 0x340000000)

    def test_lun0_blocks_come_from_userdata_size(self):
        # LUN 0 blocks = userdata blocks + 3632133 (stock first 3632128, last = blocks - 6): LAYOUT.md "Size rule".
        self.assertEqual(0xF2853FB000 // 4096 + 3632133, 257933312)

    def test_ram_classes(self):
        self.assertEqual(du.ram_class_of(23852148), 24)
        self.assertEqual(du.ram_class_of(23852148 * 2 // 3), 16)
        self.assertIsNone(du.ram_class_of(1000))
        self.assertIsNone(du.ram_class_of(None))

    def test_fingerprint_base_strips_tags(self):
        self.assertEqual(du.fingerprint_base(f'{OS4_FP}:user/release-keys'), OS4_FP)
        self.assertEqual(du.fingerprint_base(OS4_FP), OS4_FP)

    def test_parsers(self):
        self.assertEqual(du.parse_getvar(GETVAR)['partition-size:userdata'], '0xF2853FB000')
        self.assertEqual(du.parse_getprop(GETPROP)['ro.build.fingerprint'], f'{OS4_FP}:user/release-keys')
        self.assertEqual(du.parse_meminfo(MEMINFO), 23852148)

    def test_refusal_locked(self):
        bad = self.dir / 'locked.txt'
        bad.write_text(GETVAR.replace('unlocked:yes', 'unlocked:no'))
        p = self.run_detect('--getvar', str(bad), '--getprop', str(self.getprop), '--meminfo', str(self.meminfo), expect=2)
        self.assertEqual(p['verdict'], 'REFUSED')
        self.assertTrue(any(c['what'] == 'bootloader unlocked' and not c['ok'] for c in p['checks']))

    def test_refusal_unknown_fingerprint(self):
        bad = self.dir / 'fp.txt'
        bad.write_text(GETPROP.replace(OS4_FP, 'Xiaomi/piano/piano:99/UNKNOWN.000000.000/OS9.9.9.9.XPYCNXM'))
        p = self.run_detect('--getvar', str(self.getvar), '--getprop', str(bad), '--meminfo', str(self.meminfo), expect=2)
        self.assertEqual(p['verdict'], 'REFUSED')
        self.assertIsNone(p['known_set'])

    def test_refusal_wrong_product_capacity_battery(self):
        for what, mutation in (('product', GETVAR.replace('product:piano', 'product:other')),
                               ('capacity', GETVAR.replace('0xF2853FB000', '0x12340000')),
                               ('battery', GETVAR.replace('battery-soc-ok:yes', 'battery-soc-ok:no')),
                               ('slot', GETVAR.replace('slot-unbootable:a:no', 'slot-unbootable:a:yes'))):
            bad = self.dir / f'{what}.txt'
            bad.write_text(mutation)
            p = self.run_detect('--getvar', str(bad), '--getprop', str(self.getprop), '--meminfo', str(self.meminfo), expect=2)
            self.assertEqual(p['verdict'], 'REFUSED', what)

    def test_refusal_missing_meminfo(self):
        p = self.run_detect('--no-device', '--getvar', str(self.getvar), '--getprop', str(self.getprop), expect=2)
        self.assertEqual(p['verdict'], 'REFUSED')
        self.assertTrue(any('RAM class' in c['what'] and not c['ok'] for c in p['checks']))

    @unittest.skipUnless(SAVED_GETVAR.exists(), 'the saved facts are not on this machine')
    def test_the_second_units_saved_facts(self):
        nas = sorted(Path(__import__('os').environ.get('PIANO_BACKUP_ROOT', '/nonexistent')).glob('pad2-*/backup-*/getprop.txt'))
        if not nas:
            self.skipTest('the NAS backup is not mounted')
        p = self.run_detect('--getvar', str(SAVED_GETVAR), '--getprop', str(nas[-1]), '--meminfo', str(self.meminfo))
        self.assertEqual(p['verdict'], 'OK')
        self.assertEqual(p['capacity'], '1TB')
        getvar_serial = du.parse_getvar(SAVED_GETVAR.read_text())['serialno']
        self.assertEqual(p['serial'], getvar_serial)     # the serial is read, never committed


if __name__ == '__main__':
    unittest.main(verbosity=2)
