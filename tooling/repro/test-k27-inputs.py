#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Offline checks of the standalone input plan and the producing build's record."""

import hashlib
import importlib
import json
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

inputs = importlib.import_module('k27-inputs')


def digest(data):
    return hashlib.sha256(data).hexdigest()


class InputTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix='k27 inputs ')
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.plan_path = self.root / 'plan.json'
        self.record_path = self.root / 'record.json'
        pins_path = self.root / 'pins'
        pins_path.mkdir()
        original = inputs.HERE
        baseline = inputs.read_json(original / 'k27-baseline-patches.json')
        for entry in baseline['upstream'] + baseline['overlay']:
            data = entry['path'].encode()
            self.write(f'baseline/{entry["path"]}', data)
            entry['sha256'] = digest(data)
        (pins_path / 'k27-baseline-patches.json').write_text(json.dumps(baseline))
        here = mock.patch.object(inputs, 'HERE', pins_path)
        here.start()
        self.addCleanup(here.stop)
        self.pins = {
            'k27': {'kernelcache': {'sha256': digest(b'vma2'), 'size': 4}},
            'kernelcache': {'sha256': digest(b'mac17j'), 'size': 6},
        }
        file_inputs = {'base_kc': b'mac17j', 'gop_reference_kc': b'vma2', 'kdk_dmg': b'KDK',
                       'ld_classic': b'ld', 'metal_bridge': b'bridge'}
        spec = {}
        for name, data in file_inputs.items():
            path = self.write(f'external/{name}', data)
            spec[name] = {'path': str(path.relative_to(self.root)), 'sha256': digest(data)}
        (self.root / 'external/ld_classic').chmod(0o755)
        self.products = {
            'kernel': ['kernel'],
            'xnu': ['xnu'],
            'kdk_headers': ['kdk'],
            'headers': ['headers'],
            'fakeroot': ['fakeroot'],
            'recipes': ['obj'],
            'archives': ['lib'],
            'layout_reference_kernel': ['ref'],
            'layout': ['layout'],
        }
        for name in ('kernel', 'xnu/Makefile', 'kdk/include.h', 'headers/A.h', 'headers/B.h',
                     'fakeroot/marker', 'obj/code.o.json', 'obj/code.cpo.json', 'lib/platform.a',
                     'ref', 'layout/segaddrs.sh', 'layout/segaddrs.json'):
            # Both header targets deliberately have identical bytes.
            self.write(f'build checkout/{name}', b'product')
        self.build = self.root / 'build checkout'
        (self.build / 'headers/alias.h').symlink_to('A.h')
        self.plan = {'schema': 1, 'line': 'k273', 'variant': 'native-wc-options',
                     'toolchain': 'fixture Xcode, SDK, clang and ld-classic',
                     'baseline': 'baseline', 'base_series_top': 66, 'build_root': self.build.name,
                     'inputs': spec, 'products': self.products}
        self.save_plan()

    def write(self, relative, data):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        return path

    def save_plan(self):
        self.plan_path.write_text(json.dumps(self.plan))

    def record(self):
        inputs.record_build(self.plan_path, self.record_path, self.plan['line'], self.plan['variant'], self.pins)
        self.trusted = digest(self.record_path.read_bytes())
        return inputs.read_json(self.record_path)

    def verify(self, line=None, variant=None):
        inputs.verify_build(self.plan_path, self.record_path, self.trusted,
                            line or self.plan['line'], variant or self.plan['variant'], self.pins)

    def test_deterministic_build_record_and_ordered_variant(self):
        record = self.record()
        expected = self.trusted
        self.assertEqual(record, self.record())
        self.assertEqual(self.trusted, expected)
        self.verify()
        paths = [entry['path'] for entry in record['patches']]
        splice = next(i for i, name in enumerate(paths) if name.startswith('k273/'))
        self.assertTrue(paths[splice - 1].startswith('k27/0066-'))
        self.assertEqual(paths[splice:splice + 3], [
            'k273/0001-darwin26-syscalls.patch',
            'k273/0002-k273-pipe2-retval-abi.patch',
            'k273/0003-k273-pipe2-clofork.patch',
        ])
        self.assertTrue(paths[splice + 3].startswith('k27/0067-'))
        wc = next(i for i, name in enumerate(paths) if name.startswith('k27/0077-'))
        self.assertTrue(paths[wc + 1].startswith('k27/0078-'))
        self.assertTrue(paths[-1].startswith('armdtplatform/0001-'))
        self.assertEqual(record['sources']['xnu'], inputs.source_pins()['xnu']['commit'])
        self.assertEqual(sorted(record['products']['recipes']), ['obj/code.cpo.json', 'obj/code.o.json'])
        self.assertEqual([record['path'] for record in record['layout_sources']],
                         ['tooling/kc/fileset_kc.py', 'tooling/kc/kc_layout.py', 'tooling/kc/kc-keep.txt'])

    def test_phase_one_layout_record_is_still_verifiable(self):
        record = self.record()
        record.pop('layout_sources')
        patch = next((inputs.REPO / 'patches/k273-kc').glob('0001-*.patch'))
        record['layout_patches'] = [{'path': patch.relative_to(inputs.REPO / 'patches').as_posix(),
                                     'sha256': digest(patch.read_bytes())}]
        self.record_path.write_text(json.dumps(record))
        self.trusted = digest(self.record_path.read_bytes())
        self.verify()

    def test_producer_must_match_the_recorded_paths_and_patch_level(self):
        args = self.plan_path, self.record_path, self.plan['line'], self.plan['variant'], self.pins
        for producer in (('0065', self.build / 'kernel', self.build / 'obj'),
                         ('0066', self.build / 'ref', self.build / 'obj'),
                         ('0066', self.build / 'kernel', self.build / 'xnu')):
            with self.subTest(producer=producer), self.assertRaisesRegex(ValueError, 'producing stage'):
                inputs.record_build(*args, producer)
            self.assertFalse(self.record_path.exists())
        inputs.record_build(*args, ('0066', self.build / 'kernel', self.build / 'obj'))
        self.trusted = digest(self.record_path.read_bytes())
        self.verify()

    def test_legacy_baseline_can_be_replaced_by_local_0053_and_0054(self):
        for n in ('0053', '0054'):
            next((self.root / 'baseline').glob(n + '-*')).unlink()
        self.plan.update(line='k27', variant='native', base_series_top=66)
        self.plan['inputs'].pop('gop_reference_kc')
        self.plan['inputs']['base_kc'] = {'path': 'external/base_kc', 'sha256': digest(b'vma2')}
        self.write('external/base_kc', b'vma2')
        for key in inputs.RELINK_PRODUCTS:
            self.products.pop(key)
        self.save_plan()
        record = self.record()
        self.verify()
        paths = [entry['path'] for entry in record['patches']]
        self.assertTrue(paths[51].startswith('baseline/0052-'))
        self.assertTrue(paths[52].startswith('k27/0053-'))
        self.assertTrue(paths[53].startswith('k27/0054-'))
        self.assertFalse(any(name.startswith(('k273/', 'k27/0077-')) for name in paths))

    def test_wrong_variant_and_line(self):
        self.record()
        with self.assertRaisesRegex(ValueError, 'expected build line/variant k273/native'):
            self.verify(variant='native')
        with self.assertRaisesRegex(ValueError, 'expected build line/variant k27/'):
            self.verify(line='k27')

    def test_bad_or_missing_inputs(self):
        self.record()
        self.write('external/base_kc', b'vma2')
        with self.assertRaisesRegex(ValueError, 'SHA-256 .* differs'):
            self.verify()
        self.plan['inputs']['base_kc']['sha256'] = digest(b'vma2')
        self.save_plan()
        with self.assertRaisesRegex(ValueError, 'official Apple KC pin'):
            self.verify()
        self.write('external/base_kc', b'mac17j')
        self.plan['inputs']['base_kc']['sha256'] = digest(b'mac17j')
        self.save_plan()
        self.write('external/metal_bridge', b'bridgx')
        with self.assertRaisesRegex(ValueError, 'metal_bridge.*SHA-256'):
            self.verify()
        (self.root / 'external/metal_bridge').unlink()
        with self.assertRaisesRegex(ValueError, 'missing regular file.*metal_bridge'):
            self.verify()

    def test_changed_recipe_symlink_or_patch(self):
        self.record()
        recipe = self.write('build checkout/obj/code.o.json', b'changed')
        with self.assertRaisesRegex(ValueError, 'recipes: changed.*obj/code.o.json'):
            self.verify()
        recipe.write_bytes(b'product')
        link = self.build / 'headers/alias.h'
        link.unlink()
        link.symlink_to('B.h')
        with self.assertRaisesRegex(ValueError, 'headers: changed.*headers/alias.h'):
            self.verify()
        link.unlink()
        link.symlink_to('A.h')
        with self.assertRaisesRegex(ValueError, 'SHA-256.* differs'):
            next((self.root / 'baseline').glob('0001-*')).write_bytes(b'changed')
            self.verify()

    def test_record_hash_and_order_are_checked_independently(self):
        record = self.record()
        record['patches'][0], record['patches'][1] = record['patches'][1], record['patches'][0]
        self.record_path.write_text(json.dumps(record))
        with self.assertRaisesRegex(ValueError, 'trusted SHA-256'):
            self.verify()
        self.trusted = digest(self.record_path.read_bytes())
        with self.assertRaisesRegex(ValueError, 'patches.*pinned order'):
            self.verify()

    def test_relocated_recipes_need_a_new_record(self):
        self.record()
        moved = self.root / 'moved'
        shutil.copytree(self.build, moved, symlinks=True)
        self.plan['build_root'] = moved.name
        self.save_plan()
        with self.assertRaisesRegex(ValueError, 'build_root'):
            self.verify()

    def test_cli_rejects_wrong_line_and_modified_kc(self):
        path = self.write('explicit KC.bin', b'mac17j')
        (inputs.HERE / 'pins.json').write_text(json.dumps(self.pins))
        original_script = Path(inputs.__file__)
        script = inputs.HERE / original_script.name
        shutil.copyfile(original_script, script)
        command = [sys.executable, str(script), 'kc']
        good = subprocess.run([*command, 'k273', path], capture_output=True, text=True, timeout=10)
        self.assertEqual(good.returncode, 0, good.stderr)
        bad = subprocess.run([*command, 'k27', path], capture_output=True, text=True, timeout=10)
        self.assertEqual(bad.returncode, 2, bad.stderr)
        self.assertIn('k27 Apple KC', bad.stderr)
        path.write_bytes(b'mac17x')
        bad = subprocess.run([*command, 'k273', path], capture_output=True, text=True, timeout=10)
        self.assertEqual(bad.returncode, 2, bad.stderr)
        self.assertIn('k273 Apple KC', bad.stderr)


if __name__ == '__main__':
    unittest.main()
