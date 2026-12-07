#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host fixtures for pool-only boot and a relocated ESP."""
import contextlib
import importlib.util
import io
import json
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location(
    'pool_fixture', Path(__file__).resolve().parents[1] / 'persist/test-pool-session.py')
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
common, tk = fixtures.common, fixtures.tk
ESP = 90_139_648
BOUNDS = (90_401_792, 124_552_186)
BINDING = 90_734_586
ARGS = ['native-ufs-root=1', 'native-ufs-pool-only=1', 'native-ufs-shared-part=shared_data',
        'data-store-part=macos_data', f'data-store-lba={BINDING}', 'data-persist=2']
MARKERS = [b'macos_data', b'native-ufs-pool-only', b'native-ufs-shared-part', b'NativeRamBlock: pool-only refused:']


class PoolGeometry(unittest.TestCase):
    def test_store_geometry_and_legacy_pool_override(self):
        seed = common.seed_info(tk.make_seed(128 << 30))
        store = common.pool_store(ARGS, seed, bounds=BOUNDS, esp_first=ESP)
        self.assertIsNone(common.root_part_of(ARGS))
        self.assertFalse(common.entry_uses_rootfs({'type': 'xnu', 'args': ' '.join(ARGS)}))
        self.assertEqual((store['first_lba'], store['last_lba']), (BINDING, 124_290_042))
        self.assertEqual(store, common.pool_store(ARGS, seed, esp_first=ESP))
        legacy = common.seed_info(tk.make_seed(200 << 30))
        args = [word for word in ARGS if not word.startswith(('data-store-part=', 'data-store-lba='))]
        args += ['data-store-part=linux_data', 'data-store-lba=71859642']
        self.assertEqual(common.pool_store(args, legacy)['first_lba'], 71_859_642)
        shifted = [f'data-store-lba={BINDING - 4096}' if word.startswith('data-store-lba=') else word for word in ARGS]
        self.assertEqual(common.pool_store(shifted, seed, bounds=(BOUNDS[0], BOUNDS[1] - 4096),
                                           esp_first=ESP)['partition_last_lba'], BOUNDS[1] - 4096)

    def test_refuses_ambiguous_or_unsafe_pool(self):
        seed = common.seed_info(tk.make_seed(128 << 30))
        for old, new in (
            ('native-ufs-root=1', ''), ('data-persist=2', 'data-persist=1'), ('data-store-part=macos_data', ''),
            ('data-store-part=macos_data', 'data-store-part=linux_rootfs'),
            ('data-store-part=macos_data', 'data-store-part=userdata'),
            ('data-store-part=macos_data', 'data-store-part=shared_data'),
            (f'data-store-lba={BINDING}', 'data-store-lba=0'),
            (f'data-store-lba={BINDING}', f'data-store-lba={BINDING + 1}'),
            ('native-ufs-shared-part=shared_data', 'native-ufs-shared-part=esp'),
            ('', 'native-ufs-root-part=macos_root'), ('', 'native-ufs-probe=10'), ('', 'data-store-flatten=1'),
            ('', 'data-store-replace=1'), ('', 'sheng-data-reset=1'), ('', 'data-store-part=linux_data'),
        ):
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                common.pool_store([word for word in ARGS if word != old] + ([new] if new else []),
                                  seed, bounds=BOUNDS, esp_first=ESP)
        for bounds in ((BOUNDS[0] - 1, BOUNDS[1]), (BINDING - 1023, BOUNDS[1]), (BOUNDS[0], BOUNDS[1] - 1)):
            with self.subTest(bounds=bounds), self.assertRaises(ValueError):
                common.pool_store(ARGS, seed, bounds=bounds, esp_first=ESP)


