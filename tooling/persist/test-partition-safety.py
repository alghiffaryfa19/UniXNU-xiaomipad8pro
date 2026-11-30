#!/usr/bin/env python3
"""Offline regression tests for the GPT, verified backups and live boot identity."""
import hashlib
import importlib.util
import plistlib
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import Mock, call, patch

import common
import installed_boot_identity as identity


def load(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


gpt = load('build-gpt')
maint = load('maint-session')
B = common.LBA


class BootMenuCompatibility(unittest.TestCase):
    def test_direct_esp_builder_starts(self):
        builder = Path(__file__).with_name('build-esp.py')
        result = subprocess.run([sys.executable, str(builder), '--help'], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_maintenance_parses_the_standalone_boot_menu(self):
        record = {'image': 'unused-boot-menu-fixture.img',
                  'unixnu_toml': '[[entry]]\nid = "test"\ntype = "action"\naction = "reset"\n'}
        with tempfile.TemporaryDirectory() as tmp, patch.object(maint, 'OUT', Path(tmp)):
            self.assertEqual(maint.entries_using_rootfs(SimpleNamespace(execute=False), record), {})

    def test_maintenance_uses_adt_from_default_xnu_entry_in_fat_image(self):
        session = maint.Session.__new__(maint.Session)
        session.layout = maint.unit_profile.pad1_layout()
        session.windows = {}
        files = {'EFI/UniXNU/unixnu.toml': b'[boot]\ndefault = "daily"\n[[entry]]\nid = "daily"\n'
                 b'type = "xnu"\npath = "Payloads/k273/kernel.macho"\n',
                 'EFI/UniXNU/Payloads/k273/kernel.macho.adt': b'daily ADT', 'EFI/UniXNU/Payloads/kernel.macho.adt': b'legacy ADT'}
        with tempfile.TemporaryDirectory() as tmp, patch.object(maint, 'OUT', Path(tmp)):
            (Path(tmp) / 'fixture.img').touch()
            with (patch.object(common, 'fat32_read', return_value={'files': files}),
                  patch.object(common, 'adt_ram_window', return_value=13956546560) as window):
                self.assertEqual(session.esp_window({'image': 'fixture.img', 'sha256': 'fixture'}), 13956546560)
                window.assert_called_once_with(b'daily ADT')


def sha(data):
    return hashlib.sha256(data).hexdigest()


def original_gpt(backup_last=common.DATA_LAST):
    entries = bytearray(64 * gpt.ENTRY)
    protected = ('userdata', 'super', 'metadata')
    parts = [(i, name, 10 + i * 100, 99 + i * 100) for i, name in enumerate(protected)]
    parts += [(common.ROOTFS_INDEX, 'linux_rootfs', common.ROOTFS_FIRST, common.ROOTFS_LAST),
              (common.DATA_INDEX, 'linux_data', common.DATA_FIRST, common.DATA_LAST)]
    for index, name, first, last in parts:
        offset = index * gpt.ENTRY
        struct.pack_into('<16s16sQQQ', entries, offset, uuid.UUID(int=1).bytes_le, uuid.UUID(int=index + 2).bytes_le,
                         first, last, 0)
        encoded = name.encode('utf-16le')
        entries[offset + 56:offset + 56 + len(encoded)] = encoded

    def header(current, alternate, table, last):
        blob = bytearray(B)
        struct.pack_into('<8sIIIIQQQQ16sQIII', blob, 0, b'EFI PART', 0x10000, 92, 0, 0, current, alternate,
                         6, last, uuid.UUID(int=99).bytes_le, table, 64, gpt.ENTRY, zlib.crc32(entries))
        struct.pack_into('<I', blob, 16, gpt.header_crc(blob, 92))
        return bytes(blob)

    end = common.LUN0_BLOCKS - 1
    mbr = bytearray(B)
    mbr[510:512] = b'\x55\xaa'
    pad = bytes(4 * B - len(entries))
    return (bytes(mbr) + header(1, end, 2, common.DATA_LAST) + entries + pad,
            bytes(entries) + pad + header(end, 1, end - 4, backup_last))


class PartitionSafety(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.nas = self.root / 'backup' / 'set'
        self.nas.mkdir(parents=True)
        self.s = maint.Session.__new__(maint.Session)
        self.s.layout = maint.unit_profile.pad1_layout()
        self.s.execute = True
        self.s.a = SimpleNamespace(http_port=1)
        self.s.dir = self.root
        self.s.env = {'PIANO_BACKUP_DIR': str(self.nas.parent)}
        self.s.state = {'backup_name': self.nas.name, 'backups': {}}
        self.s.nodes = {'lun0': 'fixture-disk'}
        self.s.log = Mock()
        self.s.serve = Mock()
        self.s.fetch = Mock()
        self.s.t = Mock()
        self.s.job = Mock()
        self.s.region_sha = Mock()
        self.s.save = Mock()
        self.primary, self.backup = original_gpt()
        pinned = patch.multiple(common, GPT_PRIMARY_SHA256=sha(self.primary), GPT_BACKUP_SHA256=sha(self.backup))
        pinned.start()
        self.addCleanup(pinned.stop)
        out = patch.object(maint, 'OUT', self.root)
        out.start()
        self.addCleanup(out.stop)
        self.record_backup('lun0-gpt-primary', self.primary, 0)
        self.record_backup('lun0-gpt-backup', self.backup, maint.TAIL_LBA)
        self.head, self.tail, _, _, guid, *_ = gpt.build_tables(self.primary, self.backup)
        for name, data in (('gpt-head.bin', self.head), ('gpt-tail.bin', self.tail)):
            (self.root / name).write_bytes(data)
        self.s.gpt = {'esp_guid': str(guid), 'gpt-head.bin': {'sha256': sha(self.head)},
                      'gpt-tail.bin': {'sha256': sha(self.tail)}}

    def record_backup(self, key, data, seek):
        file = key + '.img'
        (self.nas / file).write_bytes(data)
        self.s.state['backups'][key] = {'file': file, 'sha256': sha(data), 'bytes': len(data),
                                       'skip': seek, 'count': len(data) // B, 'bs': B, 'verified': True}

    def test_android_entries_and_mbr_stay_identical(self):
        self.assertEqual(self.head[:B], self.primary[:B])
        end = 3 * gpt.ENTRY
        self.assertEqual(self.head[2 * B:2 * B + end], self.primary[2 * B:2 * B + end])
        self.assertEqual(self.tail[:end], self.backup[:end])
        maint.validate_gpt_update(self.s, sha(self.head), sha(self.tail))

    def test_disagreeing_original_headers_are_refused(self):
        _, wrong = original_gpt(common.DATA_LAST - 1)
        with patch.object(common, 'GPT_BACKUP_SHA256', sha(wrong)):
            with self.assertRaisesRegex(SystemExit, 'copies disagree'):
                gpt.build_tables(self.primary, wrong)

    def test_gpt_record_cannot_authorize_other_partition_changes(self):
        wrong = bytearray(self.head)
        wrong[2 * B + 32] ^= 1  # first LBA of userdata
        (self.root / 'gpt-head.bin').write_bytes(wrong)
        self.s.gpt['gpt-head.bin']['sha256'] = sha(wrong)
        self.s.region_sha.side_effect = [sha(self.primary), sha(self.backup)]
        mapped = {'lun0_block_size': str(B), 'lun0_bytes': str(maint.LUN0_BYTES), 'mounted': '0'}
        with patch.object(maint, 'map_nodes', return_value=mapped):
            with self.assertRaisesRegex(maint.Stop, 'permitted offline GPT update'):
                maint.gpt_step(self.s)
        self.s.fetch.assert_not_called()
        self.s.t.assert_not_called()

    def test_gpt_reads_live_state_and_aborts_on_tail_readback_mismatch(self):
        mapped = {'lun0_block_size': str(B), 'lun0_bytes': str(maint.LUN0_BYTES), 'mounted': '0'}
        self.s.state['gpt_state'] = 'new'  # stale from a previous operation
        self.s.region_sha.side_effect = [sha(self.primary), sha(self.backup), sha(b'bad read-back')]
        with patch.object(maint, 'map_nodes', return_value=mapped):
            with self.assertRaisesRegex(maint.Stop, 'backup GPT read back'):
                maint.gpt_step(self.s)
        self.s.t.assert_called_once_with('write', 'gpt-tail.bin', 'fixture-disk', maint.TAIL_LBA, B)
        self.s.save.assert_not_called()

    def test_gpt_resumes_checks_after_both_copies_were_written(self):
        self.s.state['gpt_state'] = 'new'  # A separate map can already have recorded both on-disk hashes.
        self.s.region_sha.side_effect = [sha(self.head), sha(self.tail)]
        self.s.shell = Mock(return_value='No problems found')
        mapped = {'lun0_block_size': str(B), 'lun0_bytes': str(maint.LUN0_BYTES), 'mounted': '0',
                  'linux_rootfs': f'fixture-root {common.ROOTFS_FIRST * 8} {(common.ROOTFS_NEW_LAST - common.ROOTFS_FIRST + 1) * 8}',
                  'esp': f'fixture-esp {common.ESP_FIRST * 8} {common.ESP_BLOCKS * 8}'}
        stale_map = dict(mapped, esp='none')
        with patch.object(maint, 'map_nodes', side_effect=[stale_map, mapped]):
            maint.gpt_step(self.s)
        self.s.fetch.assert_not_called()
        self.s.t.assert_called_once_with('rereadpt', 'fixture-disk')
        self.s.save.assert_called_once_with(gpt_state='new', gpt_head=sha(self.head), gpt_tail=sha(self.tail))

    def test_backup_contents_and_restore_geometry_required_before_write(self):
        key = 'lun0-gpt-primary'
        with self.assertRaisesRegex(maint.Stop, 'restore region matches'):
            self.s.restore(key, 'fixture-disk', 1, B)
        self.s.serve.assert_not_called()
        self.s.job.assert_not_called()
        path = self.nas / (key + '.img')
        path.write_bytes(bytes(len(self.primary)))
        with self.assertRaisesRegex(maint.Stop, 'still matches'):
            self.s.require_backup(key)
        path.unlink()
        with self.assertRaisesRegex(maint.Stop, 'still matches'):
            self.s.require_backup(key)


class SelectorWriteSafety(unittest.TestCase):
    record_backup = PartitionSafety.record_backup

    def setUp(self):
        temp = self.enterContext(tempfile.TemporaryDirectory())
        self.root = Path(temp)
        self.nas = self.root / 'backups' / 'set'
        self.nas.mkdir(parents=True)
        self.s = maint.Session.__new__(maint.Session)
        self.s.layout = maint.unit_profile.pad1_layout()
        self.s.execute = True
        self.s.a = SimpleNamespace()
        self.s.dir = self.root
        self.s.env = {'PIANO_BACKUP_DIR': str(self.nas.parent)}
        self.s.state = {'backup_name': self.nas.name, 'backups': {}}
        self.s.log = Mock()
        self.s.serve = Mock()
        self.s.fetch = Mock()
        self.s.t = Mock()
        self.s.region_sha = Mock()
        self.s.save = Mock()
        self.enterContext(patch.object(maint, 'OUT', self.root))
        self.enterContext(patch.object(common, 'BOOT_PARTITION_BYTES', maint.MiB))
        self.enterContext(patch.object(maint, 'INIT_BOOT_PARTITION_BYTES', maint.MiB))
        self.s.a.boot_image = 'boot-selector-signed.img'
        self.s.state['abl'] = dict(maint.ABL_EXPECT)
        self.s.nodes = dict(boot_a='sde13', vendor_boot_a='sde23', init_boot_a='sde28')
        self.s.sizes = dict.fromkeys(('boot_a', 'vendor_boot_a', 'init_boot_a'), maint.MiB)
        self.s.sim = {}
        self.image = (b'ANDROID!' + maint.SELECTOR_TAG).ljust(maint.MiB, b'\0')
        self.digest = sha(self.image)
        self.esp = {'image': 'esp-test.img', 'sha256': sha(b'esp'), 'ram_window': common.DARWIN_WINDOW_MAX - 2 * maint.MiB}
        self.s.a.selector_r1 = [self.digest, self.esp['sha256']]
        self.s.tablet_esp = Mock(return_value=self.esp['sha256'])
        self.s.esp_by_sha = Mock(return_value=self.esp)
        self.s.preflight_esp = Mock(return_value=self.esp)
        self.s.windows = {}
        self.old = b'ANDROID!'.ljust(maint.MiB, b'x')
        self.s.boot = {'signed': {self.s.a.boot_image: {'sha256': self.digest, 'fd_bound': common.DARWIN_WINDOW_MAX},
                                  'old-signed.img': {'sha256': sha(self.old), 'fd_bound': common.DARWIN_WINDOW_MAX}}}
        (self.root / self.s.a.boot_image).write_bytes(self.image)
        mapped = patch.object(maint, 'map_nodes', return_value={'boot_a': 'sde13 618800 196608', 'mounted': '0'})
        self.map = mapped.start()
        self.addCleanup(mapped.stop)
        self.record_backup('boot_a', self.old, 0)
        self.record_backup('boot_b', bytes(maint.MiB), 0)
        for key, pin in (('vendor_boot_a', 'ANDROID_VENDOR_BOOT_SHA256'), ('init_boot_a', 'ANDROID_INIT_BOOT_MAGISK_SHA256')):
            data = key.encode().ljust(maint.MiB, b'\0')
            self.enterContext(patch.object(common, pin, sha(data)))
            self.record_backup(key, data, 0)
        self.s.write_manifest(self.nas, self.s.state['backups'])
        self.s.region_sha.side_effect = [sha(self.old), common.ANDROID_VENDOR_BOOT_SHA256, common.ANDROID_INIT_BOOT_MAGISK_SHA256,
                                         self.digest]
        self.s.t.return_value = {'hex': b'ANDROID!'.hex()}

    def assert_refused_before_write(self, message):
        with self.assertRaisesRegex(maint.Stop, message):
            maint.boot_a_step(self.s)
        self.s.fetch.assert_not_called()
        self.s.t.assert_not_called()

    def test_selector_requires_exact_r1_and_known_live_esp(self):
        for receipt in (None, [self.digest, sha(b'equal-sized different esp')], [sha(b'different boot'), self.esp['sha256']]):
            self.s.a.selector_r1 = receipt
            self.assert_refused_before_write('operator R1 pass')
        self.s.esp_by_sha.return_value = None
        self.assert_refused_before_write('live ESP has no matching build record')

    def test_selector_requires_unlocked_abl_and_compatible_rollback(self):
        self.s.state['abl']['unlocked'] = 'no'
        self.assert_refused_before_write('verify unlocked ABL')
        self.s.state['abl']['unlocked'] = 'yes'
        self.s.boot['signed']['old-signed.img']['fd_bound'] = common.OLD_DARWINBOOT_WINDOW_MAX
        self.assert_refused_before_write('remains compatible for rollback')

    def test_selector_requires_untampered_backup_manifest(self):
        (self.nas / 'SHA256SUMS').unlink()
        self.assert_refused_before_write('backup manifest.json and SHA256SUMS')

    def test_exact_partition_is_the_only_write_and_readback_must_match(self):
        maint.boot_a_step(self.s)
        self.s.t.assert_any_call('write', 'boot.img', 'sde13', 0, maint.MiB, timeout=600)
        self.assertEqual([c.args[0] for c in self.s.t.call_args_list], ['write', 'peek'])
        self.assertEqual(self.s.save.call_args_list, [call(selector_write_sha256=self.digest),
                                                     call(boot_a_written=self.digest)])
        self.s.save.reset_mock()
        self.s.region_sha.side_effect = [sha(self.old), common.ANDROID_VENDOR_BOOT_SHA256,
                                         common.ANDROID_INIT_BOOT_MAGISK_SHA256, sha(b'bad')]
        with self.assertRaisesRegex(maint.Stop, 'boot_a read back'):
            maint.boot_a_step(self.s)
        self.s.save.assert_called_once_with(selector_write_sha256=self.digest)

    def test_rollback_refuses_wrong_or_mounted_partition(self):
        for mapped in ({'boot_a': 'sde13 618800 196607', 'mounted': '0'}, {'boot_a': 'sde13 618800 196608', 'mounted': '1'}):
            self.map.return_value = mapped
            with self.assertRaisesRegex(maint.Stop, 'expected partition geometry'):
                maint.boot_a_back(self.s)
        self.s.serve.assert_not_called()

    def test_selector_ram_boot_only_checks_abl_and_boots_exact_file(self):
        self.s.esp_state = Mock(return_value=(self.esp['image'], self.esp['sha256']))
        self.s.gpt = {'esp_guid': 'fixture'}
        self.s.serial = 'fixture'
        self.s.wait = Mock(return_value=True)
        values = dict(maint.ABL_EXPECT)
        self.s.fastboot = Mock(side_effect=lambda cmd, *args, **kwargs: f'{args[0]}: {values.get(args[0])}'
                               if cmd == 'getvar' else None)
        maint.ram_boot_a(self.s)
        self.assertEqual(self.s.fastboot.call_args.args, ('boot', str(self.root / self.s.a.boot_image)))
        self.assertTrue(all(c.args[0] == 'getvar' for c in self.s.fastboot.call_args_list[:-1]))
        self.s.fastboot.reset_mock()
        values['unlocked'] = 'no'
        with self.assertRaisesRegex(maint.Stop, 'unlocked = yes'):
            maint.ram_boot_a(self.s)
        self.assertTrue(all(c.args[0] == 'getvar' for c in self.s.fastboot.call_args_list))


class CompanionPairWriteSafety(unittest.TestCase):
    def setUp(self):
        temp = self.enterContext(tempfile.TemporaryDirectory())
        self.root = Path(temp)
        self.nas = self.root / 'backups' / 'set'
        self.nas.mkdir(parents=True)
        self.cdir = self.root / 'companion-v5a'
        self.cdir.mkdir()
        self.enterContext(patch.object(maint, 'OUT', self.root))
        self.enterContext(patch.object(common, 'BOOT_PARTITION_BYTES', maint.MiB))
        self.enterContext(patch.object(maint, 'INIT_BOOT_PARTITION_BYTES', maint.MiB))

        self.old_vb = b'VNDRBOOT'.ljust(maint.MiB, b'u')
        self.old_ib = b'ANDROID!'.ljust(maint.MiB, b'i')
        self.new_vb = b'VNDRBOOT'.ljust(maint.MiB, b'A')
        self.new_ib = b'ANDROID!'.ljust(maint.MiB, b'M')
        self.old_boot = b'ANDROID!'.ljust(maint.MiB, b'm')
        self.boot_b = b'ANDROID!'.ljust(maint.MiB, b'b')
        self.sel_boot = (b'ANDROID!' + maint.SELECTOR_TAG).ljust(maint.MiB, b's')

        self.enterContext(patch.multiple(
            common,
            VENDOR_BOOT_A_SHA256=sha(self.old_vb),
            INIT_BOOT_A_SHA256=sha(self.old_ib),
            ANDROID_VENDOR_BOOT_SHA256=sha(self.new_vb),
            ANDROID_INIT_BOOT_MAGISK_SHA256=sha(self.new_ib),
        ))

        (self.cdir / 'vendor_boot.img').write_bytes(self.new_vb)
        (self.cdir / 'init_boot.img').write_bytes(self.new_ib)
        (self.cdir / 'SHA256SUMS').write_text(
            f'{sha(self.new_ib)}  init_boot.img\n'
            f'{sha(self.new_vb)}  vendor_boot.img\n'
        )

        self.s = maint.Session.__new__(maint.Session)
        self.s.layout = maint.unit_profile.pad1_layout()
        self.s.execute = True
        self.s.a = SimpleNamespace(companion_dir=self.cdir, boot_image='boot-selector-signed.img', http_port=1)
        self.s.dir = self.root
        self.s.env = {'PIANO_BACKUP_DIR': str(self.nas.parent)}
        self.s.state = {
            'backup_name': self.nas.name,
            'backups': {},
            'abl': dict(maint.ABL_EXPECT),
            'boot_a_sha256': sha(self.old_boot),
            'vendor_boot_a_sha256': sha(self.old_vb),
            'init_boot_a_sha256': sha(self.old_ib),
            'boot_b_sha256': sha(self.boot_b),
            'manifest_sha256': sha(b'manifest'),
        }
        self.s.nodes = dict(lun0='sda', rootfs='sda35', boot_a='sde13', vendor_boot_a='sde23', init_boot_a='sde28', boot_b='sdf13')
        self.s.sizes = dict.fromkeys(('boot_a', 'vendor_boot_a', 'init_boot_a', 'boot_b'), maint.MiB)
        self.s.sim = {}
        self.s.log = Mock()
        self.s.serve = Mock()
        self.s.fetch = Mock()
        self.s.t = Mock()
        self.s.job = Mock()
        self.s.region_sha = Mock()
        self.s.save = Mock(side_effect=lambda **kw: self.s.state.update(kw))
        self.mapped = {
            'boot_a': f'sde13 {common.BOOT_A_START_512} {common.BOOT_A_SIZE_512}',
            'vendor_boot_a': f'sde23 970800 {maint.MiB // 512}',
            'init_boot_a': f'sde28 1438256 {maint.MiB // 512}',
            'boot_b': f'sdf13 618800 {maint.MiB // 512}',
            'mounted': '0',
        }
        self.map = self.enterContext(patch.object(maint, 'map_nodes', side_effect=lambda s: dict(self.mapped)))
        self.record_backup('boot_a', self.old_boot)
        self.record_backup('boot_b', self.boot_b)
        self.record_backup('vendor_boot_a', self.old_vb)
        self.record_backup('init_boot_a', self.old_ib)
        self.s.write_manifest(self.nas, self.s.state['backups'])

    def record_backup(self, key, data):
        file = key + '.img'
        (self.nas / file).write_bytes(data)
        (self.root / file).write_bytes(data)
        self.s.state['backups'][key] = {
            'file': file, 'sha256': sha(data), 'bytes': len(data),
            'skip': 0, 'count': len(data) // maint.MiB, 'bs': maint.MiB, 'verified': True, 'local': True,
        }

    def assert_refused_before_write(self, message):
        with self.assertRaisesRegex(maint.Stop, message):
            maint.companion_pair_step(self.s)
        self.s.fetch.assert_not_called()
        self.s.t.assert_not_called()

    def test_writes_init_boot_then_vendor_boot_and_aborts_on_readback_mismatch(self):
        self.s.region_sha.side_effect = [sha(self.old_vb), sha(self.old_ib), sha(self.new_ib), sha(self.new_vb)]
        maint.companion_pair_step(self.s)
        self.assertEqual([c.args[:2] for c in self.s.fetch.call_args_list],
                         [('init_boot.img', self.cdir / 'init_boot.img'), ('vendor_boot.img', self.cdir / 'vendor_boot.img')])
        self.assertEqual(self.s.t.call_args_list, [
            call('write', 'init_boot.img', 'sde28', 0, maint.MiB, timeout=600),
            call('write', 'vendor_boot.img', 'sde23', 0, maint.MiB, timeout=600),
        ])
        self.assertEqual(self.s.save.call_args_list, [
            call(init_boot_a_written=sha(self.new_ib)),
            call(vendor_boot_a_written=sha(self.new_vb)),
        ])

        # init_boot_a readback mismatch must stop before vendor_boot_a is touched and never save init_boot_a_written.
        self.s.state.pop('init_boot_a_written', None)
        self.s.state.pop('vendor_boot_a_written', None)
        self.s.fetch.reset_mock()
        self.s.t.reset_mock()
        self.s.save.reset_mock()
        self.s.region_sha.side_effect = [sha(self.old_vb), sha(self.old_ib), sha(b'bad init_boot')]
        with self.assertRaisesRegex(maint.Stop, 'init_boot_a read back'):
            maint.companion_pair_step(self.s)
        self.assertEqual([c.args[0] for c in self.s.fetch.call_args_list], ['init_boot.img'])
        self.s.t.assert_called_once_with('write', 'init_boot.img', 'sde28', 0, maint.MiB, timeout=600)
        self.s.save.assert_not_called()

        # vendor_boot_a readback mismatch must not save vendor_boot_a_written.
        self.s.fetch.reset_mock()
        self.s.t.reset_mock()
        self.s.save.reset_mock()
        self.s.region_sha.side_effect = [sha(self.old_vb), sha(self.old_ib), sha(self.new_ib), sha(b'bad vendor_boot')]
        with self.assertRaisesRegex(maint.Stop, 'vendor_boot_a read back'):
            maint.companion_pair_step(self.s)
        self.s.save.assert_called_once_with(init_boot_a_written=sha(self.new_ib))
        self.assertNotIn('vendor_boot_a_written', self.s.state)

    def test_refuses_missing_or_bad_inputs_geometry_and_backups(self):
        self.s.region_sha.side_effect = lambda *args, **kwargs: sha(self.old_vb) if args[0] == 'sde23' else sha(self.old_ib)
        self.s.a.companion_dir = None
        self.assert_refused_before_write('--companion-dir')
        self.s.a.companion_dir = self.cdir

        self.s.state['abl']['unlocked'] = 'no'
        self.assert_refused_before_write('run abl-check')
        self.s.state['abl']['unlocked'] = 'yes'

        self.mapped['mounted'] = '1'
        self.assert_refused_before_write('UFS is unmounted')
        self.mapped['mounted'] = '0'

        self.mapped['init_boot_a'] = f'sde28 1438256 {maint.MiB // 512 - 1}'
        self.assert_refused_before_write('init_boot_a is mapped with exact size')
        self.mapped['init_boot_a'] = f'sde28 1438256 {maint.MiB // 512}'

        # Tampered SHA256SUMS.
        orig_sums = (self.cdir / 'SHA256SUMS').read_text()
        (self.cdir / 'SHA256SUMS').write_text(f'{sha(self.new_ib)}  init_boot.img\n{"f" * 64}  vendor_boot.img\n')
        self.assert_refused_before_write('matches SHA256SUMS')
        (self.cdir / 'SHA256SUMS').write_text(orig_sums)

        # Missing backup of any of the four LUN 4 partitions.
        for key in ('boot_a', 'boot_b', 'vendor_boot_a', 'init_boot_a'):
            saved = self.s.state['backups'].pop(key)
            with self.subTest(missing_backup=key):
                self.assert_refused_before_write(f'no verified NAS backup of {key}')
            self.s.state['backups'][key] = saved

    def test_idempotent_rerun_and_out_of_band_change_refusal(self):
        self.s.region_sha.side_effect = [sha(self.new_vb), sha(self.new_ib)]
        # Without vendor_boot_a_written/init_boot_a_written, backup has old_vb/old_ib != live new_vb/new_ib -> refused!
        self.assert_refused_before_write('no verified NAS backup of vendor_boot_a')

        # With written receipts matching live target -> idempotent skip!
        self.s.state['vendor_boot_a_written'] = sha(self.new_vb)
        self.s.state['init_boot_a_written'] = sha(self.new_ib)
        self.s.region_sha.side_effect = [sha(self.new_vb), sha(self.new_ib)]
        maint.companion_pair_step(self.s)
        self.s.fetch.assert_not_called()
        self.s.t.assert_not_called()

    def test_selector_boot_a_and_rollback_accept_companion_pair_and_refuse_drift(self):
        esp = {'image': 'esp-test.img', 'sha256': sha(b'esp'), 'ram_window': common.DARWIN_WINDOW_MAX - 2 * maint.MiB}
        sel_sha = sha(self.sel_boot)
        (self.root / self.s.a.boot_image).write_bytes(self.sel_boot)
        self.s.a.selector_r1 = [sel_sha, esp['sha256']]
        self.s.tablet_esp = Mock(return_value=esp['sha256'])
        self.s.esp_by_sha = Mock(return_value=esp)
        self.s.preflight_esp = Mock(return_value=esp)
        self.s.windows = {}
        self.s.boot = {'signed': {
            self.s.a.boot_image: {'sha256': sel_sha, 'fd_bound': common.DARWIN_WINDOW_MAX},
            'old-macos-signed.img': {'sha256': sha(self.old_boot), 'fd_bound': common.DARWIN_WINDOW_MAX},
        }}
        self.s.t.return_value = {'hex': b'ANDROID!'.hex()}

        # Unexplained Android companions (no *_written receipt) must be refused by selector boot-a.
        self.s.region_sha.side_effect = [sha(self.old_boot), sha(self.new_vb), sha(self.new_ib)]
        with self.assertRaisesRegex(maint.Stop, 'recorded with the boot_a backup or written by companion-pair'):
            maint.boot_a_step(self.s)
        self.s.fetch.assert_not_called()

        # After companion-pair (including if an intervening map updated *_sha256 to the written Android digest), selector boot-a passes.
        self.s.state['vendor_boot_a_written'] = sha(self.new_vb)
        self.s.state['init_boot_a_written'] = sha(self.new_ib)
        for map_ran_between in (False, True):
            with self.subTest(map_ran_between=map_ran_between):
                self.s.state['vendor_boot_a_sha256'] = sha(self.new_vb) if map_ran_between else sha(self.old_vb)
                self.s.state['init_boot_a_sha256'] = sha(self.new_ib) if map_ran_between else sha(self.old_ib)
                self.s.fetch.reset_mock()
                self.s.t.reset_mock()
                self.s.region_sha.side_effect = [sha(self.old_boot), sha(self.new_vb), sha(self.new_ib), sel_sha]
                maint.boot_a_step(self.s)
                self.s.t.assert_any_call('write', 'boot.img', 'sde13', 0, maint.MiB, timeout=600)

        # Rollback boot-a accepts companions at *_written OR at backup SHA, but refuses any unexplained digest.
        self.s.region_sha.side_effect = [sha(b'unexplained'), sha(self.new_ib)]
        with self.assertRaisesRegex(maint.Stop, 'backed up with boot_a or written by companion-pair'):
            maint.boot_a_back(self.s)
        self.s.job.assert_not_called()

        for vb_live, ib_live in ((sha(self.new_vb), sha(self.new_ib)), (sha(self.old_vb), sha(self.old_ib))):
            with self.subTest(rollback_companions=(vb_live == sha(self.new_vb))):
                self.s.state['selector_write_sha256'] = sel_sha
                self.s.job.reset_mock()
                self.s.region_sha.side_effect = [vb_live, ib_live, sha(self.old_boot)]
                maint.boot_a_back(self.s)
                self.s.job.assert_called_once()

    def test_rollback_companion_pair_validates_both_backups_before_writing(self):
        self.s.state['vendor_boot_a_written'] = sha(self.new_vb)
        self.s.state['init_boot_a_written'] = sha(self.new_ib)
        (self.nas / 'init_boot_a.img').unlink()
        with self.assertRaisesRegex(maint.Stop, 'init_boot_a.img still matches'):
            maint.companion_pair_back(self.s)
        self.s.serve.assert_not_called()
        self.s.job.assert_not_called()
        (self.nas / 'init_boot_a.img').write_bytes(self.old_ib)

        self.s.region_sha.side_effect = [sha(self.old_vb), sha(self.old_ib)]
        maint.companion_pair_back(self.s)
        self.assertEqual([c.args[0] for c in self.s.job.call_args_list], ['restore-vendor_boot_a', 'restore-init_boot_a'])
        self.assertIsNone(self.s.state['vendor_boot_a_written'])
        self.assertIsNone(self.s.state['init_boot_a_written'])
        self.assertEqual(self.s.state['vendor_boot_a_sha256'], sha(self.old_vb))
        self.assertEqual(self.s.state['init_boot_a_sha256'], sha(self.old_ib))

    def test_check_step_enforces_companion_and_boot_b_invariants(self):
        self.s.gpt = {'gpt-head.bin': {'sha256': sha(b'head')}, 'gpt-tail.bin': {'sha256': sha(b'tail')}}
        self.s.shell = Mock(return_value='No problems found')
        self.s.esp_expected = Mock(return_value=(None, None, None))
        self.s.esp_state = Mock(return_value=(None, None))
        self.s.esp_by_sha = Mock(return_value=None)
        self.s.pair = Mock()
        self.s.t.return_value = {'hex': b'SHNGDATA'.hex()}
        self.s.esp = None
        self.s.state['vendor_boot_a_written'] = sha(self.new_vb)
        self.s.state['init_boot_a_written'] = sha(self.new_ib)

        # Passes when companions match written Android pair and boot_b is unchanged.
        self.s.region_sha.side_effect = [sha(b'manifest'), sha(self.new_vb), sha(self.new_ib),
                                         sha(self.boot_b), sha(self.old_boot), sha(b'head'), sha(b'tail')]
        maint.check_step(self.s)

        # Refuses if boot_b changed.
        self.s.region_sha.side_effect = [sha(b'manifest'), sha(self.new_vb), sha(self.new_ib), sha(b'tampered boot_b')]
        with self.assertRaisesRegex(maint.Stop, 'boot_b unchanged'):
            maint.check_step(self.s)

        # Refuses if vendor_boot_a drifted from written Android hash.
        self.s.region_sha.side_effect = [sha(b'manifest'), sha(self.old_vb)]
        with self.assertRaisesRegex(maint.Stop, 'written Android companion'):
            maint.check_step(self.s)


class InstalledIdentity(unittest.TestCase):
    def test_conflicting_arguments_across_adt_tail_are_refused(self):
        profile = identity.argument_profile('data-persist=0 piano-boot-args=ram',
                                            {'property': 'piano-boot-args-ram', 'tail': 'data-persist=2 extra=1'})
        identity.need_args(profile['args'], 'extra=1')
        for mode in ('data-persist=0', 'data-persist=2'):
            with self.subTest(mode=mode), self.assertRaisesRegex(ValueError, 'conflicting'):
                identity.need_args(profile['args'], mode)

    def test_chosen_requires_one_boot_and_clean_nul_terminated_text(self):
        boot_id = str(uuid.UUID(int=1))
        prop = 'piano-boot-args-ram'

        def observed(raw, end=boot_id):
            plist = plistlib.dumps([{'IORegistryEntryName': 'chosen', prop: raw}]).decode()
            return identity.chosen_observation(f'{boot_id}\ndata-persist=0\n{plist}{end}\n', prop)

        self.assertEqual(observed(b'extra=1\0\0'), ('data-persist=0', 'extra=1'))
        for raw in (b'extra=1', b'extra=1\0junk\0', b'extra=\xff\0', 'extra=1'):
            with self.subTest(raw=raw), self.assertRaises(identity.MissingBootEvidence):
                observed(raw)
        with self.assertRaises(identity.MissingBootEvidence):
            observed(b'extra=1\0', str(uuid.UUID(int=2)))


class PianoEnvParsing(unittest.TestCase):
    def test_strips_export_prefix_and_quotes(self):
        import os
        with tempfile.TemporaryDirectory() as td:
            home = Path(td)
            cfg = home / '.config/piano'
            cfg.mkdir(parents=True)
            (cfg / 'env').write_text(
                '# comment\n'
                'export PIANO_BACKUP_DIR="/tmp/backups"\n'
                "PIANO_SERIAL='abc123'\n"
                'export   PIANO_MAINT_HOST = 192.0.2.2 \n',
                encoding='utf-8',
            )
            old_home = os.environ.get('HOME')
            old_bkp = os.environ.pop('PIANO_BACKUP_DIR', None)
            old_ser = os.environ.pop('PIANO_SERIAL', None)
            old_host = os.environ.pop('PIANO_MAINT_HOST', None)
            try:
                os.environ['HOME'] = td
                got = maint.Session.piano_env()
                self.assertEqual(got.get('PIANO_BACKUP_DIR'), '/tmp/backups')
                self.assertEqual(got.get('PIANO_SERIAL'), 'abc123')
                self.assertEqual(got.get('PIANO_MAINT_HOST'), '192.0.2.2')
            finally:
                if old_home is None:
                    os.environ.pop('HOME', None)
                else:
                    os.environ['HOME'] = old_home
                for k, v in (('PIANO_BACKUP_DIR', old_bkp), ('PIANO_SERIAL', old_ser), ('PIANO_MAINT_HOST', old_host)):
                    if v is not None:
                        os.environ[k] = v


if __name__ == '__main__':
    unittest.main()
