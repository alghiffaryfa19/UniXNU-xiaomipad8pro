#!/usr/bin/env python3
"""Host-only. Real macOS sh, lockf, plutil and both live entry points, isolated from mds."""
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
BOOT = 'private/var/db/Spotlight-V100/BootVolume/VolumeConfiguration.plist'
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
        # Keep BootVolume XML (comments/whitespace prove rollback identity).
        # Exercise the same Data dump in binary form, including an unrelated field.
        doc = read(self.data)
        doc['Opaque'] = b'\x00\xff'
        self.data.write_bytes(plistlib.dumps(doc, fmt=plistlib.FMT_BINARY))
        self.env = dict(os.environ, PIANO_USERLAND_ROOT=str(self.root),
                        PATH=f'{self.root}/stubs:/usr/bin:/bin:/sbin:/usr/sbin')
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
            expected.setdefault('Exclusions', {})['Paths'] = EXPECTED[rel]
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
        for exclusions in ([], 'wrong', {'Paths': {}}, {'Paths': ['/Users']},
                           {'Paths': [1, 2, 3]}, {'Paths': ['/.fseventsd'] * 3}):
            invalid.append(plistlib.dumps(dict(original, Exclusions=exclusions)))
        for raw in invalid:
            with self.subTest(raw=raw[:40]):
                self.data.write_bytes(raw)
                self.invoke(APPLY, ok=False)
                self.assertEqual(self.contents(), (self.original[0], raw))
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

    def test_rewrite_preserves_other_exclusion_keys_and_set_order(self):
        b = read(self.boot)
        b['Exclusions'] = {'Paths': [], 'ExistingSetting': 'preserve'}
        self.boot.write_bytes(plistlib.dumps(b))
        d = read(self.data)
        d['Exclusions'] = {'Paths': list(reversed(EXPECTED[DATA]))}
        self.data.write_bytes(plistlib.dumps(d))
        before = self.contents()
        snap, _ = self.apply()
        self.assertEqual(read(self.boot)['Exclusions']['ExistingSetting'], 'preserve')
        self.assertEqual(self.data.read_bytes(), before[1])
        self.boot.write_bytes(plistlib.dumps(read(self.boot), fmt=plistlib.FMT_BINARY))
        self.apply()
        self.assertEqual(self.restarts(), 1)
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), before)

    def test_first_boot_waits_then_runs_once_including_after_revert(self):
        self.data.unlink()
        self.invoke(APPLY, '--first-boot', ok=False)
        self.assertFalse(self.snapshots())
        self.data.write_bytes(self.original[1])
        snap, _ = self.apply('--first-boot')
        # A later mds rewrite drops the key. First boot must never reassert it.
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
        self.assertEqual(read(self.boot)['Exclusions']['Paths'], EXPECTED[BOOT])

    def test_mds_drops_paths_at_restart(self):
        self.tool('bin/launchctl', f'''if [ "$1" = kickstart ] && plutil -type Exclusions.Paths "{self.data}" >/dev/null 2>&1; then
    plutil -remove Exclusions.Paths "{self.data}"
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

    def test_restore_refuses_unrelated_privacy_change(self):
        snap, _ = self.apply()
        cfg = read(self.data)
        cfg['Exclusions']['Other'] = ['owner change']
        self.data.write_bytes(plistlib.dumps(cfg))
        before = self.contents()
        self.invoke(REVERT, snap, ok=False)
        self.assertEqual(self.contents(), before)
        self.assertEqual(self.restarts(), 1)

    def test_revert_after_mds_regenerates_predicates_and_drops_paths(self):
        snap, _ = self.apply()
        cfg = read(self.data)
        cfg['Annotations']['Creation_Predicates']['is.alreadyindexed'] = 1
        del cfg['Exclusions']['Paths']
        self.data.write_bytes(plistlib.dumps(cfg))
        self.invoke(REVERT, snap)
        self.assertEqual(self.contents(), self.original)

    def test_restore_refuses_drift_in_layout(self):
        snap, _ = self.apply()
        self.data.write_bytes(plistlib.dumps({'Exclusions': 7}))
        before = self.contents()
        self.invoke(REVERT, snap, ok=False)
        self.assertEqual(self.contents(), before)
        self.assertEqual(self.restarts(), 1)


if __name__ == '__main__':
    unittest.main()