@unittest.skipUnless(shutil.which('mformat') and shutil.which('mcopy'), 'mtools required')
class PoolEsp(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='piano-pool-only-esp-')
        cls.addClassCleanup(tmp.cleanup)
        cls.out = Path(tmp.name)
        _, inputs, _ = tk.make_dual(cls.out, 'fixture', tk.line_273(long=False))
        inputs['adt273'] = fixtures.pool_adt()
        inputs['kc273'] = tk.make_kc(MARKERS + [b'data-store-replace'], [tk.pin('PianoAudio/fs19xx.fsm', inputs['fsm'])])
        tk.make_dual(cls.out, 'fixture', tk.line_273(long=False), inputs)
        seed = cls.out / 'seed.img'
        seed.write_bytes(tk.make_seed(128 << 30))
        code, log = tk.build(cls.out, 'fixture', '--name', 'phase', '--root-part', 'macos_root', '--seed', str(seed))
        if code:
            raise AssertionError(log)
        cls.ubuntu = cls.out / 'ubuntu'
        cls.ubuntu.mkdir()
        kernel = bytearray(128)
        kernel[:2] = b'MZ'
        struct.pack_into('<I', kernel, 0x3c, 64)
        kernel[64:70] = b'PE\0\0\x64\xaa'
        (cls.ubuntu / 'Image').write_bytes(kernel)
        (cls.ubuntu / 'initrd.img').write_bytes(b'fixture')
        (cls.ubuntu / 'piano.dtb').write_bytes(struct.pack('>10I', 0xD00DFEED, 40, *([0] * 8)))

    def read(self, name):
        record = json.loads((self.out / f'{name}.json').read_text())
        image = self.out / record['image']
        fat = common.fat32_read(image, expected_sha=record['sha256'])
        self.assertEqual(fat['problems'], [])
        self.assertEqual(common.check_esp_payloads(fat['files'], record), tk.WINDOW13)
        self.assertEqual(record['partition'], common.esp_partition(ESP))
        with image.open('rb') as disk:
            for lba in (0, 6):
                disk.seek(common.LBA * lba + 28)
                self.assertEqual(struct.unpack('<I', disk.read(4))[0], ESP)
        self.assertIsNone(record['root_partition'])
        self.assertEqual(record['store']['first_lba'], BINDING)
        self.assertEqual((record['store']['partition_first_lba'], record['store']['partition_last_lba']), BOUNDS)
        self.assertEqual(record['seed']['logical_bytes'], 128 << 30)
        self.assertTrue(record['store']['resume_only'])
        command = record['cmdlines'][record['default']].split()
        self.assertTrue(set(ARGS) <= set(command))
        self.assertFalse(any(a.startswith('native-ufs-root-part=') for a in command))
        self.assertNotIn('native-ufs-shared-part', record['cmdlines']['fastboot'])
        return record, fat['files']

    def options(self):
        return ['--drop-arg', 'native-ufs-root-part', '--arg', 'native-ufs-pool-only=1',
                '--arg', 'native-ufs-shared-part=shared_data', '--esp-hiddsec', str(ESP),
                '--store-bounds', *map(str, BOUNDS), '--ubuntu-dir', str(self.ubuntu)]

    def test_k273_builder_and_inherited_relocation(self):
        code, log = tk.build(self.out, 'phase', '--name', 'k273-pool', *self.options())
        self.assertEqual(code, 0, log)
        record, files = self.read('k273-pool')
        self.assertIn(record['ubuntu']['files']['dtb'], files)
        kc = 'EFI/UniXNU/Payloads/k273/kernel.macho'
        stale = {**files, kc: files[kc].replace(MARKERS[-1], b'_' * len(MARKERS[-1]))}
        with self.assertRaisesRegex(ValueError, 'NativeRamBlock resume-only support'):
            common.check_esp_payloads(stale, record)
        code, log = tk.build(self.out, 'k273-pool', '--name', 'k273-rebuilt')
        self.assertEqual(code, 0, log)
        self.read('k273-rebuilt')

    def test_pool_builder_patches_uuids_and_keeps_rollback(self):
        base = self.out / 'phase.json'
        code, log = fixtures.builder('--base', str(base), '--placeholder', *fixtures.NEW.values(),
                                     '--out', str(self.out), '--name', 'pool-only-TEST', *self.options())
        self.assertEqual(code, 0, log)
        record, files = self.read('pool-only-TEST')
        self.assertEqual(record['cmdlines']['macos-27.3'], json.loads(base.read_text())['cmdlines']['macos-27.3'])
        pool_adt = files['EFI/UniXNU/Payloads/k273p/kernel.macho.adt']
        chosen = {p[0]: p[2] for p in fixtures.ba.chosen(fixtures.ba.load(pool_adt))[0]}
        self.assertIn(fixtures.NEW['os'].encode(), chosen['root-matching'])
        self.assertEqual(chosen['owner-systemos-uuid'], fixtures.NEW['systemos'].encode() + b'\0')

    def test_persistence_builder_records_pool_without_a_raw_root(self):
        builder = fixtures.bp.build_esp
        work = self.out / 'persist'
        work.mkdir()
        kc, adt, trust = work / 'kernel.macho', work / 'kernel.adt', work / 'trustcache'
        kc.write_bytes(tk.make_kc(MARKERS, []))
        adt.write_bytes(fixtures.bp.with_pool_uuids(fixtures.pool_adt(), fixtures.NEW)[0])
        trust.write_bytes(b'fixture trust cache')
        ram = SimpleNamespace(K27_ARGS=['native-ufs-root=1'], fast_boot=lambda base, *_: base, deny_exec=lambda base, *_: base,
                              boot_args_module=lambda: SimpleNamespace(check_userland=Mock(), merged=fixtures.ba.merged))
        cmd = ['build-esp.py', '--profile', 'base', '--kc', str(kc), '--adt', str(adt), '--trust', str(trust),
               '--seed', str(self.out / 'seed.img'), '--out', str(self.out), '--name', 'persist-pool',
               '--esp-hiddsec', str(ESP), '--store-bounds', *map(str, BOUNDS)]
        cmd.extend(word for arg in ARGS[1:-1] for word in ('--arg', arg))
        with (patch.object(sys, 'argv', cmd), patch.object(common, 'ram_images', return_value=ram),
              patch.dict('os.environ', PIANO_BOOT_FD_RAM_WINDOW='1'),
              patch.object(common, 'installed_seed', return_value=(None, 'fixture')),
              patch.object(builder, 'check_trust', return_value=None), contextlib.redirect_stdout(io.StringIO())):
            builder.main()
        self.read('persist-pool')

    def test_persistence_builder_refuses_a_mismatched_adt(self):
        """An ADT whose window says 12g while its DRAM run and /pram are 16g's (make-piano-adt.py --ram 16g --ram-window
        0x23fc00000) is refused by build-esp.py before any output: until now --ram 12g and a 12 GB unit's fit check took
        the window alone, and that ADT's /pram sat above the unit's DDR top."""
        builder = fixtures.bp.build_esp
        ram = common.ram_profiles()
        twelve, sixteen = ram.get('12g'), ram.get('16g')
        work = self.out / 'persist-mixed'
        work.mkdir()
        kc, adt, trust = work / 'kernel.macho', work / 'kernel.adt', work / 'trustcache'
        kc.write_bytes(tk.make_kc(MARKERS, []))
        chosen = tk.adt_node([('name', b'chosen\0'), ('darwinboot-memory-size', struct.pack('<Q', twelve.owned)),
                              ('dram-base', struct.pack('<Q', ram.RUN_BASE)), ('dram-size', struct.pack('<Q', sixteen.run)),
                              ('root-matching', fixtures.bp.ROOT_MATCHING.format(fixtures.OS_OLD).encode() + b'\0'),
                              ('owner-systemos-uuid', fixtures.SYS_OLD.encode() + b'\0')],
                             [tk.adt_node([('name', b'memory-map\0')])])
        adt.write_bytes(fixtures.bp.with_pool_uuids(tk.adt_node([('name', b'device-tree\0')], [
            chosen, tk.adt_node([('name', b'pram\0'), ('reg', struct.pack('<QQ', sixteen.pram_base, ram.PRAM_SIZE))])]),
            fixtures.NEW)[0])
        trust.write_bytes(b'fixture trust cache')
        unit = self.out / 'unit-12gb.json'                 # a 12 GB unit: the window alone would pass its fit check
        unit.write_text(json.dumps({'ram_profile': '12g', 'ram_run_top': twelve.run_top}))
        fake = SimpleNamespace(K27_ARGS=['native-ufs-root=1'], fast_boot=lambda base, *_: base, deny_exec=lambda base, *_: base,
                               boot_args_module=lambda: SimpleNamespace(check_userland=Mock(), merged=fixtures.ba.merged))
        cmd = ['build-esp.py', '--profile', 'base', '--kc', str(kc), '--adt', str(adt), '--trust', str(trust),
               '--seed', str(self.out / 'seed.img'), '--out', str(self.out), '--name', 'persist-mixed', '--ram', '12g',
               '--unit-profile', str(unit), '--esp-hiddsec', str(ESP), '--store-bounds', *map(str, BOUNDS)]
        with (patch.object(sys, 'argv', cmd), patch.object(common, 'ram_images', return_value=fake),
              patch.dict('os.environ', PIANO_BOOT_FD_RAM_WINDOW='1'),
              patch.object(common, 'installed_seed', return_value=(None, 'fixture')),
              patch.object(builder, 'check_trust', return_value=None), contextlib.redirect_stdout(io.StringIO())):
            with self.assertRaises(SystemExit) as stopped:
                builder.main()
        self.assertIn(f'{adt.resolve()}: a 12g window over another SKU\'s geometry: window {twelve.owned} is not 16g\'s '
                      f'13308 MiB ({sixteen.owned:#x}); the window is 12g\'s but the DRAM run is 16g\'s', str(stopped.exception))
        self.assertFalse((self.out / 'persist-mixed.img').exists())


if __name__ == '__main__':
    unittest.main()
