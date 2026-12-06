#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Live update rollback tests on temporary roots under the host shell and Bash 3.2."""

import fcntl
import importlib.util
import os
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location('userland_test_fixtures', Path(__file__).with_name('test-stage.py'))
fixtures = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fixtures)
stage = fixtures.stage
DEST = '/usr/local/bin/fixture'
STATE = '/private/var/db/piano-userland'
STAGING = '/private/var/piano/userland'


class LiveRollback(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix='live-rollback-')
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def stage_file(self, rig, data):
        return rig.files([('fixture', True, [(DEST, '0755', data)])])

    def test_torn_update_preserves_old_receipt_and_restores_original(self):
        rig = fixtures.Rig(self.root, '/bin/bash')
        dest = fixtures.write(rig.root(DEST), 'original')
        self.stage_file(rig, b'first layer')
        self.assertEqual(rig.run('--live')[0], 0)
        receipt = rig.root(STATE + '/receipt.tsv')
        old = receipt.read_bytes()
        self.stage_file(rig, b'second layer')
        (self.root / 'stage/files/fixture/fixture').write_bytes(b'torn transfer')
        code, output = rig.run('--live')
        self.assertEqual(code, 1, output)
        self.assertEqual(receipt.read_bytes(), old)
        self.assertEqual(dest.read_bytes(), b'first layer')
        rig.files([])
        code, output = rig.run('--live')
        self.assertEqual(code, 0, output)
        self.assertEqual(dest.read_text(), 'original')
        self.assertEqual(receipt.read_bytes(), b'')

    def test_missing_or_corrupt_original_keeps_receipt_and_retry_restores_link(self):
        rig = fixtures.Rig(self.root, '/bin/sh')
        dest = rig.root(DEST)
        dest.parent.mkdir(parents=True)
        dest.symlink_to('/original-target')
        self.stage_file(rig, b'replacement')
        self.assertEqual(rig.run('--live')[0], 0)
        original = rig.root(STATE + '/prev' + DEST)
        receipt = rig.root(STATE + '/receipt.tsv')
        old = receipt.read_bytes()
        original.unlink()
        rig.files([])
        for problem in ('missing', 'corrupt'):
            with self.subTest(problem=problem):
                code, output = rig.run('--live')
                self.assertEqual(code, 1, output)
                self.assertIn('rollback failed', output)
                self.assertEqual(dest.read_bytes(), b'replacement')
                self.assertEqual(receipt.read_bytes(), old)
            if not original.exists():
                original.write_bytes(b'wrong original')
        original.unlink()
        original.symlink_to('/original-target')
        code, output = rig.run('--live')
        self.assertEqual(code, 0, output)
        self.assertEqual(os.readlink(dest), '/original-target')
        self.assertEqual(receipt.read_bytes(), b'')

    def test_pending_receipt_recovers_completed_rows_after_interruption(self):
        rig = fixtures.Rig(self.root, '/bin/bash')
        tree = self.stage_file(rig, b'layer')
        pending = rig.root(STATE + '/pending.tsv')
        pending.parent.mkdir(parents=True)
        pending.write_bytes(tree['manifest.tsv'][0])
        dest = fixtures.write(rig.root(DEST), 'layer', 0o755)
        rig.files([])
        code, output = rig.run('--live')
        self.assertEqual(code, 0, output)
        self.assertFalse(dest.exists())
        self.assertFalse(pending.exists())

    def test_manifest_collision_and_unknown_digest_fail_closed(self):
        rig = fixtures.Rig(self.root, '/bin/sh')
        tree = self.stage_file(rig, b'layer')
        manifest = self.root / 'stage/manifest.tsv'
        manifest.write_bytes(tree['manifest.tsv'][0].replace(stage.sha(b'layer').encode(), b'unknown'))
        self.assertEqual(rig.run('--live')[0], 1)
        self.assertFalse(rig.root(DEST).exists())
        with self.assertRaisesRegex(SystemExit, 'conflicting destination'):
            rig.files([('fixture', True, [(DEST, '0755', b'one'), ('/usr/local/bin/FIXTURE', '0755', b'two')])])

    def test_apply_preserves_previous_on_failed_publication_and_same_archive_retry(self):
        rig = fixtures.Rig(self.root, '/bin/bash')
        fixtures.write(self.root / 'bin/id', '#!/bin/sh\necho 0\n', 0o755)
        fixtures.write(self.root / 'bin/mv', '#!/bin/sh\ncase "$1" in */.piano-update.*/new)\n'
                       '  [ "${FAIL_PUBLICATION:-}" != 1 ] || exit 1 ;; esac\nexec /bin/mv "$@"\n', 0o755)
        active = rig.root(STAGING)
        previous = active.with_suffix('.prev')
        stage.sync_tree(previous, self.stage_file(rig, b'older'))
        stage.sync_tree(active, self.stage_file(rig, b'current'))
        new = self.stage_file(rig, b'new')
        archive = stage.deterministic_tar(new, 'userland')
        bundle = self.root / 'test archive.tar'
        script = self.root / 'apply-update.sh'
        script.write_text(stage.APPLY.format(staging=STAGING, tar_sha=stage.sha(archive)))

        def apply(data, fail=False):
            bundle.write_bytes(data)
            return subprocess.run(['/bin/bash', str(script), str(bundle)], env=dict(rig.env, FAIL_PUBLICATION=str(int(fail))),
                                  capture_output=True, text=True, timeout=15)

        def wait_for_install():
            lock = rig.root(STATE + '/install.lock')
            deadline = time.monotonic() + 10
            with lock.open('rb') as stream:
                while time.monotonic() < deadline:
                    try:
                        fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        break
                    except BlockingIOError:
                        time.sleep(0.05)
                else:
                    self.fail('detached installer did not release its lock')
            log = rig.root(STATE + '/live.log').read_text()
            self.assertIn('--live done: ok', log)

        self.assertNotEqual(apply(archive + b'corrupt').returncode, 0)
        self.assertNotEqual(apply(archive, fail=True).returncode, 0)
        self.assertEqual((active / 'files/fixture/fixture').read_bytes(), b'current')
        self.assertEqual((previous / 'files/fixture/fixture').read_bytes(), b'older')
        for _ in range(2):
            result = apply(archive)
            self.assertEqual(result.returncode, 0, result.stderr)
            wait_for_install()
            self.assertEqual((previous / 'files/fixture/fixture').read_bytes(), b'current')
            self.assertEqual(rig.root(DEST).read_bytes(), b'new')

    def hold_lock(self, rig, seconds):
        """Hold install.lock like piano-first-login's --run tick, then release it."""
        lock = rig.root(STATE + '/install.lock')
        lock.parent.mkdir(parents=True, exist_ok=True)
        holder = subprocess.Popen(['/usr/bin/lockf', '-s', '-t', '0', str(lock), '/bin/sleep', str(seconds)])
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            with lock.open('ab') as stream:
                try:
                    fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    fcntl.flock(stream, fcntl.LOCK_UN)
                except BlockingIOError:
                    break
            time.sleep(0.02)
        else:
            self.fail('lock holder did not start')
        self.addCleanup(holder.wait)
        return holder

    def test_boot_pass_waits_for_a_first_login_tick_holding_the_lock(self):
        for shell in ('/bin/sh', '/bin/bash'):
            with self.subTest(shell=shell):
                rig = fixtures.Rig(self.root / Path(shell).name, shell)
                self.stage_file(rig, b'boot layer')
                holder = self.hold_lock(rig, 2)
                started = time.monotonic()
                code, output = rig.run('--boot')
                self.assertEqual(code, 0, output)
                self.assertNotIn('another install is active', output)
                self.assertGreaterEqual(time.monotonic() - started, 1.5)
                self.assertEqual(holder.wait(5), 0)
                self.assertEqual(rig.root(DEST).read_bytes(), b'boot layer')
                self.assertIn('--boot done: ok', rig.root(STATE + '/last.txt').read_text())

    def test_live_update_waits_for_a_first_login_tick_holding_the_lock(self):
        rig = fixtures.Rig(self.root, '/bin/bash')
        fixtures.write(self.root / 'bin/id', '#!/bin/sh\necho 0\n', 0o755)
        active = rig.root(STAGING)
        stage.sync_tree(active, self.stage_file(rig, b'current'))
        archive = stage.deterministic_tar(self.stage_file(rig, b'new'), 'userland')
        bundle = self.root / 'update.tar'
        bundle.write_bytes(archive)
        script = self.root / 'apply-update.sh'
        script.write_text(stage.APPLY.format(staging=STAGING, tar_sha=stage.sha(archive)))
        self.assertIn('lockf -s -t 30 9', script.read_text())
        self.hold_lock(rig, 2)
        started = time.monotonic()
        result = subprocess.run(['/bin/bash', str(script), str(bundle)], env=rig.env, capture_output=True, text=True,
                                timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn('another install is active', result.stderr)
        self.assertGreaterEqual(time.monotonic() - started, 1.5)
        self.assertEqual((active / 'files/fixture/fixture').read_bytes(), b'new')


if __name__ == '__main__':
    unittest.main()
