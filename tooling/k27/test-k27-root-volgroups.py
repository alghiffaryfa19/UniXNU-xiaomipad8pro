#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Apply k27 patch 0081 to a scratch copy of vfs_attrlist.c and check the paired boot volumes' VOL_CAP_FMT_VOL_GROUPS report.

The XNU source is read only. It must carry the k27 series through 0080 (0079's native_owner_data_systemdata). The policy
function is also compiled on the host against a small mount model and run through every case. With --recipe (an XNU
compile_commands entry for vfs_attrlist.o, e.g. <obj>/bsd/DEVELOPMENT/vfs_attrlist.o.json) the patched copy is compiled with
the kernel's own flags.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0081-k27-root-volgroups-paired-boot-volume-capability.patch'
ATTRLIST = Path('bsd/vfs/vfs_attrlist.c')

HARNESS = r'''
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#define NULLVP ((vnode_t)0)
#define MNTK_SYSTEMDATA 0x%(systemdata)x
typedef struct mount { unsigned mnt_kern_flag; } *mount_t;
typedef struct vnode { mount_t v_mount; } *vnode_t;
static bool k27_root_volgroups;
static volatile int native_owner_data_systemdata;
static vnode_t rootvnode;
static bool
k27_paired_boot_volume(mount_t mnt)
{
%(body)s
}
int main(void)
{
	struct mount root = {0}, data = {MNTK_SYSTEMDATA}, other = {0};
	struct vnode rootvn = {&root};
	int fail = 0;
	for (int tun = 0; tun < 2; tun++) for (int sd = -1; sd < 2; sd++) for (int haveroot = 0; haveroot < 2; haveroot++) {
		k27_root_volgroups = tun; native_owner_data_systemdata = sd; rootvnode = haveroot ? &rootvn : NULLVP;
		bool on = tun && sd == 1;
		bool want_root = on && haveroot, want_data = on, want_other = false;
		if (k27_paired_boot_volume(&root) != want_root || k27_paired_boot_volume(&data) != want_data ||
		    k27_paired_boot_volume(&other) != want_other) {
			printf("FAIL tun=%%d systemdata=%%d rootvnode=%%d\n", tun, sd, haveroot); fail = 1;
		}
	}
	puts(fail ? "FAIL" : "POLICY-OK 12 cases");
	return fail;
}
'''


def code_lines(source):
    source = re.sub(r'/\*.*?\*/', '', source, flags=re.S)
    return [' '.join(code.split()) for line in source.splitlines()
            if (code := line.partition('//')[0].strip())]


def function_body(lines, name):
    start = next(i for i, line in enumerate(lines) if line.startswith(f'{name}(') and not line.endswith(';'))
    while lines[start + 1] != '{':      # a signature over several lines
        assert not lines[start].endswith(';')
        start += 1
    depth, end = 0, start + 1
    for end in range(start + 1, len(lines)):
        depth += lines[end].count('{') - lines[end].count('}')
        if depth == 0:
            break
    return lines[start + 2:end]


class RootVolGroupsTests(unittest.TestCase):
    xnu = None
    recipe = None

    @classmethod
    def setUpClass(cls):
        baseline = (cls.xnu / ATTRLIST).read_bytes()
        cls.baseline = code_lines(baseline.decode())
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-root-volgroups-')
        root = Path(cls.scratch.name)
        dest = root / ATTRLIST
        dest.parent.mkdir(parents=True)
        dest.write_bytes(baseline)
        apply = ['git', '--git-dir=/dev/null', 'apply', '--whitespace=error-all']
        subprocess.run([*apply, '--check', PATCH], cwd=root, check=True)
        subprocess.run([*apply, PATCH], cwd=root, check=True)
        cls.patched_path = dest
        cls.patched = code_lines(dest.read_text())
        reverse = root / 'reverse' / ATTRLIST
        reverse.parent.mkdir(parents=True)
        reverse.write_bytes(dest.read_bytes())
        subprocess.run([*apply, '--reverse', PATCH], cwd=root / 'reverse', check=True)
        cls.round_trip = (baseline, reverse.read_bytes())

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_patch_round_trip(self):
        self.assertEqual(*self.round_trip)

    def test_baseline_never_sets_the_bit(self):
        self.assertFalse(any('VOL_CAP_FMT_VOL_GROUPS' in line for line in self.baseline))

    def test_tunable_is_default_on_and_recorded(self):
        self.assertIn('static TUNABLE(bool, k27_root_volgroups, "k27-root-volgroups", true);', self.patched)
        self.assertIn('extern volatile int native_owner_data_systemdata;', self.patched)
        self.assertIn('volatile int native_root_volgroups = 0;', self.patched)

    def test_0079_exports_the_state_it_depends_on(self):
        kern_exec = code_lines((self.xnu / 'bsd/kern/kern_exec.c').read_text())
        self.assertIn('volatile int native_owner_data_systemdata = -1;', kern_exec)
        self.assertIn('native_owner_data_systemdata = k27_data_systemdata ? 1 : 0;', kern_exec)

    def test_policy_text(self):
        self.assertEqual(function_body(self.patched, 'k27_paired_boot_volume'), [
            'if (!k27_root_volgroups || native_owner_data_systemdata != 1) {',
            'return false;',
            '}',
            'return (mnt->mnt_kern_flag & MNTK_SYSTEMDATA) || (rootvnode != NULLVP && mnt == rootvnode->v_mount);',
        ])

    def test_policy_runs_on_the_host(self):
        text = self.patched_path.read_text()
        start = text.index('k27_paired_boot_volume(mount_t mnt)\n{\n') + len('k27_paired_boot_volume(mount_t mnt)\n{\n')
        body = text[start:text.index('\n}\n', start)]
        flag = re.search(r'#define\s+MNTK_SYSTEMDATA\s+(0x[0-9a-fA-F]+)', (self.xnu / 'bsd/sys/mount_internal.h').read_text())
        src = Path(self.scratch.name) / 'policy.c'
        src.write_text(HARNESS % {'body': body, 'systemdata': int(flag.group(1), 16)})
        exe = Path(self.scratch.name) / 'policy'
        subprocess.run(['cc', '-Wall', '-Werror', '-o', str(exe), str(src)], check=True)
        self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), 'POLICY-OK 12 cases')

    def test_bit_is_set_only_in_the_user_visible_capabilities_fixup(self):
        body = function_body(self.patched, 'getvolattrlist')
        call = body.index('if (k27_paired_boot_volume(mnt)) {')
        end = body.index('}', body.index('}', call) + 1)
        self.assertEqual(body[call + 1:end + 1], [
            'if (!native_root_volgroups) {',
            'native_root_volgroups = 1;',
            'printf("k27: root volgroups: %s reports VOL_CAP_FMT_VOL_GROUPS (fs format caps 0x%x)\\n",',
            'mnt->mnt_vfsstat.f_mntonname, vs.f_capabilities.capabilities[VOL_CAPABILITIES_FORMAT]);',
            '}',
            'vs.f_capabilities.capabilities[VOL_CAPABILITIES_FORMAT] |= VOL_CAP_FMT_VOL_GROUPS;',
            'vs.f_capabilities.valid[VOL_CAPABILITIES_FORMAT] |= VOL_CAP_FMT_VOL_GROUPS;',
            '}',
        ])
        # inside the ATTR_VOL_CAPABILITIES block, after the file system answered and right before the pack
        block = max(i for i, line in enumerate(body[:call]) if line == 'if (alp->volattr & ATTR_VOL_CAPABILITIES) {')
        self.assertLess(body.index('if ((error = vfs_getattr(mnt, &vs, ctx)) != 0) {'), block)
        self.assertEqual(body[end + 1:end + 3], ['ATTR_PACK(&ab, vs.f_capabilities);', 'ab.actual.volattr |= ATTR_VOL_CAPABILITIES;'])
        self.assertEqual(sum('k27_paired_boot_volume(mnt)' in line for line in self.patched), 1)
        self.assertEqual(sum('|= VOL_CAP_FMT_VOL_GROUPS' in line for line in self.patched), 2)

    def test_only_the_declarations_and_getvolattrlist_change(self):
        def strip(lines):
            body = function_body(lines, 'getvolattrlist')
            start = next(i for i, line in enumerate(lines) if line.startswith('getvolattrlist(') and not line.endswith(';'))
            brace = lines.index('{', start)
            return lines[:start] + lines[brace + 1 + len(body):]
        extra = ['static TUNABLE(bool, k27_root_volgroups, "k27-root-volgroups", true);',
                 'extern volatile int native_owner_data_systemdata;',
                 'volatile int native_root_volgroups = 0;',
                 'static bool',
                 'k27_paired_boot_volume(mount_t mnt)',
                 '{', *function_body(self.patched, 'k27_paired_boot_volume'), '}']
        patched = strip(self.patched)
        start = patched.index(extra[0])
        self.assertEqual(patched[start:start + len(extra)], extra)
        self.assertEqual(patched[:start] + patched[start + len(extra):], strip(self.baseline))

    def test_kernel_readers_of_the_capability_keep_vfs_getattr(self):
        # the kernel's own users read the file system's answer (vfs_getattr), which 0081 does not touch: the volfs root lookups
        # (VFS_ROOT or VFS_VGET for object id 2) and bsd_init.c's BaseSystem root pivot (bsdmgroot_bootable)
        users = {}
        for path in sorted((self.xnu / 'bsd').rglob('*.c')):
            text = path.read_text(errors='replace')
            if 'VOL_CAP_FMT_VOL_GROUPS' in text:
                users[path.relative_to(self.xnu).as_posix()] = text.count('VOL_CAP_FMT_VOL_GROUPS')
        self.assertEqual(users, {'bsd/kern/bsd_init.c': 2, 'bsd/vfs/vfs_lookup.c': 2, 'bsd/vfs/vfs_syscalls.c': 2})
        self.assertIn('#define VOL_CAP_FMT_VOL_GROUPS 0x01000000', code_lines((self.xnu / 'bsd/sys/attr.h').read_text()))
        kpi = code_lines((self.xnu / 'bsd/vfs/kpi_vfs.c').read_text())
        self.assertFalse(any('k27_paired_boot_volume' in line or 'native_root_volgroups' in line for line in kpi))

    def test_compiles_with_the_kernel_recipe(self):
        if not self.recipe:
            self.skipTest('no --recipe')
        entry, _ = json.JSONDecoder().raw_decode(self.recipe.read_text())
        original = entry['file']
        out = Path(self.scratch.name) / 'vfs_attrlist.o'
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
        self.assertIn('_native_root_volgroups', symbols)
        self.assertRegex(symbols, r'U _native_owner_data_systemdata')
        self.assertIn(b'k27-root-volgroups\0', out.read_bytes())


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source through 0080, before 0081')
    parser.add_argument('--recipe', type=Path, help="the kernel build's vfs_attrlist.o compile recipe (JSON)")
    args = parser.parse_args()
    RootVolGroupsTests.xnu = args.xnu.resolve()
    RootVolGroupsTests.recipe = args.recipe
    unittest.main(argv=[__file__], verbosity=2)
