#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Host test of payload_update.py (ADOPTION-BACKLOG #8, OP2-7): pack/verify/apply-image of a payload-only ESP update
against synthetic FAT32 ESP images and synthetic build records. Everything here is synthetic: synthetic seed
identities, synthetic 8-hex serials (deadbeef), no device, no real Apple payloads.

  python3 -m unittest tooling/persist/test_payload_update.py
"""
import contextlib
import copy
import io
import json
import shutil
import struct
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import common  # noqa: E402
import payload_update as pu  # noqa: E402

SERIAL = 'deadbeef'                     # synthetic unit serial, never a real one
OTHER_SERIAL = 'feedface'               # synthetic, too
WINDOW_MIB = 512                        # the target's proven DarwinBoot window
BIG_WINDOW_MIB = 1024                   # a window the target cannot honor without a bigger FD bound
SINGLE_POOL_ARGS = ('native-ufs-pool-only=1 native-ufs-root=1 data-store-part=linux_data data-store-lba=100 '
                    'data-persist=2').split()
PHASE_A_ARGS = ('native-ufs-root=1 native-ufs-root-part=macos_root data-store-part=macos_data '
                'data-persist=2').split()
KC_BASE = b'kernel-collection-base-payload: ' + bytes(range(256)) * 16
KC_NEW = b'kernel-collection-new-payload: ' + bytes(range(255, -1, -1)) * 16
TRUST_BASE, TRUST_NEW = b'trust-cache-base', b'trust-cache-new-v2'
FIRMWARE = b'{"preset": "stock", "gain": 5}'


def menu_toml(args, default='main'):
    return (f'[boot]\ndefault = "{default}"\ntimeout = 3\n\n[[entry]]\nid = "main"\ntitle = "UniXNU"\n'
            f'type = "xnu"\npath = "Payloads/kernel.macho"\nargs = "{" ".join(args)}"\n').encode()


def seed_blob(pages=16, fill=b's'):
    """A synthetic packed Data seed (DBRDISK1, one extent): its identity is common.seed_info's."""
    size = pages * 4096
    return b'DBRDISK1' + struct.pack('<IIQQQQ', 1, 4096, size, 1, 0, size) + (fill * 4096 + bytes(4096)) * (pages // 2)


def adt_blob(window_bytes):
    """A minimal ADT: a root and /chosen with darwinboot-memory-size (the only property payload_update reads)."""

    def node(props, children=()):
        out = struct.pack('<II', len(props), len(children))
        for name, value in props:
            out += name.encode().ljust(32, b'\0') + struct.pack('<I', len(value)) + value + b'\0' * (-len(value) % 4)
        for child in children:
            out += child
        return out

    chosen = node([('name', b'chosen\0'), ('darwinboot-memory-size', struct.pack('<Q', window_bytes))])
    return node([('name', b'\0')], [chosen])


def make_esp(path, *, label=b'UXNU-ESP   '):
    """A blank but valid FAT32 image (4 KiB sectors, one sector per cluster, >= 65525 clusters as EDK2 requires)."""
    sector, spc, reserved, nfats = 4096, 1, 8, 2
    clusters = 65530
    fat_len = -(-((clusters + 2) * 4) // sector)
    total = reserved + nfats * fat_len + clusters
    data = bytearray(total * sector)
    bs = bytearray(sector)
    struct.pack_into('<HBHBHHBHHHIIIHHIHH', bs, 11, sector, spc, reserved, nfats, 0, 0, 0xf8, 0, 32, 64, 0, total,
                     fat_len, 0, 0, 2, 1, 0)
    bs[510:512] = b'\x55\xaa'
    bs[71:82] = label
    data[0:sector] = bs
    info = bytearray(sector)
    info[0:4], info[484:488], info[508:512] = b'RRaA', b'rrAa', b'\x00\x00\x55\xaa'
    data[sector:2 * sector] = info
    for copy in range(nfats):
        offset = (reserved + copy * fat_len) * sector
        struct.pack_into('<III', data, offset, 0x0ffffff8, 0x0fffffff, 0x0fffffff)   # FAT[2]: the root dir, EOC
    Path(path).write_bytes(data)
    return path


def base_esp(path, seed, args=SINGLE_POOL_ARGS):
    """The synthetic installed ESP: the boot menu, kernel payload trio, Data seed, firmware, Ubuntu and maint files."""
    make_esp(path)
    image = pu.Fat32Image(path)
    image.replace_file('EFI/UniXNU/unixnu.toml', menu_toml(args))
    image.replace_file('EFI/UniXNU/Payloads/kernel.macho', KC_BASE)
    image.replace_file('EFI/UniXNU/Payloads/kernel.macho.adt', adt_blob(WINDOW_MIB * pu.MIB))
    image.replace_file('EFI/UniXNU/Payloads/kernel.macho.trustcache', TRUST_BASE)
    image.replace_file('EFI/UniXNU/Payloads/scratch-data.img', seed)
    image.replace_file('EFI/UniXNU/firmware/piano-audio.json', FIRMWARE)
    image.replace_file('EFI/Ubuntu/grubx64.efi', b'GRUB-BASE')
    image.replace_file('EFI/UniXNU/maint/maint', b'MAINT-BASE')
    image.flush()
    fat = common.fat32_read(path)
    assert not fat['problems'], fat['problems']
    return path


def installed_record(tmp, esp, seed_identity, args=SINGLE_POOL_ARGS, *, files_private=(), fd_window=None,
                     hw_serial=SERIAL, panel='boe', image_name='base-esp.img'):
    """A synthetic build record in build-esp.py's shape (files map, seed, cmdlines, optional fd)."""
    files = {name: pu.file_sha256(data) for name, data in common.fat32_read(esp)['files'].items()}
    for name in files_private:
        files = {**{k: ('private' if k == name else v) for k, v in files.items()}}
    record = {'image': image_name, 'bytes': esp.stat().st_size, 'sha256': common.sha(esp),
              'files': files, 'seed': {'identity_sha256': seed_identity}, 'panel': panel, 'hw_serial': hw_serial,
              'default': 'main', 'cmdlines': {'main': ' '.join(args)}}
    if fd_window:
        record['fd'] = {'ram_window': fd_window}
    path = tmp / 'base-esp.json'
    common.write_json(path, record)
    return path


class Fixture(unittest.TestCase):
    """One synthetic installed ESP and one valid update bundle, shared by the refusal tests."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='payload-update-test-'))
        cls.seed = seed_blob()
        cls.seed_identity = common.seed_info(cls.seed)['identity_sha256']
        base_esp(cls.tmp / 'base-esp.img', cls.seed)
        cls.esp = cls.tmp / 'base-esp.img'
        cls.record = installed_record(cls.tmp, cls.esp, cls.seed_identity)
        cls.inputs = cls.tmp / 'inputs'
        cls.inputs.mkdir()
        cls.new_adt = adt_blob(WINDOW_MIB * pu.MIB)
        for name, data in (('kernel.macho', KC_NEW), ('kernel.macho.adt', cls.new_adt),
                           ('kernel.macho.trustcache', TRUST_NEW)):
            (cls.inputs / name).write_bytes(data)
        cls.bundle = cls.pack(cls.tmp / 'bundle', allow_new=False)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    @classmethod
    def pack(cls, out, *, payloads=None, compat=None, rollback_base='ESP', allow_new=False, version='2026.12.02-1'):
        payloads = payloads if payloads is not None else {
            'EFI/UniXNU/Payloads/kernel.macho': cls.inputs / 'kernel.macho',
            'EFI/UniXNU/Payloads/kernel.macho.adt': cls.inputs / 'kernel.macho.adt',
            'EFI/UniXNU/Payloads/kernel.macho.trustcache': cls.inputs / 'kernel.macho.trustcache'}
        compat = {'seed_sha256': cls.seed_identity, 'panel': 'boe', 'layout_kind': 'single-pool',
                  'hw_serial': SERIAL, **(compat or {})}
        base = cls.esp if rollback_base == 'ESP' else rollback_base
        return pu.pack_bundle(payloads, out=out, version=version, compat=compat, rollback_base=base,
                              allow_new=allow_new)

    @classmethod
    def manifest_patch(cls, bundle, patch, out):
        """A copy of BUNDLE whose manifest.json is patched (for refusal tests)."""
        manifest = json.loads((Path(bundle) / pu.MANIFEST_NAME).read_text())
        deep = copy.deepcopy(manifest)
        patch(deep)
        shutil.rmtree(out, ignore_errors=True)
        shutil.copytree(bundle, out)
        (Path(out) / pu.MANIFEST_NAME).write_text(json.dumps(deep, indent=2) + '\n')
        return out

    def refuse(self, callable_, *fragment):
        """The call must raise Refused and the message must name each fragment (lower-cased in the message)."""
        with self.assertRaises(pu.Refused) as caught:
            callable_()
        for piece in fragment:
            self.assertIn(piece, str(caught.exception).lower(), f'expected refusal to mention {piece!r}:\n'
                          f'{caught.exception}')
        return str(caught.exception)

    @staticmethod
    def changed_paths(report):
        return {change['path'] for change in report['changed']}

    @staticmethod
    def expected_delta():
        return (len(KC_NEW) - len(KC_BASE)) + (len(TRUST_NEW) - len(TRUST_BASE))


class TestPackAndVerify(Fixture):
    def test_pack_writes_manifest_and_payload(self):
        manifest = json.loads((self.bundle / pu.MANIFEST_NAME).read_text())
        self.assertEqual(set(manifest), set(pu.MANIFEST_KEYS))
        self.assertEqual({entry['path'] for entry in manifest['files']}, {
            'EFI/UniXNU/Payloads/kernel.macho', 'EFI/UniXNU/Payloads/kernel.macho.adt',
            'EFI/UniXNU/Payloads/kernel.macho.trustcache'})
        self.assertEqual(manifest['compatibility']['ram_window_mib'], WINDOW_MIB)          # read from the bundle ADT
        self.assertEqual(manifest['compatibility']['min_darwinboot_window_mib'], WINDOW_MIB)
        self.assertEqual(set(manifest['rollback_expect']), {entry['path'] for entry in manifest['files']})

    def test_verify_against_image_passes(self):
        report = pu.verify_bundle(self.bundle, esp=self.esp, panel='boe', hw_serial=SERIAL)
        self.assertEqual(self.changed_paths(report), {'EFI/UniXNU/Payloads/kernel.macho',
                                                      'EFI/UniXNU/Payloads/kernel.macho.trustcache'})
        # the ADT content is identical, so only two files change
        self.assertEqual(report['delta'], self.expected_delta())

    def test_verify_against_record_passes(self):
        report = pu.verify_bundle(self.bundle, record=self.record, panel='boe', hw_serial=SERIAL)
        self.assertEqual(report['delta'], self.expected_delta())

    def test_verify_record_also_checks_its_image(self):
        report = pu.verify_bundle(self.bundle, record=self.record)          # image beside the record is checked too
        self.assertTrue(report['changed'])

    def test_missing_bundle_refused(self):
        self.refuse(lambda: pu.verify_bundle(self.tmp / 'no-such-bundle', esp=self.esp), 'no bundle manifest')

    def test_invalid_manifest_json_refused(self):
        bad = self.tmp / 'bad-json'
        shutil.rmtree(bad, ignore_errors=True)
        shutil.copytree(self.bundle, bad)
        (bad / pu.MANIFEST_NAME).write_text('{not json')
        self.refuse(lambda: pu.verify_bundle(bad, esp=self.esp), 'invalid json')

    def test_unknown_manifest_key_refused(self):
        patched = self.manifest_patch(self.bundle, lambda m: m.update(surprise=1), self.tmp / 'b-unknown')
        self.refuse(lambda: pu.verify_bundle(patched, esp=self.esp, panel='boe'), 'keys must be exactly')

    def test_extra_payload_file_refused(self):
        extra = self.tmp / 'b-extra'
        shutil.rmtree(extra, ignore_errors=True)
        shutil.copytree(self.bundle, extra)
        target = extra / 'payload/EFI/UniXNU/Payloads/kernel.macho.gpuaddon'
        target.parent.mkdir(parents=True, exist_ok=True)
        target.write_bytes(b'addon')
        self.refuse(lambda: pu.verify_bundle(extra, esp=self.esp, panel='boe'), 'kernel.macho.gpuaddon')

    def test_tampered_payload_refused(self):
        tampered = self.tmp / 'b-tamper'
        shutil.rmtree(tampered, ignore_errors=True)
        shutil.copytree(self.bundle, tampered)
        target = tampered / 'payload/EFI/UniXNU/Payloads/kernel.macho'
        target.write_bytes(b'\x00' + target.read_bytes()[1:])
        self.refuse(lambda: pu.verify_bundle(tampered, esp=self.esp, panel='boe', hw_serial=SERIAL),
                    'sha-256 does not match')

    def test_manifest_rollback_expect_is_strict_about_the_base(self):
        with self.assertRaises(pu.Refused) as caught:
            pu.pack_bundle({'EFI/UniXNU/Payloads/kernel.macho': self.inputs / 'kernel.macho'},
                           out=self.tmp / 'b-nobase', version='v', compat={'seed_sha256': self.seed_identity},
                           rollback_base=None)
        self.assertIn('rollback-base', str(caught.exception))


class TestRollbackExpectStrict(Fixture):
    """The weekly-review P1 #6 regression: validation once accepted a rollback_expect that did not cover every
    payload, so verification never checked those files' old hashes and a bundle could overwrite them on an
    incompatible base."""

    def patched(self, name, patch):
        return self.manifest_patch(self.bundle, lambda m: patch(m['rollback_expect']), self.tmp / name)

    def test_missing_entry_refused(self):
        """One payload without its rollback expectation: refused (it would be overwritten unchecked)."""
        patched = self.patched('b-rb-missing', lambda rb: rb.pop('EFI/UniXNU/Payloads/kernel.macho'))
        self.refuse(lambda: pu.verify_bundle(patched, esp=self.esp, panel='boe', hw_serial=SERIAL),
                    'exactly one case-normalized entry', 'missing')

    def test_empty_refused(self):
        """An empty rollback_expect with replacement payloads: refused, never a free pass."""
        patched = self.patched('b-rb-empty', lambda rb: rb.clear())
        self.refuse(lambda: pu.verify_bundle(patched, esp=self.esp, panel='boe', hw_serial=SERIAL),
                    'exactly one case-normalized entry', 'missing')

    def test_duplicate_case_variant_refused(self):
        """The same payload named twice through letter case: refused."""
        patched = self.patched('b-rb-dup', lambda rb: rb.update(
            {'EFI/UniXNU/payloads/kernel.macho': rb['EFI/UniXNU/Payloads/kernel.macho']}))
        self.refuse(lambda: pu.verify_bundle(patched, esp=self.esp, panel='boe', hw_serial=SERIAL), 'twice')

    def test_unrelated_entry_refused(self):
        """An expectation for a file the bundle does not replace: refused."""
        patched = self.patched('b-rb-extra', lambda rb: rb.update({'EFI/UniXNU/Payloads/unrelated.bin': '0' * 64}))
        self.refuse(lambda: pu.verify_bundle(patched, esp=self.esp, panel='boe', hw_serial=SERIAL), 'unrelated')

    def test_case_normalized_covering_set_passes(self):
        """One entry per payload, one path spelled in another letter case: accepted (case-normalized match)."""
        patched = self.manifest_patch(self.bundle, lambda m: m['rollback_expect'].update(
            {'EFI/UniXNU/payloads/kernel.macho.adt': m['rollback_expect'].pop('EFI/UniXNU/Payloads/kernel.macho.adt')}),
            self.tmp / 'b-rb-case')
        report = pu.verify_bundle(patched, esp=self.esp, panel='boe', hw_serial=SERIAL)
        self.assertTrue(report['changed'])


class TestCompatibilityRefusals(Fixture):
    def test_seed_mismatch_refused(self):
        patched = self.manifest_patch(self.bundle, lambda m: m['compatibility'].update(
            seed_sha256='0' * 64), self.tmp / 'b-seed')
        self.refuse(lambda: pu.verify_bundle(patched, esp=self.esp, panel='boe'), 'seed mismatch')

    def test_panel_mismatch_refused(self):
        self.refuse(lambda: pu.verify_bundle(self.bundle, esp=self.esp, panel='csot'), 'panel mismatch')
        self.refuse(lambda: pu.verify_bundle(self.bundle, esp=self.esp), 'cannot establish the target panel')

    def test_hw_serial_refused(self):
        self.refuse(lambda: pu.verify_bundle(self.bundle, esp=self.esp, panel='boe', hw_serial=OTHER_SERIAL),
                    'hardware serial mismatch')
        self.refuse(lambda: pu.verify_bundle(self.bundle, esp=self.esp, panel='boe'),
                    'pass --hw-serial or --installed-record')

    def test_window_overflow_refused_without_fd_evidence(self):
        """The payload asks for 1 GiB; the target's own ADT proves only 512 MiB and no record raises the FD bound."""
        overflow_adt = self.tmp / 'overflow.adt'
        overflow_adt.write_bytes(adt_blob(BIG_WINDOW_MIB * pu.MIB))
        bundle = self.pack(self.tmp / 'b-overflow', payloads={
            'EFI/UniXNU/Payloads/kernel.macho': self.inputs / 'kernel.macho',
            'EFI/UniXNU/Payloads/kernel.macho.adt': overflow_adt})
        self.refuse(lambda: pu.verify_bundle(bundle, esp=self.esp, panel='boe'), 'darwinboot window overflow')

    def test_record_fd_bound_can_authorize_a_bigger_window(self):
        bundle = self.pack(self.tmp / 'b-overflow-fd', payloads={
            'EFI/UniXNU/Payloads/kernel.macho': self.inputs / 'kernel.macho'},
            compat={'ram_window_mib': BIG_WINDOW_MIB, 'min_darwinboot_window_mib': BIG_WINDOW_MIB})
        big_fd = installed_record(self.tmp, self.esp, self.seed_identity, fd_window=BIG_WINDOW_MIB * pu.MIB)
        report = pu.verify_bundle(bundle, record=big_fd)      # the record proves the FD honors 1 GiB: allowed
        self.assertTrue(report['changed'])

    def test_min_window_bound_overflow_refused_even_with_fd(self):
        tall = self.tmp / 'b-min-window'
        patched = self.manifest_patch(self.bundle, lambda m: m['compatibility'].update(
            min_darwinboot_window_mib=BIG_WINDOW_MIB * 2), tall)
        big_fd = installed_record(self.tmp, self.esp, self.seed_identity, fd_window=BIG_WINDOW_MIB * pu.MIB)
        self.refuse(lambda: pu.verify_bundle(patched, record=big_fd), 'darwinboot window overflow')

    def test_layout_mismatch_refused(self):
        patched = self.manifest_patch(self.bundle, lambda m: m['compatibility'].update(
            layout_kind='phase-a'), self.tmp / 'b-layout')
        self.refuse(lambda: pu.verify_bundle(patched, esp=self.esp, panel='boe'), 'layout mismatch')

    def test_layout_from_record(self):
        phase_a_record = installed_record(self.tmp, self.esp, self.seed_identity, args=PHASE_A_ARGS,
                                          image_name='missing.img')
        self.refuse(lambda: pu.verify_bundle(self.bundle, record=phase_a_record), 'layout mismatch')

    def test_rollback_mismatch_refused(self):
        """A target whose kernel.macho differs from the update's base must be refused before anything is written."""
        other = self.tmp / 'other-esp.img'
        base_esp(other, self.seed)
        image = pu.Fat32Image(other)
        image.replace_file('EFI/UniXNU/Payloads/kernel.macho', KC_BASE + b'-patched')
        image.flush()
        self.refuse(lambda: pu.verify_bundle(self.bundle, esp=other, panel='boe', hw_serial=SERIAL),
                    'rollback_expect', 'kernel.macho')

    def test_rollback_new_file_must_not_exist(self):
        with_gpuaddon = self.tmp / 'gpuaddon-esp.img'
        shutil.copyfile(self.esp, with_gpuaddon)
        image = pu.Fat32Image(with_gpuaddon)
        image.replace_file('EFI/UniXNU/Payloads/kernel.macho.gpuaddon', b'addon-old')
        image.flush()
        with_new = self.pack(self.tmp / 'b-new', payloads={
            'EFI/UniXNU/Payloads/kernel.macho.gpuaddon': self.inputs / 'kernel.macho.trustcache'}, allow_new=True,
            compat={'ram_window_mib': WINDOW_MIB, 'min_darwinboot_window_mib': WINDOW_MIB})
        manifest = json.loads((with_new / pu.MANIFEST_NAME).read_text())
        self.assertIsNone(manifest['rollback_expect']['EFI/UniXNU/Payloads/kernel.macho.gpuaddon'])
        self.refuse(lambda: pu.verify_bundle(with_new, esp=with_gpuaddon, panel='boe'), 'already present')

    def test_seed_absent_refused(self):
        """A target ESP without the seed payload is refused (missing expected file), not silently accepted."""
        stripped = self.tmp / 'stripped.img'
        shutil.copyfile(self.esp, stripped)
        image = pu.Fat32Image(stripped)
        image.replace_file('EFI/UniXNU/Payloads/scratch-data.img', b'')
        image.flush()
        self.refuse(lambda: pu.verify_bundle(self.bundle, esp=stripped, panel='boe'), 'seed')

    def test_record_private_rollback_file_refused(self):
        private = installed_record(self.tmp, self.esp, self.seed_identity, image_name='missing.img',
                                   files_private=('EFI/UniXNU/Payloads/kernel.macho',))
        self.refuse(lambda: pu.verify_bundle(self.bundle, record=private), 'private')

    def test_record_serial_mismatch_refused(self):
        record = installed_record(self.tmp, self.esp, self.seed_identity, image_name='missing.img',
                                  hw_serial=OTHER_SERIAL)
        self.refuse(lambda: pu.verify_bundle(self.bundle, record=record), 'hardware serial mismatch')

    def test_record_seed_cross_check_refused(self):
        record = installed_record(self.tmp, self.esp, 'e' * 64, image_name='base-esp.img')
        self.refuse(lambda: pu.verify_bundle(self.bundle, record=record), 'build record')


class TestApply(Fixture):
    def verify_kwargs(self):
        return {'panel': 'boe', 'hw_serial': SERIAL}

    def test_apply_roundtrip(self):
        out = self.tmp / 'updated-esp.img'
        report = pu.apply_image(self.bundle, self.esp, out, **self.verify_kwargs())
        after, before = common.fat32_read(out), common.fat32_read(self.esp)
        self.assertEqual(after['problems'], [])
        self.assertEqual(after['files']['EFI/UniXNU/Payloads/kernel.macho'], KC_NEW)
        self.assertEqual(after['files']['EFI/UniXNU/Payloads/kernel.macho.trustcache'], TRUST_NEW)
        self.assertEqual(after['files']['EFI/UniXNU/Payloads/kernel.macho.adt'], self.new_adt)
        # every untouched EFI file survives byte for byte: Ubuntu, maint, the boot menu, firmware and the seed
        self.assertEqual(after['files']['EFI/UniXNU/unixnu.toml'], menu_toml(SINGLE_POOL_ARGS))
        self.assertEqual(after['files']['EFI/UniXNU/firmware/piano-audio.json'], FIRMWARE)
        self.assertEqual(after['files']['EFI/Ubuntu/grubx64.efi'], b'GRUB-BASE')
        self.assertEqual(after['files']['EFI/UniXNU/maint/maint'], b'MAINT-BASE')
        self.assertEqual(after['files']['EFI/UniXNU/Payloads/scratch-data.img'], self.seed)
        # the BPB geometry and the volume identity are preserved
        for key in ('sector_bytes', 'sectors_per_cluster', 'reserved', 'fats', 'fat_sectors', 'total_sectors',
                    'hidden_sectors', 'clusters', 'root_cluster', 'serial', 'label', 'boot_label'):
            self.assertEqual(after[key], before[key], key)
        self.assertEqual(report['output_sha256'], common.sha(out))
        self.assertEqual(report['delta'], self.expected_delta())

    def test_reapply_refused(self):
        """rollback_expect is the installed-state pin: the same bundle never applies twice."""
        out = self.tmp / 'updated-twice.img'
        pu.apply_image(self.bundle, self.esp, out, **self.verify_kwargs())
        self.refuse(lambda: pu.apply_image(self.bundle, self.esp, out, **self.verify_kwargs()),
                    'refusing to overwrite')
        self.refuse(lambda: pu.apply_image(self.bundle, out, self.tmp / 'again.img', **self.verify_kwargs()),
                    'rollback_expect')

    def test_dry_run_writes_nothing(self):
        report = pu.apply_image(self.bundle, self.esp, self.tmp / 'never.img', dry_run=True, **self.verify_kwargs())
        self.assertFalse((self.tmp / 'never.img').exists())
        self.assertEqual({change['path'] for change in report['changed']},
                         {'EFI/UniXNU/Payloads/kernel.macho', 'EFI/UniXNU/Payloads/kernel.macho.trustcache'})
        self.assertNotIn('output_sha256', report)

    def test_apply_creates_new_files_and_directories(self):
        fw, nested = b'extra-firmware', b'nested-firmware'
        (self.tmp / 'extra.fw').write_bytes(fw)
        (self.tmp / 'nested.fw').write_bytes(nested)
        bundle = self.pack(self.tmp / 'b-add', payloads={
            'EFI/UniXNU/firmware/piano-extra.fw': self.tmp / 'extra.fw',
            'EFI/UniXNU/firmware/odm-a/nested/piano-nested.fw': self.tmp / 'nested.fw'}, allow_new=True,
            compat={'ram_window_mib': WINDOW_MIB, 'min_darwinboot_window_mib': WINDOW_MIB})
        out = self.tmp / 'with-new-files.img'
        pu.apply_image(bundle, self.esp, out, **self.verify_kwargs())
        after = common.fat32_read(out)
        self.assertEqual(after['problems'], [])
        self.assertEqual(after['files']['EFI/UniXNU/firmware/piano-extra.fw'], fw)
        self.assertEqual(after['files']['EFI/UniXNU/firmware/odm-a/nested/piano-nested.fw'], nested)
        self.assertEqual(after['files']['EFI/UniXNU/firmware/piano-audio.json'], FIRMWARE)

    def test_apply_refuses_when_verify_refuses(self):
        self.refuse(lambda: pu.apply_image(self.bundle, self.esp, self.tmp / 'nope.img', panel='csot'),
                    'panel mismatch')
        self.assertFalse((self.tmp / 'nope.img').exists())


class TestCommandLine(Fixture):
    def test_verify_cli_exit_codes(self):
        with contextlib.redirect_stdout(io.StringIO()):
            self.assertEqual(pu.main(['verify', '--bundle', str(self.bundle), '--esp', str(self.esp),
                                      '--panel', 'boe', '--hw-serial', SERIAL]), 0)
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            self.assertEqual(pu.main(['verify', '--bundle', str(self.bundle), '--esp', str(self.esp),
                                      '--panel', 'csot']), 2)
        self.assertIn('REFUSED', stderr.getvalue())

    def test_apply_cli_dry_run_reports_changes(self):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            code = pu.main(['apply-image', '--bundle', str(self.bundle), '--esp', str(self.esp),
                            '--output', str(self.tmp / 'cli.img'), '--panel', 'boe', '--hw-serial', SERIAL,
                            '--dry-run'])
        self.assertEqual(code, 0)
        self.assertIn('byte delta', out.getvalue())
        self.assertFalse((self.tmp / 'cli.img').exists())


class TestFat32Writer(unittest.TestCase):
    """Direct unit tests of the in-place editor: LFN names, directory growth, and no cluster leaks."""

    @classmethod
    def setUpClass(cls):
        cls.tmp = Path(tempfile.mkdtemp(prefix='payload-update-fat-'))
        make_esp(cls.tmp / 'blank.img')

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.tmp, ignore_errors=True)

    def free_clusters(self, image):
        return sum(1 for cluster in range(2, image.clusters + 2) if image.fat(cluster) == 0)

    def test_long_names_replace_and_cluster_conservation(self):
        path = self.tmp / 'roundtrip.img'
        shutil.copyfile(self.tmp / 'blank.img', path)
        image = pu.Fat32Image(path)
        long_name = 'piano-firmware-odm-a-' + 'x' * 40 + '.json'
        image.replace_file(f'EFI/UniXNU/firmware/{long_name}', b'v1' * 3000)       # spans several clusters
        image.replace_file('EFI/UniXNU/firmware/piano-audio.json', b'audio' * 1000)
        image.scan()
        free_before = self.free_clusters(image)
        image.replace_file(f'EFI/UniXNU/firmware/{long_name}', b'v2' * 3000)       # same cluster count
        image.replace_file('EFI/UniXNU/firmware/piano-audio.json', b'audio' * 999)  # still two clusters
        image.scan()
        self.assertEqual(self.free_clusters(image), free_before, 'cluster leak or double free')
        image.replace_file(f'EFI/UniXNU/firmware/{long_name}', b'v2')              # shrinks: one cluster back
        image.flush()
        after = common.fat32_read(path)
        self.assertEqual(after['problems'], [])
        self.assertEqual(after['files'][f'EFI/UniXNU/firmware/{long_name}'], b'v2')
        self.assertEqual(after['files']['EFI/UniXNU/firmware/piano-audio.json'], b'audio' * 999)
        image = pu.Fat32Image(path)
        image.scan()
        self.assertEqual(self.free_clusters(image), free_before + 1, 'cluster leak or double free')

    def test_directory_growth(self):
        path = self.tmp / 'growth.img'
        shutil.copyfile(self.tmp / 'blank.img', path)
        image = pu.Fat32Image(path)
        image.make_dir('EFI/UniXNU/many')
        for index in range(200):                       # far more entries than one 4 KiB directory cluster holds
            image.replace_file(f'EFI/UniXNU/many/file-{index:03d}.bin', f'content-{index}'.encode())
        image.flush()
        after = common.fat32_read(path)
        self.assertEqual(after['problems'], [])
        for index in (0, 41, 199):
            self.assertEqual(after['files'][f'EFI/UniXNU/many/file-{index:03d}.bin'], f'content-{index}'.encode())
        self.assertEqual(len(after['files']), 200)

    def test_short_name_collisions_get_distinct_8_3_aliases(self):
        """The weekly-review P1 #7 regression: taken names were decoded strings while generated aliases were
        bytes, so firmware-a.bin and firmware-b.bin both landed on FIRMWARE.BIN. TAKEN is raw 11-byte values
        now and the collision walks FAT's numeric tail ~1, ~2, ..."""
        path = self.tmp / 'shortnames.img'
        shutil.copyfile(self.tmp / 'blank.img', path)
        image = pu.Fat32Image(path)
        for name, fill in (('firmware-a.bin', b'A'), ('firmware-b.bin', b'B'), ('firmware-c.bin', b'C')):
            image.replace_file(f'EFI/{name}', fill * 300)
        image.flush()
        after = common.fat32_read(path)
        self.assertEqual(after['problems'], [])
        for name, fill in (('firmware-a.bin', b'A'), ('firmware-b.bin', b'B'), ('firmware-c.bin', b'C')):
            self.assertEqual(after['files'][f'EFI/{name}'], fill * 300, f'{name} readable through its LFN')
        image = pu.Fat32Image(path)
        image.scan()
        entries = image._dirs['EFI/']['entries']
        shorts = {entry['raw_short'] for entry in entries.values()}
        self.assertEqual(len(shorts), len(entries), 'two files aliased to one 8.3 short name')
        self.assertEqual(b'FIRMWAREBIN' in shorts, True, 'the natural 8.3 name still wins for the first file')
        self.assertIn(b'FIRMWA~1BIN', shorts)
        self.assertIn(b'FIRMWA~2BIN', shorts)
        for short in shorts:
            self.assertEqual(len(short), 11, f'{short!r} is not a raw 11-byte 8.3 name')
        self.assertEqual({entry['name'] for entry in entries.values()},
                         {'firmware-a.bin', 'firmware-b.bin', 'firmware-c.bin'}, 'the LFN names survive')

    def test_short_name_tail_and_alias_progression(self):
        """_short_name against a raw-bytes taken set: the natural name, then ~1..~9, then a distinct UXNU alias."""
        image = pu.Fat32Image(self.tmp / 'blank.img')
        self.assertEqual(image._short_name('firmware-a.bin', set()), b'FIRMWAREBIN')
        self.assertEqual(image._short_name('firmware-b.bin', {b'FIRMWAREBIN'}), b'FIRMWA~1BIN')
        taken = {b'FIRMWAREBIN'} | {b'FIRMWA~%dBIN' % n for n in range(1, 10)}
        alias = image._short_name('firmware-k.bin', taken)
        self.assertEqual(len(alias), 11)
        self.assertNotIn(alias, taken)
        self.assertNotEqual(image._short_name('firmware-k.bin', taken | {alias}), alias, 'the suffix progresses')
        self.assertNotEqual(image._short_name('firmware-l.bin', taken), alias)
        short_stem = image._short_name('kernel.img', set())      # a stem under 8 chars is not plain: the UXNU alias
        self.assertEqual(len(short_stem), 11)
        self.assertTrue(short_stem.startswith(b'UXNU'))

    def test_new_directory_cluster_starts_zeroed(self):
        """The weekly-review P2 #18 regression: a fresh directory reused a freed cluster and only the first 64
        bytes were rewritten, so stale bytes beyond . and .. came back as live children. The whole cluster is
        zeroed now and the complete resulting file set has no extras."""
        path = self.tmp / 'staledir.img'
        shutil.copyfile(self.tmp / 'blank.img', path)
        image = pu.Fat32Image(path)
        image.replace_file('EFI/UniXNU/stale.bin', b'S' * 8192)        # two clusters of 0x53 bytes
        image.replace_file('EFI/UniXNU/stale.bin', b'small')           # frees one cluster still full of 0x53
        image.make_dir('EFI/UniXNU/fresh')                             # lands on that stale cluster
        image.flush()
        after = common.fat32_read(path)
        self.assertEqual(after['problems'], [])
        self.assertEqual(after['files']['EFI/UniXNU/stale.bin'], b'small')
        self.assertEqual(sorted(after['files']), ['EFI/UniXNU/stale.bin'],
                         f'stale entries came back as live children: {sorted(after["files"])}')
        image = pu.Fat32Image(path)
        image.scan()
        self.assertEqual(image._dirs['EFI/UniXNU/fresh/']['entries'], {}, 'the new directory is empty')


if __name__ == '__main__':
    unittest.main()



