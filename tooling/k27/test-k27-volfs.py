#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Apply k27 patch 0085 (k27-volfs) to a scratch copy of the files it touches and check it.

The XNU source is read only and must carry the k27 series through 0083 (0083's group-wide course in
vfs_getrealpath_with_vp(), which 0085 compiles for the first time). Checks: the kernel config gains macOS's config_volfs;
namei's /.vol translation has the off switch and the union directory case of its cross check; the decision
k27_volgrp_volfs_same() is compiled on the host against a model of the pad's mounts (the SystemOS union over the OS volume,
the owner Data mount, another mount) and run. With --recipes (the bsd/DEVELOPMENT object directory of a kernel built WITH
0085, holding <file>.o.json) both C files are compiled with the kernel's own flags, which must now define CONFIG_VOLFS.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0085-k27-volfs-the-volfs-paths-of-macos-for-every-file-id.patch'
FILES = ['config/MASTER.arm64.bcm2837', 'bsd/vfs/vfs_lookup.c', 'bsd/vfs/vfs_subr.c']

MODEL = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define NULLVP ((vnode_t)0)
#define MNT_UNION 0x20
enum vtype { VNON, VREG, VDIR, VLNK };
typedef struct vnode *vnode_t;
typedef struct mount { unsigned mnt_flag; vnode_t mnt_vnodecovered; } *mount_t;
struct vnode { enum vtype v_type; mount_t v_mount; };
static vnode_t rootvnode;

%(function)s

static int fails;
static void
expect(const char *what, bool got, bool want)
{
	if (got != want) { fprintf(stderr, "FAIL: %%s: %%d, want %%d\n", what, got, want); fails++; }
}

