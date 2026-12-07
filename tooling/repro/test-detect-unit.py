#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host-only tests for tooling/repro/detect-unit.py: profile detection on SAVED getvar/getprop/meminfo files — no device, no
fastboot/adb is ever invoked. The synthetic fixtures use a made-up serial and the committed known-set fingerprints; the saved
facts of the second unit (the uncommitted 2026-11-30 host-checks notes) are used when present on this machine."""
import importlib.util
import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

D = Path(__file__).resolve().parents[2]
SCRIPT = D / 'tooling/repro/detect-unit.py'
SAVED_GETVAR = D / 'the private evidence notes'
PERSIST = D / 'tooling/persist'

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


STOCK_BLOCKS = 257933312                             # the 1 TB class: a stock unit's userdata runs to LastUsable
CLASS_BLOCKS = ((32083968, '128GB'), (64167936, '256GB'), (124552192, '512GB'), (257933312, '1TB'),
                (64000000, '256GB'), (125100000, '512GB'), (250000000, '1TB'), ((1 << 32) - 8, '2TB'))


def stock_map(blocks, block_size=4096):
    """A synthetic `tablet.sh map` for a LUN 0 of BLOCKS 4 KiB blocks."""
    return f'lun0=sda\nlun0_block_size={block_size}\nlun0_bytes={blocks * 4096}\nmounted=0\n'


def stock_gpt_head(blocks, crc_ok=True):
    """A synthetic stock sda-gpt-head.bin (LBAs 0-5) for a LUN 0 of BLOCKS: a protective MBR of zeros, a primary GPT
    header and an empty 64-entry array. Every number is derived from BLOCKS; no GUID (the disk GUID is zero)."""
    import struct, zlib
    head = bytearray(6 * 4096)
    struct.pack_into('<8sIIIIQQQQ', head, 4096, b'EFI PART', 0x10000, 92, 0, 0, 1, blocks - 1, 6, blocks - 6)
    struct.pack_into('<QQII', head, 4096 + 72, 2, 64, 128, zlib.crc32(bytes(64 * 128)) & 0xffffffff)
    crc = zlib.crc32(head[4096:4096 + 92]) & 0xffffffff
    struct.pack_into('<I', head, 4096 + 16, crc if crc_ok else crc ^ 0xffff)
    return bytes(head)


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

    def run_detect(self, *flags, expect=0, blocks=STOCK_BLOCKS):
        """Over saved files only (--no-device: no fastboot/adb is ever invoked). The LUN 0 block count comes from a
        synthetic `tablet.sh map` for BLOCKS; the getvar file's userdata size is the cross-check."""
        out = self.dir / f'profile-{abs(hash((flags, blocks)))}.json'
        map_file = self.dir / f'map-{blocks}.txt'
        map_file.write_text(stock_map(blocks))
        r = subprocess.run([sys.executable, str(SCRIPT), '--no-device', '--map', str(map_file), *flags, '--out', str(out)],
                           capture_output=True, text=True, timeout=120)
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
        # the default policy of layout_pad2 for the 1 TB class: the bootable triple-os table (2026-12-07 storage-SKU design D2)
        self.assertEqual((p['layout_kind'], p['layout_policy'], p['installable'], p['capacity_measured']),
                         ('pad2-triple-os', 'triple-os', True, True))
        self.assertEqual((p['layout_spec']['userdata_gib'], p['layout_spec']['esp_gib'], p['layout_spec']['pool_gib'],
                          p['layout_spec']['linux_rootfs_gib']), (128, 2, 512, 128))
        self.assertEqual(p['layout']['data_store_lba'], 37713919)
        self.assertEqual(p['layout']['esp_first'], 37187584)
        self.assertEqual(tuple(p['layout']['store_bounds']), (37713919, 172197887))
        self.assertEqual([e['name'] for e in p['layout']['entries']],
                         ['userdata', 'esp', 'macos_data', 'linux_rootfs', 'shared_data'])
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

    def test_refusal_wrong_product_getvar_battery(self):
        # 'getvar': ABL's userdata size disagrees with the unit's own block count — the cross-check refuses (T6)
        for what, mutation in (('product', GETVAR.replace('product:piano', 'product:other')),
                               ('getvar', GETVAR.replace('0xF2853FB000', '0x12340000')),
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


class CapacityClasses(unittest.TestCase):
    """One synthetic stock unit per storage class — 128 GB / 256 GB / 512 GB / 1 TB, the off-nominal counts of other UFS
    parts, the driver's ceiling — detected from saved files only (no fastboot/adb is ever invoked): the block count comes
    from the unit (a saved `tablet.sh map` or the stock GPT head), ABL's userdata size is a cross-check, and the profile
    carries the default policy of layout_pad2 (2026-12-07 storage-SKU design D1/D2; T6)."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.dir = Path(cls.tmp.name)
        (cls.dir / 'getprop.txt').write_text(GETPROP)
        (cls.dir / 'meminfo.txt').write_text(MEMINFO)

    def detect(self, blocks, getvar_blocks=None, meminfo=None, *extra, source='map'):
        """detect-unit.py for a stock unit of BLOCKS; GETVAR_BLOCKS is what ABL reports for userdata (default: the stock
        size of the same disk). Returns (completed process, profile or None)."""
        tag = f'{blocks}-{getvar_blocks}-{getattr(meminfo, "name", meminfo)}-{source}-{abs(hash(extra))}'
        getvar = self.dir / f'getvar-{tag}.txt'
        getvar.write_text(GETVAR.replace('0xF2853FB000', hex(((getvar_blocks or blocks) - 3632133) * 4096)))
        argv = [sys.executable, str(SCRIPT), '--no-device', '--getvar', str(getvar), '--getprop', str(self.dir / 'getprop.txt'),
                '--meminfo', str(meminfo or self.dir / 'meminfo.txt'), '--out', str(self.dir / f'profile-{tag}.json')]
        if source == 'map':
            map_file = self.dir / f'map-{blocks}.txt'
            map_file.write_text(stock_map(blocks))
            argv += ['--map', str(map_file)]
        elif source == 'gpt-head':
            head = self.dir / f'head-{blocks}.bin'
            head.write_bytes(stock_gpt_head(blocks))
            argv += ['--gpt-head', str(head)]
        argv += list(extra)
        r = subprocess.run(argv, capture_output=True, text=True, timeout=120)
        out = self.dir / f'profile-{tag}.json'
        return r, (json.loads(out.read_text()) if out.exists() else None)

    def refused(self, profile, what):
        return any(c['what'] == what and not c['ok'] for c in profile['checks'])

    def test_every_class_builds_the_default_table(self):
        for blocks, label in CLASS_BLOCKS:
            with self.subTest(blocks=blocks):
                r, p = self.detect(blocks)
                self.assertEqual((r.returncode, p['verdict']), (0, 'OK'), r.stdout)
                self.assertEqual((p['capacity'], p['lun0_blocks']), (label, blocks))
                self.assertEqual(p['capacity_measured'], blocks in du.layout().MEASURED)
                self.assertEqual(any('not a measured count' in n for n in p['notes']), blocks not in du.layout().MEASURED)
                self.assertEqual((p['layout_kind'], p['installable']), ('pad2-triple-os', True))
                # the stored table is exactly what the profile's own spec builds
                self.assertEqual({k: v for k, v in p['layout'].items()},
                                 json.loads(json.dumps(du.layout().triple_os(p['layout_spec']))))
                names = [e['name'] for e in p['layout']['entries']]
                self.assertTrue(set(names) <= set(du.layout().DRIVER_NAMES), names)   # T3: the driver can boot it
                self.assertEqual(names[:2], ['userdata', 'esp'])
                self.assertEqual(p['layout']['esp_blocks'], 524288)                    # 2 GiB on every class

    def test_128gb_is_android_and_macos_only(self):
        r, p = self.detect(32083968)
        self.assertEqual((r.returncode, p['layout_policy']), (0, 'full-disk-macos'))
        self.assertEqual([e['name'] for e in p['layout']['entries']], ['userdata', 'esp', 'macos_data'])
        spec = p['layout_spec']
        self.assertGreaterEqual(spec['pool_gib'], du.layout().SEED_GIB_MIN)   # the macOS minimum: a 16 GiB Data pool
        self.assertEqual((spec['userdata_gib'], spec['esp_gib']), (16, 2))
        self.assertEqual(p['layout']['esp_first'], 7827456)
        self.assertEqual(p['layout']['data_store_lba'], 10323327)
        for blocks, label in ((257933312, '1TB'), (124552192, '512GB'), (64167936, '256GB')):   # the other classes: triple-os
            self.assertEqual(self.detect(blocks)[1]['layout_policy'], 'triple-os', label)

    def test_the_two_reference_class_tables(self):
        # the 512 GB reference unit's class: ESP -H 20410368, data-store-lba 20937727 (REA-sku-storage-size §5, computed)
        _, p = self.detect(124552192)
        self.assertEqual([(e['name'], e['first'], e['last']) for e in p['layout']['entries']],
                         [('userdata', 3632128, 20409343), ('esp', 20410368, 20934655), ('macos_data', 20934656, 54755327),
                          ('linux_rootfs', 54755328, 88309759), ('shared_data', 88309760, 124026879)])
        self.assertEqual((p['layout']['data_store_lba'], p['layout']['seed_gib']), (20937727, 128))
        # the 1 TB reference unit's class: userdata and esp exactly where the installed unit has them
        _, p = self.detect(257933312)
        self.assertEqual([(e['name'], e['first'], e['last']) for e in p['layout']['entries'][:2]],
                         [('userdata', 3632128, 37186559), ('esp', 37187584, 37711871)])

    def test_getvar_disagreement_refuses(self):
        r, p = self.detect(257933312, getvar_blocks=124552192)     # the unit says 1 TB, ABL says 512 GB
        self.assertEqual(r.returncode, 2)
        self.assertEqual(p['verdict'], 'REFUSED')
        self.assertTrue(self.refused(p, 'getvar userdata size agrees with the LUN 0 block count'))

    def test_outside_every_class_refuses(self):
        for blocks in (22097085, 1 << 32):                        # below the 128 GB band; at the driver's ceiling
            r, p = self.detect(blocks)
            self.assertEqual((r.returncode, p['verdict'], p['capacity']), (2, 'REFUSED', None), blocks)
            self.assertTrue(self.refused(p, 'LUN 0 blocks are in a capacity class'), blocks)

    def test_no_block_count_source_refuses(self):
        # getvar alone is never the source: without a map / GPT head / device read the run refuses
        getvar = self.dir / 'getvar-1tb.txt'
        getvar.write_text(GETVAR)
        r = subprocess.run([sys.executable, str(SCRIPT), '--no-device', '--getvar', str(getvar), '--getprop',
                            str(self.dir / 'getprop.txt'), '--meminfo', str(self.dir / 'meminfo.txt'),
                            '--out', str(self.dir / 'profile-nosource.json')], capture_output=True, text=True, timeout=120)
        p = json.loads((self.dir / 'profile-nosource.json').read_text())
        self.assertEqual((r.returncode, p['verdict']), (2, 'REFUSED'))
        self.assertTrue(self.refused(p, 'LUN 0 block count read from the unit'))
        self.assertIsNone(p['layout'])

    def test_stock_gpt_head_is_a_source(self):
        r, p = self.detect(124552192, source='gpt-head')
        self.assertEqual((r.returncode, p['capacity'], p['lun0_source'][:16]), (0, '512GB', 'stock GPT header'))
        head = self.dir / 'head-bad.bin'
        head.write_bytes(stock_gpt_head(124552192, crc_ok=False))
        r = subprocess.run([sys.executable, str(SCRIPT), '--no-device', '--gpt-head', str(head), '--getprop',
                            str(self.dir / 'getprop.txt'), '--meminfo', str(self.dir / 'meminfo.txt'),
                            '--out', str(self.dir / 'profile-badhead.json')], capture_output=True, text=True, timeout=120)
        p = json.loads((self.dir / 'profile-badhead.json').read_text())
        self.assertEqual((r.returncode, p['verdict']), (2, 'REFUSED'))
        self.assertTrue(any('CRC is wrong' in c['detail'] for c in p['checks'] if not c['ok']))

    def test_map_block_size_must_be_4096(self):
        getvar = self.dir / 'getvar-512.txt'
        getvar.write_text(GETVAR.replace('0xF2853FB000', hex((124552192 - 3632133) * 4096)))
        map_file = self.dir / 'map-512b.txt'
        map_file.write_text(stock_map(124552192, block_size=512))   # the same disk seen through 512-byte blocks
        r = subprocess.run([sys.executable, str(SCRIPT), '--no-device', '--map', str(map_file), '--getvar', str(getvar),
                            '--getprop', str(self.dir / 'getprop.txt'), '--meminfo', str(self.dir / 'meminfo.txt'),
                            '--out', str(self.dir / 'profile-512b.json')], capture_output=True, text=True, timeout=120)
        p = json.loads((self.dir / 'profile-512b.json').read_text())
        self.assertEqual(r.returncode, 2)
        self.assertTrue(self.refused(p, 'LUN 0 logical block size 4096'))

    def test_size_rule_policy_is_not_installable(self):
        r, p = self.detect(257933312, None, None, '--policy', 'size-rule')
        self.assertEqual(r.returncode, 2)
        self.assertEqual((p['layout_kind'], p['installable']), ('pad2-size-rule', False))
        self.assertTrue(self.refused(p, 'the layout is installable'))

    def test_ram_classes_are_recorded(self):
        for gib, kib in ((8, 8000000), (12, 11500000), (16, 15500000), (24, 23852148)):
            meminfo = self.dir / f'meminfo-{gib}.txt'
            meminfo.write_text(f'MemTotal:       {kib} kB\nMemAvailable:   {kib // 2} kB\n')
            r, p = self.detect(64167936, meminfo=meminfo)
            self.assertEqual((r.returncode, p['ram_class']), (0, gib), f'{gib} GiB class')


class SavedFiles(unittest.TestCase):
    """detect-unit.py over saved files only (no fastboot/adb is ever invoked): the fixtures' getprop and meminfo, a
    synthetic `tablet.sh map` for the block count, a saved getvar."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.dir = Path(cls.tmp.name)
        (cls.dir / 'getprop.txt').write_text(GETPROP)
        (cls.dir / 'meminfo.txt').write_text(MEMINFO)
        (cls.dir / 'locked.txt').write_text(GETVAR.replace('unlocked:yes', 'unlocked:no'))

    def stock_getvar(self, blocks):
        """A saved getvar of a stock unit of BLOCKS: ABL's userdata size agrees with the disk (the cross-check passes)."""
        path = self.dir / f'getvar-{blocks}.txt'
        path.write_text(GETVAR.replace('0xF2853FB000', hex((blocks - 3632133) * 4096)))
        return path

    def detect(self, blocks, getvar, out):
        """detect-unit.py for a LUN 0 of BLOCKS with the saved getvar GETVAR; the profile goes to OUT."""
        map_file = self.dir / f'map-{blocks}.txt'
        map_file.write_text(stock_map(blocks))
        return subprocess.run([sys.executable, str(SCRIPT), '--no-device', '--map', str(map_file), '--getvar', str(getvar),
                               '--getprop', str(self.dir / 'getprop.txt'), '--meminfo', str(self.dir / 'meminfo.txt'),
                               '--out', str(out)], capture_output=True, text=True, timeout=120)

    def session(self, *extra, env=None):
        """maint-session.py's dry run of step map with EXTRA arguments (nothing is sent)."""
        return subprocess.run([sys.executable, str(PERSIST / 'maint-session.py'), '--dry-run', '--session',
                               str(self.dir / 'session'), *extra, 'map'], capture_output=True, text=True, timeout=120,
                               env=dict(os.environ, PIANO_PERSIST_OUT=str(self.dir / 'persist'), **(env or {})))


class RefusedDetection(SavedFiles):
    """A REFUSED profile (detect-unit.py keeps the computed layout so a partial read is never lost) is consumed by nothing:
    unit_profile.profile_of refuses the verdict before it looks at the layout, so every consumer does."""

    def refused_profile(self, blocks=32083968):
        out = self.dir / f'refused-{blocks}.json'
        r = self.detect(blocks, self.dir / 'locked.txt', out)
        self.assertEqual(r.returncode, 2, r.stdout)
        profile = json.loads(out.read_text())
        self.assertEqual(profile['verdict'], 'REFUSED')
        self.assertIsNotNone(profile['layout'])                         # the detector keeps what it computed
        return out, profile

    def test_profile_of_refuses_the_verdict_before_the_layout(self):
        sys.path.insert(0, str(PERSIST))
        import unit_profile
        out, profile = self.refused_profile()
        with self.assertRaises(ValueError) as cm:
            unit_profile.profile_of(out)
        self.assertIn('REFUSED detection', str(cm.exception))
        self.assertIn('bootloader unlocked: no', str(cm.exception))      # the check that refused, by name
        # by serial (maint-session's out/profiles/<serial>.json): refused the same, never silently pad1; --legacy-pad1
        # takes the fixed layout as for any unusable profile and says why
        (self.dir / f'{profile["serial"]}.json').write_text(out.read_text())
        saved = unit_profile.PROFILES_DIR
        try:
            unit_profile.PROFILES_DIR = self.dir
            with self.assertRaises(ValueError) as cm:
                unit_profile.resolve(None, profile['serial'])
            self.assertIn('REFUSED detection', str(cm.exception))
            layout, source = unit_profile.resolve(None, profile['serial'], legacy_pad1=True)
            self.assertEqual(layout.kind, 'pad1')
            self.assertIn('REFUSED detection', source)
        finally:
            unit_profile.PROFILES_DIR = saved
        # the same profile with its verdict OK loads: it is the verdict that is refused, not the table
        ok = self.dir / 'ok-128.json'
        ok.write_text(json.dumps({**profile, 'verdict': 'OK'}))
        layout = unit_profile.profile_of(ok)
        self.assertEqual((layout.kind, layout.serial, layout.table['policy']), ('pad2', profile['serial'], 'full-disk-macos'))

    def test_the_install_tools_refuse_it_too(self):
        """The consumers: write-plan-pad2.py, build-gpt-pad2.py and maint-session.py all refuse the verdict, and write
        nothing; the same profile with the verdict OK reaches the layout (maint-session's dry run maps the unit)."""
        out, _ = self.refused_profile()
        ok = self.dir / 'ok-128.json'
        ok.write_text(json.dumps({**json.loads(out.read_text()), 'verdict': 'OK'}))
        plan = self.dir / 'plan'
        r = subprocess.run([sys.executable, str(PERSIST / 'write-plan-pad2.py'), '--profile', str(out), '--out', str(plan)],
                           capture_output=True, text=True, timeout=120)
        self.assertEqual((r.returncode, 'REFUSED detection' in r.stderr, plan.exists()), (1, True, False), r.stderr)
        gpt = self.dir / 'gpt'
        r = subprocess.run([sys.executable, str(PERSIST / 'build-gpt-pad2.py'), '--backup-dir', str(self.dir / 'no-bins'),
                            '--profile', str(out), '--out', str(gpt)], capture_output=True, text=True, timeout=120)
        self.assertEqual((r.returncode, 'REFUSED detection' in r.stderr, gpt.exists()), (1, True, False), r.stderr)
        session = [sys.executable, str(PERSIST / 'maint-session.py'), '--dry-run', '--session', str(self.dir / 'session'), 'map']
        r = self.session('--profile', str(out))
        self.assertEqual(r.returncode, 1)
        self.assertIn('REFUSED: ' + out.name + ': a REFUSED detection', r.stderr + r.stdout)
        r = self.session('--profile', str(ok))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('done (dry run: nothing was sent)', r.stdout)


class FullDiskMacrosPlan(SavedFiles):
    """The 128 GB class is Android + macOS only (the full-disk-macos policy: userdata, esp, macos_data — no shared_data, no
    linux_rootfs). Its detected profile is installable, so write-plan-pad2.py derives its write plan (review P1-4: the plan
    stopped on the partitions that policy does not have): only the kinds whose partition the table holds are emitted, and
    a maint-session dry run maps the detected unit. The triple-os policy keeps its shared and rootfs kinds and their guards."""

    BLOCKS = 32083968

    def plan(self, profile, out, *extra, code=0):
        """write-plan-pad2.py for PROFILE into OUT: (completed process, the plan JSON or None)."""
        r = subprocess.run([sys.executable, str(PERSIST / 'write-plan-pad2.py'), '--profile', str(profile), '--out', str(out),
                            *extra], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, code, r.stdout + r.stderr)
        return r, json.loads((Path(out) / 'pad2-write-plan.json').read_text()) if code == 0 else None

    def detected(self, blocks):
        """A stock unit of BLOCKS detected over saved files: (its profile path, the profile)."""
        out = self.dir / f'profile-{blocks}.json'
        r = self.detect(blocks, self.stock_getvar(blocks), out)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return out, json.loads(out.read_text())

    def test_the_128gb_class_detect_plan_and_dry_session(self):
        out, profile = self.detected(self.BLOCKS)
        self.assertEqual((profile['verdict'], profile['layout_policy'], profile['installable'], profile['serial']),
                         ('OK', 'full-disk-macos', True, '0123abcd'))
        entries = {e['name']: e for e in profile['layout']['entries']}
        self.assertEqual(sorted(entries), ['esp', 'macos_data', 'userdata'])
        stock = self.dir / 'stock'
        stock.mkdir()
        (stock / 'sda-gpt-head.bin').write_bytes(b'fixture head')
        (stock / 'sda-gpt-tail.bin').write_bytes(b'fixture tail')
        r, plan = self.plan(out, self.dir / 'plan-128', '--backup-dir', str(stock))
        self.assertEqual(sorted(plan['writes']), ['boot_a', 'esp', 'gpt', 'store'])   # neither shared nor rootfs: not in the policy
        self.assertEqual(plan['layout'], profile['layout'])
        for kind, partition in (('esp', 'esp'), ('store', 'macos_data')):
            write = plan['writes'][kind][0]
            inside = [name for name, e in entries.items() if e['first'] <= write['first_lba']
                      and write['first_lba'] + write['blocks'] - 1 <= e['last']]
            self.assertEqual(inside, [partition], kind)                 # every write inside its own partition (guard_write)
        self.assertEqual(plan['writes']['esp'][0]['first_lba'], entries['esp']['first'])
        self.assertEqual(plan['writes']['store'][0]['first_lba'], profile['layout']['data_store_lba'])
        self.assertEqual((plan['writes']['gpt'][0]['status'], plan['writes']['store'][0]['status']), ('READY', 'MISSING'))
        self.assertEqual([note.split(':')[0] for note in plan['notes']], ['store'])
        text = (self.dir / 'plan-128' / 'pad2-write-plan.txt').read_text()
        self.assertNotIn('shared', text)
        self.assertNotIn('rootfs', text)
        r = subprocess.run([sys.executable, str(PERSIST / 'write-plan-pad2.py'), '--profile', str(out), '--check',
                            str(self.dir / 'plan-128' / 'pad2-write-plan.json')], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('the plan matches the profile (boot_a, esp, gpt, store)', r.stdout)
        # the options of the kinds this policy does not have name a partition that is not there: refused, nothing written
        image = self.dir / 'image.img'
        image.write_bytes(b'x')
        for option, name in (('--shared-image', 'shared_data'), ('--rootfs-image', 'linux_rootfs')):
            r, _ = self.plan(out, self.dir / f'refused-{name}', option, str(image), code=1)
            self.assertIn(f'{out.name}: its full-disk-macos table has no {name} partition, so {option} has nothing to write',
                          r.stderr)
            self.assertFalse((self.dir / f'refused-{name}').exists())
        # a maint-session dry run takes the detected unit's layout; so does unit_profile by the serial
        r = self.session('--profile', str(out), '--serial', profile['serial'])
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn(f'layout pad2 (--profile {out})', r.stdout)
        self.assertIn(f'serial {profile["serial"]}', r.stdout)
        self.assertIn('done (dry run: nothing was sent)', r.stdout)
        sys.path.insert(0, str(PERSIST))
        import unit_profile
        saved = unit_profile.PROFILES_DIR
        try:
            unit_profile.PROFILES_DIR = out.parent
            out.rename(out.with_name(f'{profile["serial"]}.json'))      # detect-unit's default output place
            layout, _ = unit_profile.resolve(None, profile['serial'])
        finally:
            unit_profile.PROFILES_DIR = saved
        self.assertEqual((layout.lun0_blocks, layout.esp_first, layout.esp_blocks, layout.data_store_lba, layout.installable),
                         (self.BLOCKS, 7827456, 524288, 10323327, (True, [])))

    def test_the_triple_os_policy_keeps_its_two_kinds_and_their_guards(self):
        out, profile = self.detected(257933312)
        self.assertEqual(profile['layout_policy'], 'triple-os')
        _, plan = self.plan(out, self.dir / 'plan-1tb')
        self.assertEqual(sorted(plan['writes']), ['boot_a', 'esp', 'gpt', 'rootfs', 'shared', 'store'])
        self.assertEqual((plan['writes']['shared'][0]['status'], plan['writes']['rootfs'][0]['status']), ('MISSING', 'EMPTY'))
        image = self.dir / 'image.img'
        image.write_bytes(b'x')
        r, _ = self.plan(out, self.dir / 'refused-size', '--shared-image', str(image), code=1)   # the guard stays
        self.assertIn('bytes, the partition is', r.stderr)
        shared = next(e for e in profile['layout']['entries'] if e['name'] == 'shared_data')
        whole = self.dir / 'shared-unformatted.img'                    # the partition's size, no HFSX volume header
        with open(whole, 'wb') as f:
            f.truncate(shared['blocks'] * 4096)
        r, _ = self.plan(out, self.dir / 'refused-hx', '--shared-image', str(whole), code=1)
        self.assertIn('no HX signature at 1024', r.stderr)
        # the A/B size rule (names the installed driver refuses) is not installable: no plan is derived from it
        ruled = self.dir / 'ruled.json'
        r = subprocess.run([sys.executable, str(PERSIST / 'layout_pad2.py'), '--blocks', '257933312', '--policy', 'size-rule',
                            '--json', str(ruled)], capture_output=True, text=True, timeout=120)
        self.assertEqual(r.returncode, 0, r.stderr)
        table = json.loads(ruled.read_text())['layout']
        rule_profile = self.dir / 'size-rule.json'
        rule_profile.write_text(json.dumps({'layout_kind': 'pad2-size-rule', 'serial': '', 'layout': table}))
        r, _ = self.plan(rule_profile, self.dir / 'refused-rule', code=1)
        self.assertIn('refused for install — its table names linux_area, macos_root_a, macos_root_b, macos_store', r.stderr)
        self.assertFalse((self.dir / 'refused-rule').exists())


if __name__ == '__main__':
    unittest.main(verbosity=2)
