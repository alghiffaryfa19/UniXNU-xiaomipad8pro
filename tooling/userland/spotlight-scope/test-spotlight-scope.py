#!/usr/bin/env python3
"""Host-only. Real macOS sh, lockf, plutil and both live entry points, isolated from mds."""
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
APPLY = HERE / 'live-apply-item.sh'
REVERT = HERE / 'live-revert-item.sh'
COPIED = 'private/var/db/Spotlight-V100/CopiedVolumes'
ROOT_UUID = 'F41AA162-E4C2-4511-B24A-7FDDB7A42C40'
OTHER_UUID = '00000000-1111-2222-3333-444444444444'
BOOT = f'{COPIED}/{ROOT_UUID}/VolumeConfiguration.plist'
DATA = 'System/Volumes/Data/.Spotlight-V100/VolumeConfiguration.plist'
EXPECTED = {
    BOOT: ['/Users', '/Applications', '/private/var', '/Volumes', '/System/Volumes/Data',
           '/private/var/ngpu', '/private/var/piano'],
    DATA: ['/private/var', '/.Spotlight-V100', '/.fseventsd'],
}


def read(path):
    return plistlib.loads(path.read_bytes())


class Scope(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.root = Path(self.tmp.name).resolve()
        self.base = self.root / 'private/var/piano/live-backups'
        self.boot, self.data = self.root / BOOT, self.root / DATA
        for name, dest in [('boot', self.boot), ('data', self.data)]:
            dest.parent.mkdir(parents=True)
            shutil.copyfile(HERE / 'fixtures' / (name + '.plist'), dest)
            dest.chmod(0o600)
        self.env = dict(os.environ, PIANO_USERLAND_ROOT=str(self.root),
                        PATH=f'{self.root}/stubs:/usr/bin:/bin:/sbin:/usr/sbin')
        self.info = self.root / 'diskinfo.plist'
        self.info.write_bytes(plistlib.dumps({'VolumeUUID': ROOT_UUID}))
        self.tool('usr/sbin/diskutil', '[ "$*" = "info -plist /" ] && cat "$PIANO_USERLAND_ROOT/diskinfo.plist"')
        self.tool('usr/bin/mdutil', 'echo "mdutil $*" >> "$PIANO_USERLAND_ROOT/calls"')
        self.tool('bin/ps', 'echo " 0.5 02:43:38 /test/mds_stores"')
        self.tool('bin/launchctl', 'echo "launchctl $*" >> "$PIANO_USERLAND_ROOT/calls"')
        self.original = self.contents()

    def tool(self, rel, body):
        path = self.root / rel
        path.parent.mkdir(exist_ok=True, parents=True)
        path.write_text('#!/bin/sh\n' + body + '\n')
        path.chmod(0o755)

    def invoke(self, *argv, ok=True):
        r = subprocess.run(['/bin/sh', *map(str, argv)], env=self.env, text=True,
                           capture_output=True, timeout=30)
        self.assertEqual(r.returncode == 0, ok, (r.stdout, r.stderr))
        return r.stdout

    def contents(self):
        return self.boot.read_bytes(), self.data.read_bytes()

    def snapshots(self):
        return list(self.base.glob('*-spotlight-scope'))

    def apply(self, *args):
        out = self.invoke(APPLY, *args)
        self.assertEqual(len(self.snapshots()), 1)
        return self.snapshots()[0], out

    def restarts(self):
        calls = self.root / 'calls'
        return calls.read_text().splitlines().count(
            'launchctl kickstart -k system/com.apple.metadata.mds') if calls.exists() else 0

    def test_scope_snapshot_noop_and_exact_revert(self):
        snap, out = self.apply()
        for when in ('before', 'after'):
            for cmd in ('mdutil -s -a', 'mdutil -P /', 'mdutil -P /System/Volumes/Data', '%CPU TIME COMMAND'):
                self.assertIn(f'== {when}: {cmd}\n', out)
        self.assertEqual(out.splitlines()[-1], str(snap))
        self.assertEqual(out.count('02:43:38 /test/mds_stores'), 2)
        self.assertEqual(self.restarts(), 1)
        for name, rel, raw in zip(('boot', 'data'), EXPECTED, self.original):
            path = self.root / rel
            expected = plistlib.loads(raw)
            expected['Exclusions'] = EXPECTED[rel]
            items = ''.join(f'\n\t\t<string>{entry}</string>' for entry in EXPECTED[rel])
            self.assertEqual(path.read_bytes(), raw.replace(b'<array/>', f'<array>{items}\n\t</array>'.encode()))
            extracted = subprocess.check_output(['plutil', '-extract', 'Exclusions', 'json', '-o', '-', path])
            self.assertEqual(json.loads(extracted), EXPECTED[rel])
            self.assertEqual(read(path), expected)
            self.assertEqual((snap / 'original' / f'{name}.plist').read_bytes(), raw)
            self.assertEqual(path.stat().st_mode & 0o7777, 0o600)
        files = [self.boot, self.data, *[p for p in snap.rglob('*') if p.is_file()]]
        def fingerprint():
            return [(p.stat().st_ino, p.stat().st_mtime_ns, p.read_bytes()) for p in files]
        before = fingerprint()
        self.assertEqual(self.apply()[0], snap)
        self.assertEqual(fingerprint(), before)
        self.assertEqual(self.restarts(), 1)
        self.invoke(REVERT, snap.name)
        self.assertEqual(self.contents(), self.original)
        self.assertEqual(self.restarts(), 2)
        self.invoke(REVERT, snap)
        self.assertEqual(self.restarts(), 2)
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'reverted')

    def test_unexpected_layout_refuses_both(self):
        original = read(self.data)
        invalid = [b'not a plist', plistlib.dumps([]), plistlib.dumps({}),
                   plistlib.dumps({'Annotations': []}),
                   plistlib.dumps({'Annotations': {'Creation_Predicates': []}}),
                   plistlib.dumps({'Annotations': {'Creation_Predicates': {}}})]
        for exclusions in ('wrong', {}, {'Paths': []}, {'Paths': ['/Users']}, [1], [''],
                           ['relative/path'], [['/path']], ['/.fseventsd'] * 2):
            invalid.append(plistlib.dumps(dict(original, Exclusions=exclusions)))
        for predicate, bad_value in (('is.rootfs', 1), ('is.readonly', '0'), ('fstype.apfs', False)):
            doc = read(self.data)
            doc['Annotations']['Creation_Predicates'][predicate] = bad_value
            invalid.append(plistlib.dumps(doc))
        store_id, = original['Stores']
        for key in ('Exclusions', 'ConfigurationModificationVersion', 'ConfigurationModificationDate',
                    'Options', 'Stores', 'ConfigurationWriteback'):
            invalid.append(plistlib.dumps({k: v for k, v in original.items() if k != key}))
        for key, value in [('Stores', []), ('Stores', {}), ('Stores', {'not-a-uuid': original['Stores'][store_id]}),
                           ('Stores', dict(original['Stores'], **{OTHER_UUID: original['Stores'][store_id]})),
                           ('Options', []), ('Options', {'ConfigurationType': 'Custom'}),
                           ('Options', {'ConfigurationType': 'Default', 'Extra': 1}),
                           ('ConfigurationModificationDate', '2026-12-04T17:36:09Z'),
                           ('ConfigurationModificationVersion', 1), ('ConfigurationVolumeUUID', ROOT_UUID),
                           ('NewLayout', True), ('ConfigurationWriteback', True)]:
            invalid.append(plistlib.dumps(dict(original, **{key: value})))
        for key, value in [('PartialPath', '/other'), ('PolicyLevel', 'unrecognized'), ('IndexVersion', '102')]:
            store = dict(original['Stores'][store_id], **{key: value})
            invalid.append(plistlib.dumps(dict(original, Stores={store_id: store})))
        for key in ('PartialPath', 'PolicyLevel'):
            store = {k: v for k, v in original['Stores'][store_id].items() if k != key}
            invalid.append(plistlib.dumps(dict(original, Stores={store_id: store})))
        invalid.append(self.original[1].replace(b'<key>Exclusions</key>', b'<key>Exclusions</key><array/><key>Exclusions</key>'))
        invalid.append(self.original[1].replace(b'<array/>', b'<array Paths="other"/>'))
        for i, raw in enumerate(invalid):
            with self.subTest(case=i):
                self.data.write_bytes(raw)
                self.invoke(APPLY, ok=False)
                self.assertEqual(self.contents(), (self.original[0], raw))
                self.assertFalse(self.snapshots())
                self.assertEqual(self.restarts(), 0)

    def test_fixtures_match_both_complete_capture_sections(self):
        # SHA-256 of each XML section after its =====FILE line, including its final LF.
        self.assertEqual([hashlib.sha256(b).hexdigest() for b in self.original], [
            'fe132c23e7b8d4bab4816bf099d321b63a5f05cbe4cb45ccf3dd608f7816fd95',
            '557e3a4ad4c5a44b6c01e176e5e3ad0190927db016105aacaa511a8cf0e66c0c',
        ])

    def test_truncated_boot_capture_refuses_both(self):
        doc = read(self.boot)
        self.boot.write_bytes(plistlib.dumps({'Annotations': doc['Annotations']}))
        before = self.contents()
        self.invoke(APPLY, ok=False)
        self.assertEqual(self.contents(), before)
        self.assertFalse(self.snapshots())
        self.assertEqual(self.restarts(), 0)

    def test_missing_or_aliased_file(self):
        self.data.unlink()
        self.invoke(APPLY, ok=False)
        self.data.symlink_to(self.boot)
        self.invoke(APPLY, ok=False)
        self.data.unlink()
        os.link(self.boot, self.data)
        self.invoke(APPLY, ok=False)
        self.assertEqual(self.boot.read_bytes(), self.original[0])
        self.assertFalse(self.snapshots())
        self.assertEqual(self.restarts(), 0)

    def test_root_uuid_selects_one_of_several_copied_volumes(self):
        self.info.write_bytes(plistlib.dumps({'VolumeUUID': ROOT_UUID.lower(), 'APFSContainerUUID': OTHER_UUID}))
        other = self.root / COPIED / OTHER_UUID / self.boot.name
        other.parent.mkdir()
        other.write_bytes(b'unrelated volume')
        snap, _ = self.apply()
        self.invoke(REVERT, snap)
        self.assertEqual(other.read_bytes(), b'unrelated volume')
        self.assertEqual(self.contents(), self.original)

    def test_known_mismatched_or_malformed_uuid_refuses_singleton(self):
        for uuid in (OTHER_UUID, '/tmp', ROOT_UUID + '\ninvalid'):
            with self.subTest(uuid=uuid):
                self.info.write_bytes(plistlib.dumps({'VolumeUUID': uuid}))
                self.invoke(APPLY, ok=False)
                self.assertFalse(self.snapshots())
                self.assertEqual(self.contents(), self.original)
                self.assertEqual(self.restarts(), 0)

    def test_singleton_fallback_requires_one_real_uuid_directory(self):
        (self.root / 'usr/sbin/diskutil').unlink()
        other = self.root / COPIED / OTHER_UUID
        other.mkdir()
        self.invoke(APPLY, ok=False)
        other.rmdir()
        moved = self.root / 'elsewhere'
        self.boot.parent.rename(moved)
        self.invoke(APPLY, ok=False)
        self.boot.parent.symlink_to(moved, target_is_directory=True)
        self.invoke(APPLY, ok=False)
        self.boot.parent.unlink()
        wrong_name = self.root / COPIED / 'other'
        moved.rename(wrong_name)
        self.invoke(APPLY, ok=False)
        wrong_name.rename(self.boot.parent)
        self.assertFalse(self.snapshots())
        self.assertEqual(self.contents(), self.original)
        self.assertEqual(self.restarts(), 0)
        snap, _ = self.apply()
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), self.original)

    def test_singleton_with_no_reported_volume_uuid(self):
        self.info.write_bytes(plistlib.dumps({'APFSContainerUUID': OTHER_UUID}))
        snap, _ = self.apply()
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), self.original)

    def test_snapshot_cannot_restore_a_different_boot_volume(self):
        snap, _ = self.apply()
        before = self.contents()
        other = self.root / COPIED / OTHER_UUID
        self.boot.parent.rename(other)
        self.info.write_bytes(plistlib.dumps({'VolumeUUID': OTHER_UUID}))
        self.invoke(APPLY, ok=False)
        self.invoke(REVERT, snap, ok=False)
        self.assertEqual(((other / self.boot.name).read_bytes(), self.data.read_bytes()), before)
        self.assertEqual(self.restarts(), 1)

    def test_appends_only_missing_paths_and_preserves_owner_xml(self):
        owner = '/Owner & <Friends>/Résumé\n'
        existing = '<array><string>/Owner &amp; &lt;Friends&gt;/Résumé\n</string><string>/Volumes</string></array>'
        boot = self.original[0].replace(b'<array/>', existing.encode()).replace(
            b'<key>Options</key>', b'<!-- keep this spacing -->  <key>Options</key>')
        self.boot.write_bytes(boot)
        d = read(self.data)
        d['Exclusions'] = list(reversed(EXPECTED[DATA]))
        self.data.write_bytes(plistlib.dumps(d))
        before = self.contents()
        snap, _ = self.apply()
        self.assertEqual(read(self.boot)['Exclusions'], [owner, '/Volumes'] + [p for p in EXPECTED[BOOT] if p != '/Volumes'])
        prefix, suffix = boot.split(b'</array>', 1)
        self.assertTrue(self.boot.read_bytes().startswith(prefix))
        self.assertTrue(self.boot.read_bytes().endswith(b'</array>' + suffix))
        self.assertEqual(self.data.read_bytes(), before[1])
        rewritten = read(self.boot)
        rewritten['Exclusions'].reverse()
        self.boot.write_bytes(plistlib.dumps(rewritten, fmt=plistlib.FMT_BINARY))
        self.apply()
        self.assertEqual(self.restarts(), 1)
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), before)

    def test_binary_store_preserves_object_bytes_and_expands_references(self):
        for rel, path in ((BOOT, self.boot), (DATA, self.data)):
            doc = read(path)
            if rel == BOOT:
                # Cross the 256-object boundary on append. Existing scalar records
                # retain their raw bytes even when container references must widen.
                doc['Exclusions'] = ['/Already present']
                raw = plistlib.dumps(doc, fmt=plistlib.FMT_BINARY)
                count = int.from_bytes(raw[-24:-16], 'big')
                doc['Exclusions'] += [f'/Owner/{i}' for i in range(256 - len(EXPECTED[BOOT]) - count)]
                path.write_bytes(plistlib.dumps(doc, fmt=plistlib.FMT_BINARY))
            else:
                subprocess.run(['plutil', '-convert', 'binary1', path], check=True)
        before = self.contents()
        snap, _ = self.apply()
        for rel, path, raw in zip(EXPECTED, (self.boot, self.data), before):
            expected = plistlib.loads(raw)
            expected['Exclusions'] += EXPECTED[rel]
            self.assertEqual(read(path), expected)
            end = int.from_bytes(raw[-8:], 'big')
            self.assertEqual(path.read_bytes()[:end], raw[:end])
        self.assertEqual((before[0][-25], self.boot.read_bytes()[-25]), (1, 2))
        self.assertEqual(int.from_bytes(self.boot.read_bytes()[-24:-16], 'big'), 256)
        self.apply()
        self.assertEqual(self.restarts(), 1)
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), before)

    def test_utf16_xml_preserves_bytes_outside_array(self):
        for path, encoding, bom in ((self.boot, 'utf-16be', b'\xfe\xff'), (self.data, 'utf-16le', b'\xff\xfe')):
            xml = path.read_text().replace('UTF-8', 'UTF-16')
            if path == self.data:
                xml = xml.replace('<array/>', '<array><string>/Owner</string></array>')
            path.write_bytes(bom + xml.encode(encoding))
        before = self.contents()
        snap, _ = self.apply()
        for rel, path, raw in zip(EXPECTED, (self.boot, self.data), before):
            expected = plistlib.loads(raw)
            expected['Exclusions'] += EXPECTED[rel]
            self.assertEqual(read(path), expected)
            encoding = 'utf-16be' if path == self.boot else 'utf-16le'
            original_array = '<array/>' if path == self.boot else '<array><string>/Owner</string></array>'
            prefix, suffix = raw.split(original_array.encode(encoding))
            self.assertTrue(path.read_bytes().startswith(prefix))
            self.assertTrue(path.read_bytes().endswith(suffix))
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), before)

    def test_both_preconfigured_no_restart_or_rewrite(self):
        for rel, path in ((BOOT, self.boot), (DATA, self.data)):
            doc = read(path)
            doc['Exclusions'] = ['/Owner', *reversed(EXPECTED[rel])]
            path.write_bytes(plistlib.dumps(doc))
        before = [(p.stat().st_ino, p.stat().st_mtime_ns, p.read_bytes()) for p in (self.boot, self.data)]
        snap, _ = self.apply()
        self.apply()
        self.invoke(REVERT, snap)
        self.assertEqual([(p.stat().st_ino, p.stat().st_mtime_ns, p.read_bytes()) for p in (self.boot, self.data)], before)
        self.assertEqual(self.restarts(), 0)

    def test_first_boot_waits_then_runs_once_including_after_revert(self):
        self.data.unlink()
        self.invoke(APPLY, '--first-boot', ok=False)
        self.assertFalse(self.snapshots())
        self.data.write_bytes(self.original[1])
        snap, _ = self.apply('--first-boot')
        # A later mds rewrite clears the array. First boot must never reassert it.
        self.data.write_bytes(self.original[1])
        self.apply('--first-boot')
        self.assertEqual(self.data.read_bytes(), self.original[1])
        self.invoke(APPLY, ok=False)
        self.invoke(REVERT, snap)
        self.invoke(APPLY, '--first-boot')
        self.assertEqual(self.contents(), self.original)
        self.assertEqual(self.restarts(), 2)

    def test_bad_revert_id_and_corrupt_backup(self):
        snap, _ = self.apply()
        before = self.contents()
        self.invoke(REVERT, f'/tmp/{snap.name}', ok=False)
        (snap / 'original/data.plist').write_bytes(b'truncated')
        self.invoke(REVERT, snap, ok=False)
        self.assertEqual(self.contents(), before)
        self.assertEqual(self.restarts(), 1)

    def fail_data_rename(self):
        self.tool('stubs/mv', f'''if [ "$1" = "-f" ] && [ "$3" = "{self.data}" ]; then exit 1; fi
exec /bin/mv "$@"''')

    def test_second_rename_failure_compensates_apply(self):
        self.fail_data_rename()
        self.invoke(APPLY, ok=False)
        self.assertEqual(self.contents(), self.original)
        self.assertEqual(self.restarts(), 0)
        self.assertEqual(json.loads((self.snapshots()[0] / 'receipt.json').read_bytes())['state'], 'rolled-back')

    def test_second_rename_failure_compensates_revert(self):
        snap, _ = self.apply()
        before = self.contents()
        self.fail_data_rename()
        self.invoke(REVERT, snap, ok=False)
        self.assertEqual(self.contents(), before)
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'applied')
        (self.root / 'stubs/mv').unlink()
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), self.original)

    def test_interrupted_pair_recovered_by_exact_receipt(self):
        self.tool('stubs/mv', f'''if [ "$1" = "-f" ] && [ "$3" = "{self.data}" ]; then
    kill -KILL "$PPID"; exit 1
fi
exec /bin/mv "$@"''')
        self.invoke(APPLY, ok=False)
        snap, = self.snapshots()
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'applying')
        self.assertNotEqual(self.boot.read_bytes(), self.original[0])
        self.assertEqual(self.data.read_bytes(), self.original[1])
        (self.root / 'stubs/mv').unlink()
        self.invoke(APPLY, '--first-boot', ok=False)
        self.invoke(REVERT, snap.name)
        self.assertEqual(self.contents(), self.original)
        for dest in (self.boot, self.data):
            self.assertFalse(list(dest.parent.glob('.piano-*')))

    def test_simultaneous_applies_share_the_originals(self):
        cmd = ['/bin/sh', str(APPLY)]
        with subprocess.Popen(cmd, env=self.env, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as first:
            self.invoke(APPLY)
            out, err = first.communicate(timeout=30)
            self.assertEqual(first.returncode, 0, (out, err))
        snap, = self.snapshots()
        self.assertEqual(self.restarts(), 1)
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), self.original)

    def test_restart_failure_restores_both(self):
        self.tool('bin/launchctl', '''if [ "$1" = kickstart ] && [ ! -f "$PIANO_USERLAND_ROOT/fail-once" ]; then
    touch "$PIANO_USERLAND_ROOT/fail-once"; exit 1
fi''')
        self.invoke(APPLY, ok=False)
        self.assertEqual(self.contents(), self.original)
        self.assertEqual(json.loads((self.snapshots()[0] / 'receipt.json').read_bytes())['state'], 'rolled-back')

        self.invoke(APPLY, '--first-boot')  # retry a transient failure
        self.assertEqual(read(self.boot)['Exclusions'], EXPECTED[BOOT])

    def test_mds_drops_paths_at_restart(self):
        self.tool('bin/launchctl', f'''if [ "$1" = kickstart ] && plutil -type Exclusions.0 "{self.data}" >/dev/null 2>&1; then
    plutil -replace Exclusions -json '[]' "{self.data}"
fi''')
        self.invoke(APPLY, '--first-boot', ok=False)
        snap, = self.snapshots()
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'mds-rewrite')
        self.assertEqual(self.contents(), self.original)
        self.invoke(APPLY, '--first-boot')
        self.assertEqual(self.snapshots(), [snap])
        self.assertEqual(self.contents(), self.original)

    def test_mds_not_yet_registered(self):
        self.tool('bin/launchctl', 'exit 1')
        self.invoke(APPLY, '--first-boot', ok=False)
        self.assertFalse(self.snapshots())
        self.assertEqual(self.contents(), self.original)
        self.tool('bin/launchctl', 'exit 0')
        self.apply('--first-boot')

    def test_mds_deletes_array_at_restart(self):
        self.tool('bin/launchctl', f'''if [ "$1" = kickstart ] && plutil -type Exclusions.0 "{self.data}" >/dev/null 2>&1; then
    plutil -remove Exclusions "{self.data}"
fi''')
        self.invoke(APPLY, ok=False)
        snap, = self.snapshots()
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'mds-rewrite')
        self.assertEqual(self.contents(), self.original)

    def test_restart_drops_paths_from_preconfigured_store(self):
        doc = read(self.data)
        doc['Exclusions'] = list(reversed(EXPECTED[DATA]))
        self.data.write_bytes(plistlib.dumps(doc))
        before = self.contents()
        self.tool('bin/launchctl', f'''if [ "$1" = kickstart ] && [ ! -f "$PIANO_USERLAND_ROOT/rewritten" ]; then
    touch "$PIANO_USERLAND_ROOT/rewritten"
    plutil -replace Exclusions -json '[]' "{self.data}"
fi''')
        self.invoke(APPLY, ok=False)
        self.assertEqual(self.contents(), before)
        snap, = self.snapshots()
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'mds-rewrite')

    def test_mds_drops_only_owner_exclusion_at_restart(self):
        doc = read(self.data)
        doc['Exclusions'] = ['/Previously private']
        self.data.write_bytes(plistlib.dumps(doc))
        before = self.contents()
        self.tool('bin/launchctl', f'''if [ "$1" = kickstart ] && plutil -type Exclusions.1 "{self.data}" >/dev/null 2>&1; then
    plutil -remove Exclusions.0 "{self.data}"
fi''')
        self.invoke(APPLY, ok=False)
        self.assertEqual(self.contents(), before)
        snap, = self.snapshots()
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'mds-rewrite')

    def test_restart_rollback_keeps_concurrent_privacy_edit_to_untouched_store(self):
        doc = read(self.data)
        doc['Exclusions'] = EXPECTED[DATA]
        self.data.write_bytes(plistlib.dumps(doc))
        self.tool('bin/launchctl', f'''if [ "$1" = kickstart ]; then
    plutil -replace Exclusions -json '["/New private directory"]' "{self.data}"
fi''')
        self.invoke(APPLY, ok=False)
        self.assertEqual(self.boot.read_bytes(), self.original[0])
        self.assertEqual(read(self.data)['Exclusions'], ['/New private directory'])
        snap, = self.snapshots()
        self.assertEqual(json.loads((snap / 'receipt.json').read_bytes())['state'], 'applying')

    def test_restore_refuses_unrelated_privacy_change(self):
        snap, _ = self.apply()
        cfg = read(self.data)
        cfg['Exclusions'].append('/Owner change')
        self.data.write_bytes(plistlib.dumps(cfg))
        before = self.contents()
        self.invoke(REVERT, snap, ok=False)
        self.assertEqual(self.contents(), before)
        self.assertEqual(self.restarts(), 1)

    def test_revert_after_mds_regenerates_predicates_and_drops_paths(self):
        snap, _ = self.apply()
        cfg = read(self.data)
        cfg['Annotations']['Creation_Predicates']['is.alreadyindexed'] = 1
        cfg['Exclusions'].clear()
        self.data.write_bytes(plistlib.dumps(cfg))
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), self.original)

    def test_revert_refuses_removed_owner_entry_or_unrelated_policy_edit(self):
        doc = read(self.data)
        doc['Exclusions'] = ['/Private']
        self.data.write_bytes(plistlib.dumps(doc))
        snap, _ = self.apply()
        applied = self.contents()
        for change in ('remove owner entry', 'change policy process'):
            with self.subTest(change=change):
                doc = plistlib.loads(applied[1])
                if change == 'remove owner entry':
                    doc['Exclusions'].remove('/Private')
                else:
                    next(iter(doc['Stores'].values()))['PolicyProcess'] = 'updated'
                self.data.write_bytes(plistlib.dumps(doc))
                before = self.contents()
                self.invoke(REVERT, snap, ok=False)
                self.assertEqual(self.contents(), before)
                self.assertEqual(self.restarts(), 1)

    def test_restore_refuses_drift_in_layout(self):
        snap, _ = self.apply()
        self.data.write_bytes(plistlib.dumps({'Exclusions': 7}))
        before = self.contents()
        self.invoke(REVERT, snap, ok=False)
        self.assertEqual(self.contents(), before)
        self.assertEqual(self.restarts(), 1)


if __name__ == '__main__':
    unittest.main()
