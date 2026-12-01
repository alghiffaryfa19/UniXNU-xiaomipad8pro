#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the two ESP builders against synthetic XML and binary-plist KCs."""

import contextlib
import importlib.util
import io
import os
import plistlib
import shutil
import sys
import tempfile
import unittest
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

PERSIST = Path(__file__).resolve().parents[1] / 'persist'


def load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


fixtures = load('esp_fixtures', PERSIST / 'test-k273-only.py')
builder = load('persistent_esp', PERSIST / 'build-esp.py')
common = fixtures.common


@unittest.skipUnless(shutil.which('mformat') and shutil.which('mcopy'), 'mtools required')
class ESPKernelGates(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.kc = self.root / 'test.macho'
        self.good = fixtures.make_kc([], [])
        self.binary = fixtures.make_kc([], [], fmt=plistlib.FMT_BINARY)
        self.kc.write_bytes(self.good)
        self.adt = self.root / 'test.adt'
        self.adt.write_bytes(fixtures.make_adt(common.OLD_DARWINBOOT_WINDOW_MAX))

    def test_persistent_builder_rejects_primary_and_previous_before_formatting(self):
        prev = self.root / 'previous.macho'
        prev.write_bytes(self.good)
        seed = self.root / 'seed.img'
        seed.write_bytes(fixtures.make_seed(common.INSTALLED_STORE_PAGES * common.LBA))
        trust = self.root / 'trustcache'
        trust.write_bytes(b'test trust')
        out = self.root / 'esp'
        args = ['build-esp.py', '--profile', 'base', '--kc', str(self.kc), '--adt', str(self.adt), '--trust', str(trust),
                '--seed', str(seed), '--prev-kc', str(prev), '--out', str(out), '--name', 'test']
        # Inputs unrelated to packaging normally come from the separately pinned UniXNU tree.
        ram = SimpleNamespace(K27_ARGS=[], fast_boot=lambda base, *_: base, deny_exec=lambda base, *_: base,
                              boot_args_module=lambda: SimpleNamespace(check_userland=lambda *_, **__: None))
        env = {k: v for k, v in os.environ.items() if not k.startswith('PIANO_')}
        with (mock.patch.object(sys, 'argv', args), mock.patch.dict(os.environ, dict(env, HOME=str(self.root)), clear=True),
              mock.patch.object(common, 'ram_images', return_value=ram), contextlib.redirect_stdout(io.StringIO()),
              contextlib.redirect_stderr(io.StringIO())):
            builder.main()
            image = out / 'test.img'
            record = (out / 'test.json').read_bytes()
            digest = common.sha(image)
            files = common.fat32_read(image)['files']
            self.assertEqual(files['EFI/UniXNU/Payloads/kernel.macho'], self.good)
            self.assertEqual(files['EFI/UniXNU/Payloads/previous/kernel.macho'], self.good)
            for path in (self.kc, prev):
                with self.subTest(path=path.name), mock.patch.object(builder, 'mtools') as mtools:
                    path.write_bytes(self.binary)
                    with self.assertRaisesRegex(SystemExit, 'bplist00'):
                        builder.main()
                    mtools.assert_not_called()
                    path.write_bytes(self.good)
            self.assertEqual(common.sha(image), digest)
            self.assertEqual((out / 'test.json').read_bytes(), record)

    def test_k273_rejects_binary_in_replacement_and_inherited_collection(self):
        _, inputs, _ = fixtures.make_dual(self.root, 'base', fixtures.line_273())
        code, log = fixtures.build(self.root, 'base', '--name', 'test')
        self.assertEqual(code, 0, log)
        image = self.root / 'test.img'
        digest = common.sha(image)
        self.kc.write_bytes(self.binary)
        code, log = fixtures.build(self.root, 'base', '--name', 'test', '--kc', str(self.kc), '--adt', str(self.adt), expect=1)
        self.assertNotEqual(code, 0)
        self.assertIn('bplist00', log)
        self.assertEqual(common.sha(image), digest)
        fixtures.make_dual(self.root, 'binary', fixtures.line_273(), dict(inputs, kc273=self.binary))
        code, log = fixtures.build(self.root, 'binary', '--name', 'no-output', expect=1)
        self.assertNotEqual(code, 0)
        self.assertIn('bplist00', log)
        self.assertFalse(list(self.root.glob('no-output.*')))


if __name__ == '__main__':
    unittest.main()
