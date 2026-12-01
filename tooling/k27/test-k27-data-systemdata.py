#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply k27 patch 0079 to a scratch copy of kern_exec.c and check the Data mount's system-data flag.

The XNU source is read only. It must carry the k27 series through 0078 (0039's native_owner_data_prepare, 0074's
App cryptex view). With --recipe (an XNU compile_commands entry for kern_exec.o, e.g.
<obj>/bsd/DEVELOPMENT/kern_exec.o.json) the patched copy is also compiled with the kernel's own flags.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0079-k27-data-systemdata-root-data-volume-flag.patch'
EXEC = Path('bsd/kern/kern_exec.c')


def code_lines(source):
    source = re.sub(r'/\*.*?\*/', '', source, flags=re.S)
    return [' '.join(code.split()) for line in source.splitlines()
            if (code := line.partition('//')[0].strip())]


def function_body(lines, name):
    start = next(i for i, line in enumerate(lines) if re.fullmatch(rf'{name}\(.*\)', line))
    assert lines[start + 1] == '{'
    depth, end = 0, start + 1
    for end in range(start + 1, len(lines)):
        depth += lines[end].count('{') - lines[end].count('}')
        if depth == 0:
            break
    return lines[start + 2:end]


class DataSystemDataTests(unittest.TestCase):
    xnu = None
    recipe = None

    @classmethod
    def setUpClass(cls):
        baseline = (cls.xnu / EXEC).read_bytes()
        cls.baseline = code_lines(baseline.decode())
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-data-systemdata-')
        root = Path(cls.scratch.name)
        dest = root / EXEC
        dest.parent.mkdir(parents=True)
        dest.write_bytes(baseline)
        apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        subprocess.run([*apply, '--check', PATCH], cwd=root, check=True)
        subprocess.run([*apply, PATCH], cwd=root, check=True)
        cls.patched_path = dest
        cls.patched = code_lines(dest.read_text())
        reverse = root / 'reverse' / EXEC
        reverse.parent.mkdir(parents=True)
        reverse.write_bytes(dest.read_bytes())
        subprocess.run([*apply, '--reverse', PATCH], cwd=root / 'reverse', check=True)
        cls.round_trip = (baseline, reverse.read_bytes())

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_patch_round_trip(self):
        self.assertEqual(*self.round_trip)

    def test_baseline_has_no_flag(self):
        body = function_body(self.baseline, 'native_owner_data_prepare')
        self.assertFalse(any('vfs_setmntsystemdata' in line for line in body))

    def test_tunable_is_default_on_and_recorded(self):
        self.assertIn('static TUNABLE(bool, k27_data_systemdata, "k27-data-systemdata", true);', self.patched)
        self.assertIn('volatile int native_owner_data_systemdata = -1;', self.patched)

    def test_flag_set_only_after_stage_four_and_before_the_firmlinks(self):
        body = function_body(self.patched, 'native_owner_data_prepare')
        stage4 = body.index('if (!error) native_owner_data_stage = 4;')
        self.assertEqual(body[stage4 + 1:stage4 + 7], [
            'if (!error) {',
            'if (k27_data_systemdata) vfs_setmntsystemdata(data_mount);',
            'native_owner_data_systemdata = k27_data_systemdata ? 1 : 0;',
            'printf("k27: data systemdata %d, f_flags_ext 0x%x\\n", native_owner_data_systemdata,',
            'vfs_getextflags(data_mount));',
            '}',
        ])
        self.assertEqual(body[stage4 + 7:stage4 + 10], [
            'if (!error) native_staged_apps_prepare(p, scratch);',
            'if (!error) native_owner_firmlinks_prepare();',
            'if (!error) native_gpu_addon_prepare(p, scratch);',
        ])
        # the mount it marks is the checked Data root's, read before stage 4
        self.assertLess(body.index('mount_t data_mount = vnode_mount(data_root);'), stage4)
        self.assertEqual(sum('vfs_setmntsystemdata' in line for line in self.patched), 1)

    def test_only_the_data_function_changes(self):
        def strip(lines):
            body = function_body(lines, 'native_owner_data_prepare')
            start = next(i for i, line in enumerate(lines) if line.startswith('native_owner_data_prepare('))
            return lines[:start] + lines[start + 2 + len(body):]
        extra = {'static TUNABLE(bool, k27_data_systemdata, "k27-data-systemdata", true);',
                 'volatile int native_owner_data_systemdata = -1;'}
        self.assertEqual([line for line in strip(self.patched) if line not in extra], strip(self.baseline))

    def test_kernel_mechanism(self):
        kpi = code_lines((self.xnu / 'bsd/vfs/kpi_vfs.c').read_text())
        start = kpi.index('vfs_setmntsystemdata(mount_t mp)')
        self.assertEqual(kpi[start + 1:start + 6],
                         ['{', 'mount_lock(mp);', 'mp->mnt_kern_flag |= MNTK_SYSTEMDATA;', 'mount_unlock(mp);', '}'])
        subr = code_lines((self.xnu / 'bsd/vfs/vfs_subr.c').read_text())
        start = subr.index('vfs_getextflags(mount_t mp)')
        self.assertIn('flags_ext |= MNT_EXT_ROOT_DATA_VOL;', subr[start:start + 20])
        self.assertIn('#define MNT_EXT_ROOT_DATA_VOL 0x00000001',
                      code_lines((self.xnu / 'bsd/sys/mount.h').read_text()))
        # MNTK_SYSTEMDATA's other readers: the two statfs name rewrites, and the ext flags
        users = []
        for path in sorted((self.xnu / 'bsd').rglob('*.[ch]')):
            text = path.read_text(errors='replace')
            if 'MNTK_SYSTEMDATA' in text:
                users.append((path.relative_to(self.xnu).as_posix(), text.count('MNTK_SYSTEMDATA')))
        self.assertEqual(users, [('bsd/sys/mount_internal.h', 1), ('bsd/vfs/kpi_vfs.c', 1),
                                 ('bsd/vfs/vfs_subr.c', 1), ('bsd/vfs/vfs_syscalls.c', 2)])

    def test_compiles_with_the_kernel_recipe(self):
        if not self.recipe:
            self.skipTest('no --recipe')
        entry, _ = json.JSONDecoder().raw_decode(self.recipe.read_text())
        original = entry['file']
        out = Path(self.scratch.name) / 'kern_exec.o'
        args, skip = [], False
        for arg in entry['arguments']:
            if skip:
                skip = False
            elif arg in ('-o', '-MF', '-MT', '-MQ'):
                skip = True
            elif arg not in ('-MD', '-MMD'):
                args.append(str(self.patched_path) if arg == original else arg)
        self.assertIn(str(self.patched_path), args)
        args[1:1] = ['-iquote', str(Path(original).parent)]
        subprocess.run([*args, '-o', str(out)], cwd=entry['directory'], check=True)
        symbols = subprocess.check_output(['nm', '-g', str(out)], text=True)
        for name in ('_vfs_setmntsystemdata', '_vfs_getextflags', '_native_owner_data_systemdata'):
            self.assertIn(name, symbols)
        self.assertIn(b'k27-data-systemdata\0', out.read_bytes())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source through 0078, before 0079')
    parser.add_argument('--recipe', type=Path, help="the kernel build's kern_exec.o compile recipe (JSON)")
    args = parser.parse_args()
    DataSystemDataTests.xnu = args.xnu.resolve()
    DataSystemDataTests.recipe = args.recipe
    unittest.main(argv=[__file__], verbosity=2)
