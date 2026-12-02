#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host tests for tooling/build/content_hash.py: fresh hits, input invalidation, the output-tamper safety
gate, deterministic ordering and explain-diff. All local: fixtures are made in a temporary directory."""

import json
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

import content_hash

CH = Path(__file__).resolve().parent / 'content_hash.py'


def run_cli(cmd, *args, env=None):
    environ = dict(os.environ)
    environ.update(env or {})
    return subprocess.run([sys.executable, str(CH), cmd, *args], capture_output=True, text=True, env=environ)


def git(root, *args):
    return subprocess.check_output(['git', '-C', str(root), '-c', 'user.name=Fixture',
                                    '-c', 'user.email=fixture@example.test', *args], text=True).strip()


class ContentHash(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        (self.root / 'src').mkdir()
        (self.root / 'src/a.c').write_text('int main() { return 0; }\n')
        (self.root / 'src/old.c').write_text('int old() { return 1; }\n')
        (self.root / 'out').mkdir()
        self.target = self.root / 'out/img.bin'
        self.target.write_bytes(b'artifact v1')

    def flags(self, *extra):
        return ['--root', str(self.root), '--target', str(self.target),
                '--input', 'src/a.c', '--glob', 'src/*.c', *extra]

    def record(self, *extra, env=None):
        r = run_cli('record', *self.flags(*extra), env=env)
        self.assertEqual(r.returncode, 0, r.stderr)
        return r

    def stamp(self):
        return json.loads((self.target.parent / 'img.bin.stamp.json').read_text())

    def test_fresh_hit(self):
        self.record()
        r = run_cli('check', *self.flags())
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        self.assertIn('fresh:', r.stdout)

    def test_stamp_lives_next_to_target(self):
        self.record()
        self.assertTrue((self.target.parent / 'img.bin.stamp.json').is_file())
        self.assertEqual(self.stamp()['version'], content_hash.STAMP_VERSION)

    def test_content_edit_invalidates(self):
        self.record()
        (self.root / 'src/a.c').write_text('int main() { return 42; }\n')
        r = run_cli('check', *self.flags())
        self.assertEqual(r.returncode, 1)
        self.assertIn('stale:', r.stdout)
        self.assertIn('changed  src/a.c', r.stdout)

    def test_env_change_invalidates(self):
        self.record('--env', 'BUILD_FLAVOR', env={'BUILD_FLAVOR': 'k273'})
        r = run_cli('check', *self.flags('--env', 'BUILD_FLAVOR'), env={'BUILD_FLAVOR': 'k27'})
        self.assertEqual(r.returncode, 1)
        self.assertIn("env BUILD_FLAVOR: 'k273' -> 'k27'", r.stdout)

    def test_env_absent_change_invalidates(self):
        self.record('--env', 'BUILD_FLAVOR', env={'BUILD_FLAVOR': 'k273'})
        r = run_cli('check', *self.flags('--env', 'BUILD_FLAVOR'), env={'BUILD_FLAVOR': ''})
        self.assertEqual(r.returncode, 1)
        self.assertIn('env BUILD_FLAVOR', r.stdout)

    def test_build_args_change_invalidates(self):
        self.record('--arg', 'K273_ROOT=k273')
        r = run_cli('check', *self.flags('--arg', 'K273_ROOT=k27'))
        self.assertEqual(r.returncode, 1)
        self.assertIn('args changed', r.stdout)

    def test_output_tamper_detected(self):
        self.record()
        self.target.write_bytes(b'artifact v1 CORRUPT')  # inputs unchanged, output content differs
        r = run_cli('check', *self.flags())
        self.assertEqual(r.returncode, 1)
        self.assertIn('output tampered', r.stdout)

    def test_missing_output_detected(self):
        self.record()
        self.target.unlink()
        r = run_cli('check', *self.flags())
        self.assertEqual(r.returncode, 1)
        self.assertIn('output missing', r.stdout)

    def test_no_stamp_is_stale(self):
        r = run_cli('check', *self.flags())
        self.assertEqual(r.returncode, 1)
        self.assertIn('no stamp recorded', r.stdout)

    def test_record_refuses_missing_target(self):
        r = run_cli('record', '--root', str(self.root), '--target', 'out/nope.bin')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('does not exist', r.stderr + r.stdout)

    def test_deterministic_ordering(self):
        self.record('--input', 'src/a.c', '--input', 'src/old.c')
        first = self.stamp()['state_hash']
        run_cli('record', '--root', str(self.root), '--target', str(self.target),
                '--input', 'src/old.c', '--input', 'src/a.c', '--glob', 'src/*.c')
        self.assertEqual(self.stamp()['state_hash'], first, 'input order must not change the hash')
        self.record()
        self.assertEqual(self.stamp()['state_hash'], first, 're-recording must be reproducible')

    def test_explain_diff_names_every_change(self):
        self.record('--input', 'src/a.c', '--input', 'src/old.c')
        (self.root / 'src/a.c').write_text('int main() { return 42; }\n')
        (self.root / 'src/old.c').unlink()
        (self.root / 'src/new.c').write_text('int fresh() { return 2; }\n')
        r = run_cli('explain-diff', '--root', str(self.root), '--target', str(self.target),
                    '--input', 'src/a.c', '--input', 'src/old.c', '--glob', 'src/*.c')
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn('changed  src/a.c', r.stdout)
        self.assertIn('removed  src/old.c', r.stdout)
        self.assertIn('added    src/new.c', r.stdout)

    def test_explain_diff_no_change(self):
        self.record()
        r = run_cli('explain-diff', *self.flags())
        self.assertEqual(r.returncode, 0)
        self.assertIn('inputs unchanged', r.stdout)

    def test_explain_diff_refuses_missing_stamp(self):
        r = run_cli('explain-diff', *self.flags())
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('no stamp recorded', r.stderr + r.stdout)

    def test_input_appearing_after_record(self):
        self.record('--input', 'src/gone.c')
        (self.root / 'src/gone.c').write_text('int back() { return 3; }\n')
        r = run_cli('check', *self.flags('--input', 'src/gone.c'))
        self.assertEqual(r.returncode, 1)
        self.assertIn('added    src/gone.c', r.stdout)

    def test_git_dirty_invalidates(self):
        git(self.root, 'init', '-q')
        git(self.root, 'add', '-A')
        git(self.root, 'commit', '-qm', 'fixture')
        self.record('--git')
        (self.root / 'src/a.c').write_text('int main() { return 42; }\n')
        r = run_cli('check', *self.flags('--git'))
        self.assertEqual(r.returncode, 1)
        self.assertIn('git worktree status changed', r.stdout)

    def test_git_head_move_invalidates(self):
        git(self.root, 'init', '-q')
        git(self.root, 'add', '-A')
        git(self.root, 'commit', '-qm', 'fixture')
        self.record('--git')
        (self.root / 'src/old.c').write_text('int old() { return 9; }\n')
        git(self.root, 'commit', '-aqm', 'second')
        r = run_cli('check', *self.flags('--git'))
        self.assertEqual(r.returncode, 1)
        self.assertIn('git HEAD changed', r.stdout)

    def test_tool_version_change_invalidates(self):
        shim = self.root / 'fakecc'
        shim.write_text('#!/bin/sh\necho "fakecc 1.0"\n')
        shim.chmod(0o755)
        self.record('--tool', str(shim))
        shim.write_text('#!/bin/sh\necho "fakecc 2.0"\n')
        r = run_cli('check', *self.flags('--tool', str(shim)))
        self.assertEqual(r.returncode, 1)
        self.assertIn('fakecc 1.0', r.stdout)
        self.assertIn('fakecc 2.0', r.stdout)

    def test_check_is_fast(self):
        for i in range(20):  # a tree big enough to prove hashing is the only real cost
            (self.root / ('src/f%02d.c' % i)).write_text('int f%d() { return %d; }\n' % (i, i))
        self.record()
        start = time.monotonic()
        r = run_cli('check', *self.flags())
        self.assertLess(time.monotonic() - start, 1.0, 'check must stay far under the 200 ms budget')
        self.assertEqual(r.returncode, 0)

    def test_missing_input_swap_is_never_fresh(self):
        """The weekly-review P2 #17 regression: one declared-missing input swapped for another declared-missing
        input changes the state hash but produced no explanation, and freshness was derived from the empty
        explanation list — a changed input set reported (True, []). Hash equality is the verdict now, and the
        missing-input swap is named."""
        self.record('--input', 'src/gone-a.c')
        r = run_cli('check', *self.flags('--input', 'src/gone-b.c'))
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn('stale:', r.stdout)
        self.assertIn('missing inputs changed', r.stdout)
        fresh, reasons = content_hash.is_fresh(self.target, self.root, ('src/gone-b.c',))
        self.assertFalse(fresh, reasons)
        self.assertTrue(any('missing inputs changed' in line for line in reasons), reasons)

    def test_module_api(self):
        content_hash.record(self.target, self.root, ('src/a.c',), ('src/*.c',))
        fresh, reasons = content_hash.is_fresh(self.target, self.root, ('src/a.c',), ('src/*.c',))
        self.assertTrue(fresh, reasons)
        (self.root / 'src/a.c').write_text('int main() { return 42; }\n')
        fresh, reasons = content_hash.is_fresh(self.target, self.root, ('src/a.c',), ('src/*.c',))
        self.assertFalse(fresh)
        self.assertIn('changed  src/a.c', reasons)
