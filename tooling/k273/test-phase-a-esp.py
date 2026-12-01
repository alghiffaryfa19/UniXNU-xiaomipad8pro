#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Build and read back a Phase A ESP with synthetic macOS and Ubuntu payloads."""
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

fixture_path = Path(__file__).resolve().parents[1] / 'persist/test-k273-only.py'
spec = importlib.util.spec_from_file_location('k273_fixture', fixture_path)
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
common = fixtures.common
TOML = 'EFI/UniXNU/unixnu.toml'


@unittest.skipUnless(shutil.which('mformat') and shutil.which('mcopy'), 'mtools required')
class PhaseAEsp(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory(prefix='piano-phase-a-esp-')
        cls.addClassCleanup(tmp.cleanup)
        cls.out = Path(tmp.name)
        _, inputs, cls.seed = fixtures.make_dual(cls.out, 'legacy', fixtures.line_273(long=False))
        cls.kc = cls.out / 'fixture.kc'
        cls.kc.write_bytes(fixtures.make_kc([b'macos_data', b'data-store-replace'],
                                            [fixtures.pin('PianoAudio/fs19xx.fsm', inputs['fsm'])]))
        cls.adt = cls.out / 'fixture.adt'
        cls.adt.write_bytes(inputs['adt273'])
        cls.ubuntu = cls.out / 'ubuntu'
        cls.ubuntu.mkdir()
        kernel = bytearray(128)
        kernel[:2] = b'MZ'
        struct.pack_into('<I', kernel, 0x3c, 64)
        kernel[64:70] = b'PE\0\0\x64\xaa'
        (cls.ubuntu / 'Image').write_bytes(kernel)
        (cls.ubuntu / 'initrd.zst').write_bytes(b'\x28\xb5\x2f\xfdfixture')
        (cls.ubuntu / 'piano-boot.dtb').write_bytes(struct.pack('>10I', 0xD00DFEED, 40, *([0] * 8)))

    def build(self, base, name, *args, error=None):
        rc, log = fixtures.build(self.out, base, '--name', name, *args, expect=int(error is not None))
        if error is not None:
            self.assertNotEqual(rc, 0, log)
            self.assertIn(error, log)
            self.assertFalse((self.out / f'{name}.img').exists())
            return None, None
        self.assertEqual(rc, 0, log)
        record = json.loads((self.out / f'{name}.json').read_text())
        files = common.fat32_read(self.out / record['image'], expected_sha=record['sha256'])['files']
        self.assertEqual(common.check_esp_payloads(files, record), fixtures.WINDOW13)
        return record, files

    def test_phase_a_build_and_rebuild_preserve_ubuntu_and_phase_a_rollback(self):
        first, files = self.build('legacy', 'phase', '--root-part', 'macos_root', '--expect-store-part', 'macos_data',
                                  '--kc', str(self.kc), '--adt', str(self.adt), '--ubuntu-from', str(self.ubuntu))
        self.assertEqual(first['root_partition'], 'macos_root')
        self.assertEqual(first['store']['partition'], 'macos_data')
        lba = common.k273_store_first(self.seed)
        self.assertEqual(first['store']['first_lba'], lba)
        rec, new_files = self.build('phase', 'phase-rollback', '--rollback-from', str(self.out / 'phase.json'))
        menu = common.toml_loads(new_files[TOML].decode())
        entries = {entry['id']: entry for entry in menu['entry']}
        for name in ('macos-27.3', 'macos-27.3-diag', 'macos-rollback'):
            args = entries[name]['args'].split()
            self.assertIn('native-ufs-root-part=macos_root', args)
            self.assertIn('data-store-part=macos_data', args)
            self.assertIn(f'data-store-lba={lba}', args)
        self.assertIn('data-persist=0', entries['fastboot']['args'].split())
        self.assertNotRegex(entries['fastboot']['args'], r'(data-store-|native-ufs-root)')
        self.assertEqual(entries['android']['action'], 'android')
        self.assertIn('root=PARTLABEL=linux_rootfs', entries['ubuntu']['args'].split())
        for key, path in rec['ubuntu']['files'].items():
            with self.subTest(payload=key):
                self.assertEqual(files[path], new_files[path])
                self.assertEqual(new_files[path], (self.ubuntu / Path(path).name).read_bytes())
                self.assertEqual(rec['files'][path], fixtures.sha(new_files[path]))
        self.assertEqual(new_files['EFI/UniXNU/Payloads/k273/rollback/kernel.macho'], self.kc.read_bytes())
        rebuilt, rebuilt_files = self.build('phase-rollback', 'phase-rebuilt')
        self.assertEqual(rebuilt['cmdlines']['macos-rollback'], rec['cmdlines']['macos-rollback'])
        self.assertEqual(rebuilt_files['EFI/UniXNU/Payloads/k273/rollback/kernel.macho'], self.kc.read_bytes())

        for what, broken in (
            ('Ubuntu is missing initrd', {k: v for k, v in new_files.items() if k != rec['ubuntu']['files']['initrd']}),
            ('Ubuntu dtb payload differs', {**new_files, rec['ubuntu']['files']['dtb']: b'changed'}),
        ):
            with self.subTest(what=what), self.assertRaisesRegex(ValueError, what):
                common.check_esp_payloads(broken, rec)

        # A partition override in the selected ADT tail is rejected even with a valid loader line.
        ba = common.ram_images().boot_args_module()
        args = rec['cmdlines']['macos-rollback']
        conflicting = args + ' piano-boot-args=rollback'
        changed = new_files.copy()
        rollback_adt = 'EFI/UniXNU/Payloads/k273/rollback/kernel.macho.adt'
        changed[rollback_adt] = ba.with_set(changed[rollback_adt], 'rollback', ['data-store-part=linux_data'])
        with self.assertRaisesRegex(ValueError, 'duplicate Phase A'):
            common.check_phase_a_esp({'macos-rollback': {**entries['macos-rollback'], 'args': conflicting}},
                                     'macos-rollback', changed, rec)
        entries['macos-rollback']['args'] = 'data-persist=0'
        with self.assertRaisesRegex(ValueError, 'Phase A requires'):
            common.check_phase_a_esp(entries, rec['default'], new_files, rec)

    def test_refuses_mismatched_partition_names_and_binding(self):
        for suffix, args, error in (
            ('no-root', ('--arg', 'data-store-part=macos_data'), 'Phase A requires'),
            ('linux-store', ('--root-part', 'macos_root', '--arg', 'data-store-part=linux_data'), 'Phase A requires'),
            ('wrong-lba', ('--root-part', 'macos_root', '--arg', 'data-store-lba=12'), 'macos_data requires data-store-lba'),
        ):
            with self.subTest(suffix=suffix):
                self.build('legacy', f'bad-{suffix}', *args, error=error)

    def test_refuses_legacy_rollback_or_kernel_on_phase_a(self):
        self.build('legacy', 'bad-kc', '--root-part', 'macos_root', error='lacks NativeUfs macos_data support')
        self.build('legacy', 'bad-rollback', '--root-part', 'macos_root', '--kc', str(self.kc), '--adt', str(self.adt),
                   '--rollback-from', str(self.out / 'legacy.json'), error='Phase A requires')

    def test_ubuntu_label_validation(self):
        entry = {'id': 'ubuntu', 'type': 'linux', 'args': 'root=PARTLABEL=macos_root'}
        with self.assertRaisesRegex(ValueError, 'requires a Linux entry with root=PARTLABEL=linux_rootfs'):
            common.ubuntu_esp_payloads(entry, {})

    def test_persistence_builder_records_phase_a_store_and_previous_entry(self):
        spec = importlib.util.spec_from_file_location('persist_esp', fixture_path.with_name('build-esp.py'))
        builder = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(builder)
        work = self.out / 'persist'
        work.mkdir()
        kc = work / 'kernel.macho'
        kc.write_bytes(fixtures.make_kc([b'macos_data', b'data-store-replace'], []))
        adt = work / 'kernel.adt'
        adt.write_bytes(fixtures.make_adt(common.OLD_DARWINBOOT_WINDOW_MAX))
        trust, seed = work / 'trustcache', work / 'seed'
        trust.write_bytes(b'fixture trust cache')
        seed.write_bytes(fixtures.make_seed(24 << 30))
        lba = common.k273_store_first(common.seed_info(seed))
        ba = common.ram_images().boot_args_module()
        ram = SimpleNamespace(K27_ARGS=['native-ufs-root=1'], fast_boot=lambda base, *_: base, deny_exec=lambda base, *_: base,
                              boot_args_module=lambda: SimpleNamespace(check_userland=Mock(), merged=ba.merged))
        cmd = ['build-esp.py', '--profile', 'base', '--kc', str(kc), '--adt', str(adt), '--trust', str(trust),
               '--seed', str(seed), '--prev-kc', str(kc), '--out', str(work), '--name', 'phase',
               '--arg', 'native-ufs-root-part=macos_root', '--arg', 'data-store-part=macos_data',
               '--arg', f'data-store-lba={lba}']
        with (patch.object(sys, 'argv', cmd), patch.object(common, 'ram_images', return_value=ram),
              patch.object(common, 'installed_seed', return_value=(None, 'fixture')),
              patch.object(builder, 'check_trust', return_value=None),
              contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO())):
            builder.main()
        record = json.loads((work / 'phase.json').read_text())
        self.assertEqual(record['root_partition'], 'macos_root')
        self.assertEqual(record['store']['partition'], 'macos_data')
        self.assertEqual(record['store']['first_lba'], lba)
        self.assertNotIn('data-store-part', record['cmdlines']['fastboot'])
        fat = common.fat32_read(work / 'phase.img')
        self.assertEqual(common.check_esp_payloads(fat['files'], record), common.OLD_DARWINBOOT_WINDOW_MAX)
        entries = common.toml_loads(record['unixnu_toml'])['entry']
        self.assertIn('data-store-part=macos_data', next(e for e in entries if e['id'] == 'macos-prev')['args'].split())


if __name__ == '__main__':
    unittest.main()
