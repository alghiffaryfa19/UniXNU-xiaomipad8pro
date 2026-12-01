#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026, Leo Zhang. All rights reserved.
"""Host fixtures for the standalone kernel recipe and patch transaction."""

import hashlib
import importlib
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
import unittest

driver = importlib.import_module('build-kernel')
source = driver.source
REPO = source.REPO


def entry(path, content):
    return {'path': path, 'sha256': hashlib.sha256(content).hexdigest()}


class KernelTests(unittest.TestCase):
    def setUp(self):
        tmp = TemporaryDirectory(prefix='piano-kernel-test-')
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name).resolve()

    def test_dry_run_selects_the_lines_and_variants_without_creating_a_tree(self):
        root = self.root / 'unused'
        env = {key: value for key, value in os.environ.items()
               if not key.startswith(('PIANO_', 'K27_', 'K273_'))}
        env.update(K27_BUILD_ROOT=str(root), PIANO_K27_TREE=str(root / 'missing'), HOME=str(self.root))
        for line in ('k27', 'k273'):
            wrapper = REPO / ('tooling/ci/k27-kernel.sh' if line == 'k27' else 'tooling/k273/prepare-k27-tree.sh')
            for wc in (False, True):
                for options in (False, True):
                    with self.subTest(line=line, wc=wc, options=options):
                        result = subprocess.check_output(['bash', wrapper, '--dry-run'], env=dict(
                            env, PIANO_K27_GPU_TIER_WC=str(int(wc)), PIANO_K27_ARMDT_OPTIONS=str(int(options))), text=True)
                        plan = json.loads(result)
                        self.assertEqual(plan['line'], line)
                        paths = [patch['path'] for patch in plan['patches']]
                        self.assertEqual([int(Path(path).name[:4]) for path in paths[:54]], list(range(1, 55)))
                        self.assertTrue(all(path.startswith('k27-baseline/') for path in paths[49:52]))
                        self.assertTrue(all(path.startswith('k27/') for path in paths[52:54]))
                        self.assertEqual(any(path.startswith('k27/0077-') for path in paths), wc)
                        self.assertEqual(any(path.startswith('k27/0078-') for path in paths), line == 'k273')
                        self.assertEqual(paths[-1].startswith('armdtplatform/'), options)
                        self.assertIn('armcpu/0001-piano-runtime-spi-affinity.patch', paths)
                        if line == 'k273':
                            relink = paths.index('k273/0001-darwin26-syscalls.patch')
                            self.assertTrue(paths[relink - 1].startswith('k27/0066-'))
                            self.assertEqual(paths[relink + 1], 'k273/0002-k273-pipe2-retval-abi.patch')
                            self.assertEqual(paths[relink + 2], 'k273/0003-k273-pipe2-clofork.patch')
                            self.assertTrue(paths[relink + 3].startswith('k27/0067-'))
                        self.assertFalse(root.exists())

    def test_kernel_wrapper_limits_legacy_writes_to_an_explicit_k27_dir(self):
        wrapper = REPO / 'tooling/ci/k27-kernel.sh'
        env = {key: value for key, value in os.environ.items() if not key.startswith(('PIANO_', 'K27_'))}
        env.update(PIANO_K27_TREE=str(self.root / 'existing-legacy-recipes'), HOME=str(self.root))
        result = subprocess.check_output(['bash', wrapper, '--dry-run'], env=env, text=True)
        self.assertEqual(json.loads(result)['line'], 'k27')
        self.assertFalse((self.root / 'existing-legacy-recipes').exists())

    def test_verified_checkout_is_reproducible_and_read_only_on_retry(self):
        upstream = self.root / 'upstream'
        upstream.mkdir()
        source.git(upstream, 'init', '-q')
        tracked = upstream / 'text'
        tracked.write_text('before\n')
        source.git(upstream, 'add', 'text')
        source.git(upstream, 'commit', '-qm', 'original')
        commit = source.revision(upstream, 'HEAD')
        digest = source.tree_sha256(upstream, commit)
        tracked.write_text('after\n')
        change = source.git(upstream, 'diff', '--', 'text', capture=True)
        baseline = self.root / 'baseline'
        baseline.mkdir()
        patch = baseline / '01.patch'
        patch.write_bytes(change)
        # A dirty source mirror should still yield the pinned Git commit.
        tracked.write_text('external edit\n')
        plan = {'xnu': {'commit': commit, 'sha256': digest}, 'baseline_commit': commit,
                'patches': [entry('baseline/01.patch', change)]}
        first, second = self.root / 'first', self.root / 'second'
        with self.assertRaisesRegex(ValueError, 'outside the input directories'):
            source.stage(upstream / 'nested', plan, str(upstream), baseline)
        with self.assertRaisesRegex(ValueError, 'XNU source commit or tree SHA-256'):
            source.stage(first, dict(plan, xnu=dict(plan['xnu'], sha256='0' * 64)), str(upstream), baseline)
        self.assertFalse(first.exists())
        patch.write_bytes(change + b'\n')
        with self.assertRaisesRegex(ValueError, 'patch SHA-256'):
            source.stage(first, plan, str(upstream), baseline)
        self.assertFalse(first.exists())

        bad = change.replace(b'-before', b'-missing')
        patch.write_bytes(bad)
        with self.assertRaisesRegex(ValueError, 'patch does not apply'):
            source.stage(first, dict(plan, patches=[entry('baseline/01.patch', bad)]), str(upstream), baseline)
        self.assertFalse(first.exists())
        patch.write_bytes(change)
        initial = source.stage(first, plan, str(upstream), baseline)
        self.assertEqual(initial, source.stage(second, plan, str(upstream), baseline))
        self.assertEqual(initial, source.stage(first, plan, str(upstream), baseline))
        self.assertEqual((first / 'text').read_text(), 'after\n')
        self.assertEqual(tracked.read_text(), 'external edit\n')
        (first / 'text').write_text('unexpected edit\n')
        with self.assertRaisesRegex(ValueError, 'checkout is dirty'):
            source.stage(first, plan, str(upstream), baseline)

    def test_kext_header_scope_and_digest(self):
        for name in driver.KEXT_HEADERS:
            header = self.root / name / 'input.h'
            header.parent.mkdir(parents=True)
            header.write_text(name)
        digest = driver.tree_digest(self.root, driver.KEXT_HEADERS)
        (self.root / 'unrelated').write_text('outside the include sets')
        self.assertEqual(digest, driver.tree_digest(self.root, driver.KEXT_HEADERS))
        (self.root / 'inc-hid/input.h').write_text('changed')
        self.assertNotEqual(digest, driver.tree_digest(self.root, driver.KEXT_HEADERS))
        (self.root / 'inc-gfx/link.h').symlink_to('../unrelated')
        with self.assertRaisesRegex(ValueError, 'outside the verified header tree'):
            driver.tree_digest(self.root, driver.KEXT_HEADERS)

    def test_native_kext_consumes_explicit_recipe_directory(self):
        recipe_dir = self.root / 'recipes'
        for original, path in (('old.cpp', driver.CPP_RECIPE), ('old.c', driver.C_RECIPE)):
            recipe = recipe_dir / path
            recipe.parent.mkdir(parents=True)
            recipe.write_text(json.dumps({
                'file': original, 'directory': str(self.root),
                'arguments': [sys.executable, 'compile.py', original, '-o', 'old.o', '-MJ', 'ignored.json'],
            }))
        (self.root / 'compile.py').write_text(
            'from pathlib import Path\nimport sys\n'
            'assert "ignored.json" not in sys.argv\n'
            'Path(sys.argv[3]).write_bytes(Path(sys.argv[1]).read_bytes())\n'
        )
        sample = self.root / 'test.c'
        sample.write_text('fixture')
        output = self.root / 'objects'
        compiler = REPO / 'tooling/k27/build-native-kext.py'
        subprocess.run([sys.executable, compiler, 'Test', sample, '--out', 'objects', '--recipe-dir', recipe_dir],
                       cwd=self.root, env=dict(os.environ, PIANO_K27_TREE='/missing'), check=True)
        self.assertEqual((output / 'test.o').read_text(), 'fixture')
        self.assertEqual(json.loads((output / 'objects.json').read_text()), [str(output / 'test.o')])


if __name__ == '__main__':
    unittest.main()
