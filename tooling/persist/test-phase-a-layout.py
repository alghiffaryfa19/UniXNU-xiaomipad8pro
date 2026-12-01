#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Faked maintenance transport for Phase A GPT roles and store binding."""
import hashlib
import importlib.util
import struct
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, call

import common

spec = importlib.util.spec_from_file_location('maintenance', Path(__file__).with_name('maint-session.py'))
maint = importlib.util.module_from_spec(spec)
spec.loader.exec_module(maint)
B = common.LBA


class PhaseALayout(unittest.TestCase):
    def setUp(self):
        self.seed = {'pages': 600_000, 'identity_sha256': 'ab' * 32}
        self.seed['store_blocks'] = common.store_blocks(self.seed['pages'])
        self.lba = common.k273_store_first(self.seed)
        self.args = (f'native-ufs-root=1 native-ufs-root-part=macos_root data-store-part=macos_data '
                     f'data-store-lba={self.lba} data-persist=2')
        self.record = {'image': 'fixture.img', 'default': 'macos', 'root_partition': 'macos_root', 'ubuntu': {'entry_id': 'ubuntu'},
                       'cmdlines': {'macos': self.args, 'ubuntu': 'root=PARTLABEL=linux_rootfs'},
                       'seed': self.seed, 'store': {'partition': 'macos_data', 'first_lba': self.lba,
                                                    'blocks': self.seed['store_blocks']}}
        self.data_start = common.DATA_FIRST + 2048
        self.map = {'lun0': 'sda', 'lun0_block_size': str(B), 'lun0_bytes': str(maint.LUN0_BYTES), 'mounted': '0',
                    'linux_rootfs': 'sda35 8000000 8000000', 'macos_root': 'sda38 16000000 8000000',
                    'macos_data': f'sda36 {self.data_start * 8} {(common.DATA_LAST - self.data_start + 1) * 8}',
                    'esp': f'sda37 {common.ESP_FIRST * 8} {common.ESP_BLOCKS * 8}'}
        raw = (b'SHNGROOT' + struct.pack('<IIQ', 1, 2, 8 * B)).ljust(B - 32, b'\0')
        self.manifest = raw + hashlib.sha256(raw).digest()
        self.header = common.store_header_block(self.seed['pages'], self.seed['identity_sha256'], 3, bound_lba=self.lba)
        self.session = object.__new__(maint.Session)
        self.session.layout = maint.unit_profile.pad1_layout()
        self.session.execute = True
        self.session.state = {}
        self.session.esp = self.record
        self.session.a = SimpleNamespace(esp='fixture.img')
        self.session.esp_record = Mock(return_value=self.record)
        self.session.log = Mock()
        self.session.save = Mock(side_effect=lambda **fields: self.session.state.update(fields))
        self.session.t = Mock(side_effect=self.transport)
        self.session.region_sha = Mock(side_effect=lambda *_args, **_kw: hashlib.sha256(self.manifest).hexdigest())
        self.session.esp_window = Mock(return_value=0)

    def transport(self, command, *args):
        if command == 'map':
            return self.map
        if command == 'peek' and args == ('sda38', 0, 0, B):
            return {'hex': self.manifest.hex()}
        if command == 'peek' and args == ('sda36', self.lba - self.data_start, 0, 128):
            return {'hex': self.header[:128].hex()}
        self.fail(f'unexpected maintenance command {command} {args}')

    def test_esp_preflight_reads_only_macos_root_and_data(self):
        maint.map_nodes(self.session)
        maint.check_esp_store_and_pair(self.session, self.record)
        self.assertEqual(self.session.t.call_args_list, [
            call('map'), call('peek', 'sda38', 0, 0, B), call('peek', 'sda36', self.lba - self.data_start, 0, 128)])
        self.assertEqual(self.session.state['esp_store']['partition'], 'macos_data')

    def test_store_check_with_ubuntu_present(self):
        maint.k273_store(self.session)
        self.session.region_sha.assert_not_called()
        self.assertEqual(self.session.t.call_args_list, [call('map'), call('peek', 'sda36', self.lba - self.data_start, 0, 128)])

    def test_missing_or_wrong_gpt_roles_fail_before_reads(self):
        for part in ('macos_root', 'macos_data', 'linux_rootfs', 'esp'):
            with self.subTest(part=part):
                self.session.t.reset_mock()
                old = self.map.pop(part)
                self.map[part + '_old'] = old
                maint.map_nodes(self.session)
                with self.assertRaisesRegex(maint.Stop, f'{part} is a mapped partition'):
                    maint.check_esp_store_and_pair(self.session, self.record)
                self.session.t.assert_called_once_with('map')
                self.map[part] = self.map.pop(part + '_old')

    def test_rejects_alias_and_overlapping_geometry(self):
        for start, fail in ((8_000_000, 'disjoint GPT extents'), (16_000_000, 'distinct partition node')):
            with self.subTest(start=start):
                self.map['macos_root'] = f'{"sda38" if start == 8_000_000 else "sda35"} {start} 8000000'
                maint.map_nodes(self.session)
                with self.assertRaisesRegex(maint.Stop, fail):
                    maint.check_esp_store_and_pair(self.session, self.record)
        self.session.region_sha.assert_not_called()

    def test_legacy_esp_and_retirement_refused_on_phase_a(self):
        maint.map_nodes(self.session)
        legacy = {'cmdlines': {'macos': 'native-ufs-root=1 data-persist=2'}, 'default': 'macos'}
        with self.assertRaisesRegex(maint.Stop, 'renamed layout requires'):
            maint.check_esp_store_and_pair(self.session, legacy)
        with self.assertRaisesRegex(maint.Stop, 'retirement is disabled'):
            maint.rootfs_target(self.session)
        with self.assertRaisesRegex(maint.Stop, 'legacy partition operation is disabled'):
            maint.linux_data_root(self.session)
        self.session.region_sha.assert_not_called()

    def test_phase_a_arguments_do_not_fall_back_with_a_legacy_receipt(self):
        del self.map['macos_root']
        del self.map['macos_data']
        maint.map_nodes(self.session)
        broken = {'default': 'macos', 'cmdlines': {'macos': self.args}, 'seed': self.seed,
                  'store': {'window_blocks': self.seed['store_blocks']}}
        with self.assertRaisesRegex(maint.Stop, 'invalid partition roles'):
            maint.check_esp_store_and_pair(self.session, broken)
        self.session.region_sha.assert_not_called()

    def test_bad_manifest_and_store_binding_are_rejected(self):
        maint.map_nodes(self.session)
        self.manifest = self.manifest[:-1] + bytes([self.manifest[-1] ^ 1])
        with self.assertRaisesRegex(maint.Stop, 'macos_root block 0'):
            maint.check_esp_store_and_pair(self.session, self.record)
        self.header = common.store_header_block(self.seed['pages'], self.seed['identity_sha256'], 3, bound_lba=self.lba + 1)
        ok, detail = maint.bound_store(self.session, self.record)
        self.assertFalse(ok)
        self.assertIn(f'bound to {self.lba + 1}', detail)
        self.record['store']['first_lba'] -= 1
        self.session.t.reset_mock()
        self.assertFalse(maint.bound_store(self.session, self.record)[0])
        self.session.t.assert_not_called()

    def test_store_size_and_partition_defaults(self):
        self.assertEqual(common.root_part_of(self.args.split()), 'macos_root')
        self.assertEqual(common.store_args_of(self.args.split()), ('macos_data', self.lba))
        common.check_store_size(self.seed, self.args.split())
        self.assertEqual(common.store_args_of([]), ('linux_rootfs', None))
        self.assertEqual(common.store_args_of(['native-ufs-root-part=linux_data']), ('linux_data', None))
        self.assertIsNone(common.entry_uses_rootfs({'type': 'linux', 'args': 'root=PARTLABEL=linux_rootfs'}))
        self.assertIsNotNone(common.entry_uses_rootfs({'type': 'xnu', 'args': 'native-ufs-root=1 data-store-part=macos_data'}))
        for old, new in (('macos_root', 'linux_rootfs'), ('macos_data', 'linux_data'), ('macos_data', ''), (str(self.lba), '1')):
            with self.subTest(replacement=new), self.assertRaises(SystemExit):
                common.check_store_size(self.seed, self.args.replace(old, new).split())


if __name__ == '__main__':
    unittest.main()