int
main(void)
{
	struct mount lower = { 0, NULLVP }, top = { MNT_UNION, NULLVP }, data = { 0, NULLVP }, other = { 0, NULLVP };
	struct vnode lower_root = { VDIR, &lower }, top_root = { VDIR, &top };
	struct vnode top_dir = { VDIR, &top }, lower_dir = { VDIR, &lower }, lower_file = { VREG, &lower }, top_file = { VREG, &top };
	struct vnode data_dir = { VDIR, &data }, other_dir = { VDIR, &other }, lower_link = { VLNK, &lower };

	top.mnt_vnodecovered = &lower_root;     /* the SystemOS volume is mounted over the OS volume's root, MNT_UNION */
	rootvnode = &top_root;

	expect("OS layer dir named by id, SystemOS dir by path (/System)", k27_volgrp_volfs_same(&top_dir, &lower_dir), true);
	expect("the roots of both layers", k27_volgrp_volfs_same(&top_root, &lower_root), true);
	expect("the same vnode is the caller's own case", k27_volgrp_volfs_same(&lower_dir, &lower_dir), false);
	expect("a lower file shadowed by an upper file", k27_volgrp_volfs_same(&top_file, &lower_file), false);
	expect("upper file for a lower dir", k27_volgrp_volfs_same(&top_file, &lower_dir), false);
	expect("upper dir for a lower file", k27_volgrp_volfs_same(&top_dir, &lower_file), false);
	expect("upper dir for a lower symlink", k27_volgrp_volfs_same(&top_dir, &lower_link), false);
	expect("reversed layers", k27_volgrp_volfs_same(&lower_dir, &top_dir), false);
	expect("Data dir found for a lower dir", k27_volgrp_volfs_same(&data_dir, &lower_dir), false);
	expect("upper dir found for a Data dir", k27_volgrp_volfs_same(&top_dir, &data_dir), false);
	expect("upper dir found for another mount's dir", k27_volgrp_volfs_same(&top_dir, &other_dir), false);
	expect("NULL found", k27_volgrp_volfs_same(NULLVP, &lower_dir), false);
	expect("NULL by id", k27_volgrp_volfs_same(&top_dir, NULLVP), false);
	top.mnt_flag = 0;
	expect("root that is no union", k27_volgrp_volfs_same(&top_dir, &lower_dir), false);
	top.mnt_flag = MNT_UNION;
	top.mnt_vnodecovered = NULLVP;
	expect("union without a covered vnode", k27_volgrp_volfs_same(&top_dir, &lower_dir), false);
	top.mnt_vnodecovered = &lower_root;
	rootvnode = NULLVP;
	expect("no root vnode yet", k27_volgrp_volfs_same(&top_dir, &lower_dir), false);
	if (fails) return 1;
	puts("MODEL-OK");
	return 0;
}
'''


def code_lines(source):
    return [line for line in source.splitlines() if line.strip() and not line.lstrip().startswith(('*', '/*', '//'))]


def filesys_base(config_text):
    match = re.search(r'^#\s*FILESYS_BASE\s*=\s*\[([^\]]*)\]', config_text, re.M)
    return match.group(1).split() if match else []


class VolfsTests(unittest.TestCase):
    xnu = None
    recipes = None

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-volfs-')
        root = Path(cls.scratch.name) / 'xnu'
        cls.baseline = {}
        for rel in FILES:
            dest = root / rel
            dest.parent.mkdir(parents=True, exist_ok=True)
            cls.baseline[rel] = (cls.xnu / rel).read_bytes()
            dest.write_bytes(cls.baseline[rel])
        apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        subprocess.run([*apply, '--check', PATCH], cwd=root, check=True)
        subprocess.run([*apply, PATCH], cwd=root, check=True)
        cls.root = root
        cls.patched = {rel: (root / rel).read_text() for rel in FILES}
        reverse = Path(cls.scratch.name) / 'reverse'
        subprocess.run(['cp', '-R', str(root), str(reverse)], check=True)
        subprocess.run([*apply, '--reverse', PATCH], cwd=reverse, check=True)
        cls.reversed = {rel: (reverse / rel).read_bytes() for rel in FILES}

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_patch_round_trip(self):
        for rel in FILES:
            self.assertEqual(self.reversed[rel], self.baseline[rel], rel)

    def test_patch_touches_these_files_only(self):
        touched = re.findall(r'^diff --git a/(\S+) b/', PATCH.read_text(), re.M)
        self.assertEqual(sorted(touched), sorted(FILES))

    def test_baseline_is_0083(self):
        lookup = self.baseline['bsd/vfs/vfs_lookup.c'].decode()
        self.assertIn('if (k27_volgrp_vget(mp, ino, 0, &vp, ctx, &error)) {', lookup)      # 0083 in vfs_getrealpath_with_vp
        self.assertTrue(self.baseline['bsd/vfs/vfs_subr.c'].decode().rstrip().endswith('return true;\n}'))
        self.assertIn('bool\nk27_volgrp_vget(', self.baseline['bsd/vfs/vfs_subr.c'].decode())
        self.assertNotIn('config_volfs', filesys_base(self.baseline['config/MASTER.arm64.bcm2837'].decode()))

    def test_config_gains_macos_config_volfs(self):
        ours = filesys_base(self.patched['config/MASTER.arm64.bcm2837'])
        macos = filesys_base((self.xnu / 'config/MASTER.arm64.MacOSX').read_text())
        self.assertIn('config_volfs', macos)
        self.assertIn('config_volfs', ours)
        self.assertEqual(ours[:-1], filesys_base(self.baseline['config/MASTER.arm64.bcm2837'].decode()))
        # the option it turns on, in the shared MASTER
        self.assertRegex((self.xnu / 'config/MASTER').read_text(), r'options\s+CONFIG_VOLFS\s.*<config_volfs>')

    def test_namei_switch_and_cross_check(self):
        text = self.patched['bsd/vfs/vfs_lookup.c']
        self.assertIn('static TUNABLE(bool, k27_volfs, "k27-volfs", true);', text)
        tunable = text.index('static TUNABLE(bool, k27_volfs')
        guard = text.rindex('#if CONFIG_VOLFS', 0, tunable)
        self.assertLess(text.index('#endif', guard), tunable + 400)                       # declared inside the first volfs block
        gate = text.index('if (k27_volfs &&\n\t    ndp->ni_pathlen >= VOLFS_MIN_PATH_LEN &&')
        self.assertLess(text.rindex('#if CONFIG_VOLFS', 0, gate), gate)
        self.assertLess(gate, text.index('vfs_getrealpath_with_vp(&cnp->cn_pnbuf[6]'))
        check = text.index('if (ndp->ni_vp != volfs_vp && !k27_volgrp_volfs_same(ndp->ni_vp, volfs_vp)) {')
        self.assertEqual(text[check:check + 200].split('\n')[1].strip(), 'error = ENOENT;')
        self.assertEqual(text.count('k27_volgrp_volfs_same('), 2)                           # the extern and the one use
        self.assertEqual(text.count('ndp->ni_vp != volfs_vp'), 1)

    def function(self):
        text = self.patched['bsd/vfs/vfs_subr.c']
        start = text.index('bool\nk27_volgrp_volfs_same(vnode_t found, vnode_t byid)\n{')
        end = text.index('\n}\n', start) + 3
        return text[start:end]

    def test_decision_runs_on_the_host_model(self):
        src = Path(self.scratch.name) / 'model.c'
        src.write_text(MODEL % {'function': self.function()})
        for extra in ([], ['-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
            exe = Path(self.scratch.name) / 'model'
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', *extra, '-o', str(exe), str(src)], check=True)
            self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), 'MODEL-OK')

    def test_compiles_with_the_kernel_recipes(self):
        if not self.recipes:
            self.skipTest('no --recipes')
        symbols, data = {}, {}
        for rel in ('bsd/vfs/vfs_lookup.c', 'bsd/vfs/vfs_subr.c'):
            name = Path(rel).stem
            entry, _ = json.JSONDecoder().raw_decode((self.recipes / f'{name}.o.json').read_text())
            argv = entry['arguments']
            defines = {a[2:] for a in argv if a.startswith('-D') and len(a) > 2} | {b for a, b in zip(argv, argv[1:]) if a == '-D'}
            self.assertIn('CONFIG_VOLFS', defines, 'recipes of a kernel built without 0085\'s config_volfs')
            original = entry['file']
            self.assertTrue(original.endswith('/' + rel), original)
            patched = str(self.root / rel)
            out = Path(self.scratch.name) / f'{name}.o'
            args, skip = [], False
            for arg in entry['arguments']:
                if skip:
                    skip = False
                elif arg in ('-o', '-MF', '-MT', '-MQ'):
                    skip = True
                elif arg not in ('-MD', '-MMD'):
                    args.append(patched if arg == original else arg)
            self.assertIn(patched, args)
            args[1:1] = ['-iquote', str(Path(original).parent)]
            result = subprocess.run([*args, '-o', str(out)], cwd=entry['directory'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr[-4000:])
            self.assertNotRegex(result.stderr, r'k27_volfs|k27_volgrp|vfs_getrealpath')
            symbols[name] = subprocess.check_output(['nm', str(out)], text=True)
            data[name] = out.read_bytes()
        self.assertIn(b'k27-volfs\0', data['vfs_lookup'])                                   # the volfs block is compiled
        self.assertRegex(symbols['vfs_lookup'], r' U _k27_volgrp_volfs_same\n')
        self.assertRegex(symbols['vfs_lookup'], r' U _k27_volgrp_vget\n')
        self.assertRegex(symbols['vfs_subr'], r' T _k27_volgrp_volfs_same\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source through 0083, before 0085')
    parser.add_argument('--recipes', type=Path, help="bsd/DEVELOPMENT object directory of a kernel built with 0085 (<file>.o.json)")
    args = parser.parse_args()
    VolfsTests.xnu = args.xnu.resolve()
    VolfsTests.recipes = args.recipes
    unittest.main(argv=[__file__], verbosity=2)
