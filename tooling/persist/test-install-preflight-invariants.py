#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline regressions for install preflight, chunk verification and rollback."""

import base64
import contextlib
import hashlib
import importlib.util
import io
import json
import os
import plistlib
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import unittest
import uuid
import zlib
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

# The standalone commands and CI both keep generated files in temporary directories.
sys.dont_write_bytecode = True
import common


def load(name):
    spec = importlib.util.spec_from_file_location(name, Path(__file__).with_name(name + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


maint = load('maint-session')
gpt = load('build-gpt')
chunks = load('fetch-chunks')
fixtures = load('test-persist')
B = common.LBA
PROTECTED = ('userdata', 'super', 'metadata', 'boot_b', 'vendor_boot_b', 'init_boot_b', 'xbl', 'abl',
             'tz', 'hyp', 'vbmeta', 'dtbo', 'persist')
GPT_REGIONS = ((0, 'lun0-gpt-primary', 'gpt-head.bin'), (maint.TAIL_LBA, 'lun0-gpt-backup', 'gpt-tail.bin'))
HOST_POPEN = subprocess.Popen
FAT_TOOLS = {name: shutil.which(name) for name in ('mformat', 'mcopy')}


def sha(data):
    return hashlib.sha256(data).hexdigest()


def flip(data):
    return bytes([data[0] ^ 1]) + data[1:]


def original_gpt():
    entries = bytearray(4 * B)
    partitions = [(i, name, 10 + i * 10, 19 + i * 10) for i, name in enumerate(PROTECTED)]
    partitions += [(common.ROOTFS_INDEX, 'linux_rootfs', common.ROOTFS_FIRST, common.ROOTFS_LAST),
                   (common.DATA_INDEX, 'linux_data', common.DATA_FIRST, common.DATA_LAST)]
    for index, name, first, last in partitions:
        offset = index * gpt.ENTRY
        struct.pack_into('<16s16sQQQ', entries, offset, uuid.UUID(int=1).bytes_le, uuid.UUID(int=index + 2).bytes_le,
                         first, last, 0)
        encoded = name.encode('utf-16le')
        entries[offset + 56:offset + 56 + len(encoded)] = encoded
    end = common.LUN0_BLOCKS - 1

    def header(current, alternate, table):
        block = bytearray(B)
        struct.pack_into('<8sIIIIQQQQ16sQIII', block, 0, b'EFI PART', 0x10000, 92, 0, 0, current, alternate,
                         6, common.DATA_LAST, uuid.UUID(int=99).bytes_le, table, 64, gpt.ENTRY,
                         zlib.crc32(entries[:64 * gpt.ENTRY]))
        struct.pack_into('<I', block, 16, gpt.header_crc(block, 92))
        return block

    mbr = bytearray(B)
    mbr[510:512] = b'\x55\xaa'
    return bytes(mbr + header(1, end, 2) + entries), bytes(entries + header(end, 1, end - 4))


class OfflineTest(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.start(mock.patch.object(socket, 'socket', side_effect=AssertionError('unexpected socket')))
        self.start(mock.patch.object(subprocess, 'Popen', side_effect=AssertionError('unexpected subprocess')))

    def start(self, patcher):
        value = patcher.start()
        self.addCleanup(patcher.stop)
        return value

    def host_popen(self, argv, *args, **kwargs):
        self.assertIn(argv[0], FAT_TOOLS, f'unexpected subprocess {argv[0]}')
        if FAT_TOOLS[argv[0]] is None:
            self.skipTest('mtools required for the FAT fixture')
        return HOST_POPEN([FAT_TOOLS[argv[0]], *argv[1:]], *args, **kwargs)


class InstallPreflight(OfflineTest):
    def setUp(self):
        super().setUp()
        self.out = self.root / 'out'
        self.session = self.root / 'session'
        self.nas = self.root / 'backups' / 'test-set'
        for folder in (self.out, self.session, self.nas):
            folder.mkdir(parents=True)
        self.start(mock.patch.dict(os.environ, {'PATH': os.defpath, 'HOME': str(self.root),
                                                'PIANO_BACKUP_DIR': str(self.nas.parent),
                                                'PIANO_TEST_NO_REAL_DEVICE': '1'}, clear=True))
        self.start(mock.patch.object(maint, 'OUT', self.out))
        self.probe = self.start(mock.patch.object(maint.localnet, 'preflight', return_value=('allowed', 'fixture')))
        self.tablet = self.start(mock.patch.object(maint.Session, 't', side_effect=self.tablet_command))
        self.served_files = {}
        self.serve = self.start(mock.patch.object(maint.Session, 'serve', side_effect=self.served_files.update))
        self.job = self.start(mock.patch.object(maint.Session, 'job', side_effect=self.restore_region))
        self.readback = self.start(mock.patch.object(maint.Session, 'region_sha', side_effect=self.hash_region))
        self.start(mock.patch.object(maint.Session, 'shell', return_value='No problems found'))

        self.primary, self.backup = original_gpt()
        self.start(mock.patch.multiple(common, GPT_PRIMARY_SHA256=sha(self.primary), GPT_BACKUP_SHA256=sha(self.backup)))
        head, tail, _, _, guid, *_ = gpt.build_tables(self.primary, self.backup)
        self.record = {'esp_guid': str(guid)}
        self.state = {'backup_name': self.nas.name, 'gpt_state': 'old', 'backups': {}}
        self.media = {}
        self.bad_write = None
        for (lba, key, name), original, update in zip(GPT_REGIONS, (self.primary, self.backup), (head, tail)):
            path = self.root / f'disk-{lba}'
            path.write_bytes(original)
            self.media[lba] = path
            saved = self.nas / f'{key}.img'
            saved.write_bytes(original)
            self.state['backups'][key] = dict(file=saved.name, sha256=sha(original), bytes=len(original), verified=True,
                                              skip=lba, count=len(original) // B, bs=B)
            (self.out / name).write_bytes(update)
            self.record[name] = {'sha256': sha(update)}
        self.write_records()

    def write_records(self):
        (self.out / 'gpt.json').write_text(json.dumps(self.record))
        (self.session / 'state.json').write_text(json.dumps(self.state))

    def run_session(self, *args):
        self.served_files.clear()
        with mock.patch.object(sys, 'argv', ['maint-session.py', '--session', str(self.session), *args]), \
             contextlib.redirect_stdout(io.StringIO()) as output, contextlib.redirect_stderr(io.StringIO()) as errors:
            try:
                maint.main()
            except SystemExit as exc:
                return exc.code, output.getvalue() + errors.getvalue()
        return 0, output.getvalue() + errors.getvalue()

    def tablet_command(self, command, *args, **kwargs):
        if command == 'map':
            updated = common.sha(self.media[0]) == self.record['gpt-head.bin']['sha256']
            last = common.ROOTFS_NEW_LAST if updated else common.ROOTFS_LAST
            esp = f'sda37 {common.ESP_FIRST * 8} {common.ESP_BLOCKS * 8}' if updated else 'none'
            return dict(lun0='sda', lun0_block_size=str(B), lun0_bytes=str(maint.LUN0_BYTES), mounted='0', esp=esp,
                        linux_rootfs=f'sda35 {common.ROOTFS_FIRST * 8} {(last - common.ROOTFS_FIRST + 1) * 8}',
                        linux_data=f'sda36 {common.DATA_FIRST * 8} {(common.DATA_LAST - common.DATA_FIRST + 1) * 8}')
        if command == 'fetch':
            name, digest, _ = args
            self.assertEqual(common.sha(self.served_files[name]), digest)
            return {'fetched': f'{name} sha256={digest} bytes={self.served_files[name].stat().st_size}'}
        elif command == 'write':
            self.write_region(*args)
        elif command != 'rereadpt':
            self.fail(f'unexpected tablet command {command}')

    def restore_region(self, job, command, name, dev, lba, bs, port, *, timeout):
        self.assertEqual(command, 'restore')
        self.write_region(name, dev, lba, bs)

    def write_region(self, name, dev, lba, bs):
        self.assertEqual((dev, bs), ('sda', B))
        data = self.served_files[name].read_bytes()
        self.media[lba].write_bytes(flip(data) if name == self.bad_write else data)

    def hash_region(self, dev, lba, count, bs=B, name='hash'):
        self.assertEqual((dev, bs), ('sda', B))
        self.assertEqual(self.media[lba].stat().st_size, count * bs)
        return common.sha(self.media[lba])

    def assert_stopped(self, result, message):
        code, log = result
        self.assertEqual(code, 3, log)
        self.assertIn(message, log)
        self.assertNotIn('\ndone', log)
        return log

    def assert_before_write(self, result, message):
        log = self.assert_stopped(result, message)
        self.assertNotIn('  WRITE ', log)
        self.assertTrue(all(call.args == ('map',) for call in self.tablet.call_args_list))
        self.serve.assert_not_called()
        self.job.assert_not_called()
        self.assertEqual(self.media[0].read_bytes(), self.primary)
        self.assertEqual(self.media[maint.TAIL_LBA].read_bytes(), self.backup)

    def test_missing_backup_manifest(self):
        self.assert_before_write(self.run_session('--rootfs-backup-set', self.nas.name, 'rollback', 'rootfs-clear'),
                                 'no manifest.json in that set')

    def test_missing_gpt_backup_receipt(self):
        del self.state['backups']['lun0-gpt-primary']
        self.write_records()
        self.assert_before_write(self.run_session('gpt'), 'no verified NAS backup of lun0-gpt-primary')

    def test_backup_bytes_must_match_the_receipt(self):
        (self.nas / 'lun0-gpt-backup.img').write_bytes(flip(self.backup))
        self.assert_before_write(self.run_session('gpt'), 'lun0-gpt-backup.img still matches the verified size and SHA-256')

    def test_missing_or_corrupt_gpt_bins(self):
        for _, _, name in GPT_REGIONS:
            path = self.out / name
            data = path.read_bytes()
            with self.subTest(name=name, problem='missing'):
                path.unlink()
                self.assert_before_write(self.run_session('gpt'), f'{name} matches the permitted offline GPT update')
            with self.subTest(name=name, problem='same-length byte flip'):
                path.write_bytes(flip(data))
                self.assert_before_write(self.run_session('gpt'), f'{name} matches the permitted offline GPT update')
            path.write_bytes(data)

    def test_truncated_or_corrupt_digests(self):
        for _, key, name in GPT_REGIONS:
            for receipt, message in ((self.state['backups'][key], f'no verified NAS backup of {key}'),
                                     (self.record[name], f'{name} matches the permitted offline GPT update')):
                digest = receipt['sha256']
                for wrong in (digest[:-1], '!' + digest[1:], ('0' if digest[0] != '0' else '1') + digest[1:]):
                    with self.subTest(name=name, message=message, digest=wrong):
                        receipt['sha256'] = wrong
                        self.write_records()
                        self.assert_before_write(self.run_session('gpt'), message)
                receipt['sha256'] = digest

    def test_hold_blocks_mixed_write_session_before_contact(self):
        (self.out / 'HOLD').touch()
        self.assert_before_write(self.run_session('map', 'gpt'), 'HOLD')
        self.probe.assert_not_called()
        self.tablet.assert_not_called()

    def test_invalid_kc_in_fat_preflight_stops_entire_session(self):
        # Real FAT32 and Mach-O fixtures. Allow only the two local FAT construction tools.
        for problem in ('binary', 'alternate'):
            image = self.out / f'{problem}.img'
            self.addCleanup(image.unlink, missing_ok=True)
            with mock.patch.object(subprocess, 'Popen', self.host_popen):
                if problem == 'binary':
                    fixtures.make_test_esp(image, fmt=plistlib.FMT_BINARY)
                else:
                    fixtures.make_test_esp(image, extra_kernel=fixtures.kc_bytes(b'<?xml invalid'))
            common.write_json(image.with_suffix('.json'), dict(image=image.name, sha256=common.sha(image), default='macos-diag', seed={}))
            for stage in ('esp', 'esp-final', 'esp-delta'):
                with self.subTest(problem=problem, stage=stage):
                    self.assert_before_write(self.run_session('--esp', image.name, '--esp-final', image.name, 'gpt', stage),
                                             'bplist00' if problem == 'binary' else 'invalid XML plist')
        self.probe.assert_not_called()
        self.tablet.assert_not_called()
        self.readback.assert_not_called()

    def test_delta_refuses_corrupt_or_missing_rollback_before_contact(self):
        old, new = (self.out / n for n in ('old.img', 'new.img'))
        with mock.patch.object(subprocess, 'Popen', self.host_popen):
            fixtures.make_test_esp(old, fmt=plistlib.FMT_BINARY)
            fixtures.make_test_esp(new)
        for image in (old, new):
            common.write_json(image.with_suffix('.json'), dict(image=image.name, sha256=common.sha(image), default='macos-diag', seed={}))
        common.write_json(self.out / 'installed.json', json.loads(old.with_suffix('.json').read_text()))
        for problem in ('bplist00', 'No such file'):
            with self.subTest(problem=problem):
                self.assert_before_write(self.run_session('--esp', new.name, 'map', 'esp-delta'), problem)
            old.unlink(missing_ok=True)
        self.probe.assert_not_called()
        self.tablet.assert_not_called()

    def test_esp_publication_requires_both_exact_hashes(self):
        record = {'image': 'test.img', 'sha256': 'a' * 64, 'seed': {}}
        session = maint.Session.__new__(maint.Session)
        session.layout = maint.unit_profile.pad1_layout()
        session.execute, session.sim = True, {}
        session.log, session.save_esp = mock.Mock(), mock.Mock()
        session.region_sha = mock.Mock()
        ledger = self.out / 'installed.json'
        ledger.write_text('previous')
        for got in (('a' * 64, 'a' * 63), ('b' * 64, 'a' * 64), (None, 'a' * 64)):
            session.region_sha.side_effect = got
            with self.assertRaisesRegex(maint.Stop, 'ESP read back'):
                maint.verify_esp_write(session, record, 'sda', 'sda37')
            self.assertEqual(ledger.read_text(), 'previous')
            session.save_esp.assert_not_called()
        session.region_sha.side_effect = ('a' * 64, 'a' * 64)
        maint.verify_esp_write(session, record, 'sda', 'sda37')
        self.assertEqual(json.loads(ledger.read_text())['sha256'], 'a' * 64)
        session.save_esp.assert_called_once_with('test.img', 'a' * 64)

    def test_gpt_install_succeeds_with_valid_inputs_and_no_hold(self):
        code, log = self.run_session('gpt')
        self.assertEqual(code, 0, log)
        self.assertIn('\ndone', log)
        self.assertEqual(json.loads((self.session / 'state.json').read_text())['gpt_state'], 'new')
        for lba, _, name in GPT_REGIONS:
            self.assertEqual(self.media[lba].read_bytes(), (self.out / name).read_bytes())

    def test_android_partitions_are_excluded_from_selectable_write_targets(self):
        image = self.root / 'root.img'
        image.write_bytes(bytes(B))
        for name in (*PROTECTED, 'any_future_partition_b'):
            with self.subTest(partition=name):
                args = SimpleNamespace(root_part=name, root_image=str(image), root_sha256=common.sha(image))
                session = maint.Session.__new__(maint.Session)
                session.layout = maint.unit_profile.pad1_layout()
                session.a, session.execute, session.state = args, True, {}
                session.save = mock.Mock()
                with self.assertRaisesRegex(maint.Stop, 'the partitions macOS owns'):
                    maint.linux_data_root(session)
                with self.assertRaisesRegex(maint.Stop, 'not one that tablet.sh map reports'):
                    maint.part_geometry(session, name)
        self.serve.assert_not_called()
        self.job.assert_not_called()

    def test_failed_install_and_failed_restore_readbacks_stop_the_session(self):
        self.bad_write = 'gpt-tail.bin'
        log = self.assert_stopped(self.run_session('gpt', 'check'), 'STOPPED: backup GPT read back')
        self.assertIn('rollback: maint-session.py rollback gpt', log)
        self.assertNotIn('-- step check:', log)
        self.assertEqual(self.media[0].read_bytes(), self.primary)
        self.assertNotEqual(self.media[maint.TAIL_LBA].read_bytes(), self.backup)

        # A held install must still allow the operator to restore the verified backups.
        (self.out / 'HOLD').touch()
        state_path = self.session / 'state.json'
        state = json.loads(state_path.read_text())
        self.assertEqual(state['gpt_state'], 'old')
        state['gpt_state'] = 'new'  # A rollback of an earlier install must not record "old" on failure.
        state_path.write_text(json.dumps(state))
        self.bad_write = 'lun0-gpt-backup.img'
        self.job.reset_mock()
        self.assert_stopped(self.run_session('rollback', 'gpt'), 'STOPPED: lun0-gpt-backup restored: read back')
        self.assertEqual([call.args[0] for call in self.job.call_args_list], ['restore-lun0-gpt-backup'])
        self.assertEqual(json.loads(state_path.read_text())['gpt_state'], 'new')

        self.bad_write = None
        self.readback.reset_mock()
        code, log = self.run_session('rollback', 'gpt')
        self.assertEqual(code, 0, log)
        self.assertIn('\ndone', log)
        self.assertEqual(self.readback.call_args_list, [mock.call('sda', maint.TAIL_LBA, 5, B, name='check-lun0-gpt-backup'),
                                                       mock.call('sda', 0, 6, B, name='check-lun0-gpt-primary')])
        self.assertEqual(self.media[0].read_bytes(), self.primary)
        self.assertEqual(self.media[maint.TAIL_LBA].read_bytes(), self.backup)
        self.assertEqual(json.loads(state_path.read_text())['gpt_state'], 'old')


class ChunkVerification(OfflineTest):
    def setUp(self):
        super().setUp()
        self.first = b'A' * chunks.CHUNK_SIZE
        self.last = b'the final short chunk'
        self.payload = self.first + self.last
        self.digest = sha(self.payload)
        self.destination = self.root / 'received'
        self.part = self.root / 'received.part'
        self.receipt = self.root / 'received.part.resume'
        self.remote = self.start(mock.patch.object(chunks, 'remote'))
        self.start(mock.patch.object(chunks.time, 'sleep'))
        for stream in ('stdout', 'stderr'):
            self.start(mock.patch.object(sys, stream, io.StringIO()))

    @staticmethod
    def frame(index, data, digest=None):
        return f'CHUNK {index} {digest or sha(data)}\n'.encode() + base64.b64encode(data) + f'\nEND {index}\n'.encode()

    def fetch(self, *frames, digest=None):
        self.remote.side_effect = [f'FILE {len(self.payload)} {self.digest}\n'.encode(), *frames]
        chunks.fetch('fixture', 'source', self.destination, self.digest if digest is None else digest, 1)

    def test_truncated_flipped_reordered_and_duplicate_chunks_are_retried(self):
        first = self.frame(0, self.first)
        last = self.frame(1, self.last)
        self.fetch(self.frame(0, self.first[:-1]), self.frame(0, flip(self.first), sha(self.first)), last, first, first, last)
        requests = [call.args[2][-1] for call in self.remote.call_args_list if call.args[1] == chunks.READ_CHUNK]
        self.assertEqual(requests, [0, 0, 0, 0, 1, 1])
        self.assertEqual(self.destination.read_bytes(), self.payload)
        self.assertEqual(common.sha(self.destination), self.digest)
        self.assertFalse(self.part.exists())
        self.assertFalse(self.receipt.exists())

    def test_retry_exhaustion_preserves_destination_and_verified_prefix(self):
        self.destination.write_bytes(b'existing backup')
        first = self.frame(0, self.first)
        bad = self.frame(1, flip(self.last), sha(self.last))
        with self.assertRaisesRegex(chunks.FetchError, 'chunk 1 retry/deadline exhausted'):
            self.fetch(first, *([bad] * chunks.ATTEMPTS))
        self.assertEqual(self.remote.call_count, chunks.ATTEMPTS + 2)
        self.assertEqual(self.destination.read_bytes(), b'existing backup')
        self.assertEqual(self.part.read_bytes(), self.first)
        state = json.loads(self.receipt.read_text())
        self.assertEqual((state['offset'], state['prefix_sha']), (len(self.first), sha(self.first)))
        self.fetch(self.frame(1, self.last))
        self.assertEqual(common.sha(self.destination), self.digest)

    def test_expected_backup_hash_requires_an_exact_match(self):
        for digest in (self.digest[:-1], sha(flip(self.payload))):
            with self.subTest(digest=digest), self.assertRaisesRegex(chunks.FetchError, 'differs from the backup receipt'):
                self.fetch(digest=digest)
            self.assertFalse(self.part.exists())
            self.assertFalse(self.destination.exists())

    def test_matching_chunk_hashes_cannot_replace_the_whole_file_hash(self):
        with self.assertRaisesRegex(chunks.FetchError, 'complete received SHA-256 differs'):
            self.fetch(self.frame(0, self.first), self.frame(1, flip(self.last)))
        self.assertFalse(self.destination.exists())

    def test_cache_free_readback_cannot_publish_corrupt_bytes(self):
        real_fcntl = chunks.fcntl.fcntl

        def corrupt_before_readback(fd, command, value):
            self.assertEqual((command, value), (chunks.F_NOCACHE, 1))
            self.assertEqual(self.part.read_bytes(), self.payload)
            self.part.write_bytes(flip(self.payload))
            return real_fcntl(fd, command, value)

        with mock.patch.object(chunks.fcntl, 'fcntl', side_effect=corrupt_before_readback):
            with self.assertRaisesRegex(chunks.FetchError, 'cache-free SSD SHA-256 differs'):
                self.fetch(self.frame(0, self.first), self.frame(1, self.last))
        self.assertFalse(self.destination.exists())


class MaintenanceLink(OfflineTest):
    def setUp(self):
        super().setUp()
        self.session = maint.Session.__new__(maint.Session)
        self.session.layout = maint.unit_profile.pad1_layout()
        self.session.execute = True
        self.session.a = SimpleNamespace(http_port=8000)
        self.session.log, self.session.serve = mock.Mock(), mock.Mock()
        self.session.t = mock.Mock()
        self.start(mock.patch.object(maint.time, 'sleep'))

    def test_esp_receive_preserves_backup_created_after_existence_check(self):
        nas = self.root / 'nas'
        nas.mkdir()
        path = nas / f'{maint.ESP_BACKUP}.img'
        payload = b'A' * B
        evidence = b'interrupted backup from another session'
        server, connection = mock.Mock(), mock.Mock()
        connection.recv.return_value = payload

        def accept():
            path.write_bytes(evidence)
            return connection, None

        server.accept.side_effect = accept
        self.session.dir = self.root
        self.session.state = {}
        self.session.state_path = self.root / 'state.json'
        self.session.a.nc_port = 9000
        self.session.nas = mock.Mock(return_value=(nas, nas.name))
        self.session.host_ip = mock.Mock(return_value='127.0.0.1')
        self.session.region_sha = mock.Mock(return_value=sha(payload))
        self.session.sha_nocache = common.sha
        with mock.patch.object(socket, 'create_server', return_value=server):
            with self.assertRaisesRegex(maint.Stop, 'backup destination already exists'):
                self.session.backup(maint.ESP_BACKUP, 'sda', common.ESP_FIRST, 1, B, 'ESP')
        self.assertEqual(path.read_bytes(), evidence)
        self.assertEqual(list(nas.iterdir()), [path])
        self.assertFalse(self.session.state_path.exists())
        connection.recv.assert_not_called()
        connection.close.assert_called_once()
        server.close.assert_called_once()

    def test_fetch_retries_transport_and_requires_exact_acknowledgment(self):
        image = self.root / 'new.img'
        image.write_bytes(b'x')
        digest = common.sha(image)
        self.session.t.side_effect = (maint.Stop('tablet: wget new.img'), maint.LinkDrop('connection dropped'),
                                      {'fetched': f'new.img sha256={digest} bytes=1'})
        self.session.fetch(image.name, image, digest)
        self.assertEqual(self.session.t.call_count, 3)
        self.session.t.reset_mock()
        self.session.t.side_effect = [dict(fetched=f'new.img sha256={digest} bytes=0')]
        with self.assertRaisesRegex(maint.Stop, 'exact download size and SHA-256'):
            self.session.fetch(image.name, image, digest)
        self.assertEqual(self.session.t.call_count, 1)

    def test_write_launch_is_never_replayed_and_poll_reconnects(self):
        self.session.t.side_effect = maint.LinkDrop('connection dropped')
        with self.assertRaises(maint.LinkDrop):
            self.session.job('esp-write', 'write', 'new.img', 'sda37', 0, maint.MiB)
        self.session.t.assert_called_once()
        self.session.t.reset_mock()
        self.session.t.side_effect = (dict(started='esp-write'), maint.LinkDrop('connection dropped'), dict(rc='0'))
        self.session.job('esp-write', 'write', 'new.img', 'sda37', 0, maint.MiB)
        self.assertEqual([call.args[0] for call in self.session.t.call_args_list], ['job', 'job-status', 'job-status'])


if __name__ == '__main__':
    unittest.main()
