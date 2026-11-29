#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Apply k27 patch 0083 (k27-volgrp-ids) to a scratch copy of the files it touches and check the kernel side.

The XNU source is read only. It must carry the k27 series through 0082 (0079's native_owner_data_systemdata, 0081's
k27_root_volgroups). The mechanism (the tail 0083 appends to vfs_subr.c) is compiled on the host against a model of the pad's
mounts (the SystemOS union over the OS volume, the owner Data mount, one other mount) and run: roles, reported ids, the by-id
lookups through every fsid, the busy counts. With --recipes (the kernel build's bsd/DEVELOPMENT object directory, holding
<file>.o.json compile recipes) every touched file is compiled with the kernel's own flags.
"""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
PATCH = REPO / 'patches/k27/0083-k27-volgrp-ids-paired-boot-volumes-share-one-file-id-space.patch'
HEADER = REPO / 'tooling/k27/volgrp-ids/k27_volgrp_ids.h'
FILES = ['bsd/kern/kern_exec.c', 'bsd/vfs/kpi_vfs.c', 'bsd/vfs/vfs_attrlist.c', 'bsd/vfs/vfs_lookup.c', 'bsd/vfs/vfs_subr.c',
         'bsd/vfs/vfs_syscalls.c']
MARK = '#include <vfs/k27_volgrp_ids.h>\n\nstatic TUNABLE(uint32_t, k27_volgrp_ids, "k27-volgrp-ids", K27_VG_F_DEFAULT);\n'

MODEL = r'''
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include "k27_volgrp_ids.h"

#define NULLVP ((vnode_t)0)
#define MNTK_SYSTEMDATA 0x%(systemdata)x
#define MNT_UNION 0x%(union)x
#define VROOT 0x%(vroot)x
#define LK_NOWAIT 0x10
typedef uint64_t ino64_t;
typedef struct vfs_context *vfs_context_t;
typedef struct vnode *vnode_t;
typedef struct mount {
	unsigned mnt_kern_flag, mnt_flag;
	struct { struct { int val[2]; } f_fsid; } mnt_vfsstat;
	vnode_t mnt_vnodecovered;
	/* the model */
	const char *name; int busy; bool unmounting; vnode_t root; struct vnode *files; int nfiles;
} *mount_t;
struct vnode { mount_t v_mount; unsigned v_flag; uint64_t ino; int iocount; };
struct vnode_attr { unsigned supported; uint64_t va_fileid, va_linkid, va_parentid; };
enum { BIT_va_fileid = 1, BIT_va_linkid = 2, BIT_va_parentid = 4 };
#define VATTR_IS_SUPPORTED(v, a) (((v)->supported & BIT_##a) != 0)

static bool k27_root_volgroups_model = true;
#define k27_root_volgroups k27_root_volgroups_model
static volatile int native_owner_data_systemdata_model = 1;
#define native_owner_data_systemdata native_owner_data_systemdata_model
static uint32_t k27_volgrp_ids_model = K27_VG_F_DEFAULT;
#define TUNABLE(type, var, name, value) type var ## _unused __attribute__((unused)) = 0
#define k27_volgrp_ids k27_volgrp_ids_model
static vnode_t rootvnode;
static mount_t caller_mp, all_mounts[4];
static int lines;
#define printf(...) ((void)lines++)

static mount_t vnode_mount(vnode_t vp) { return vp->v_mount; }
static int
vfs_busy(mount_t mp, int flags)
{
	if (mp == caller_mp) { fputs("FAIL: vfs_busy of the caller's mount (recursion)\n", stderr); exit(1); }
	if (!(flags & LK_NOWAIT)) { fputs("FAIL: vfs_busy without LK_NOWAIT\n", stderr); exit(1); }
	if (mp->unmounting) return ENOENT;
	mp->busy++;
	return 0;
}
static void
vfs_unbusy(mount_t mp)
{
	if (mp == caller_mp || mp->busy <= 0) { fputs("FAIL: vfs_unbusy unbalanced\n", stderr); exit(1); }
	mp->busy--;
}
static mount_t
mount_lookupby_volfsid(int volfs_id, int withref)
{
	for (int i = 0; i < 4; i++) {
		if (all_mounts[i]->mnt_vfsstat.f_fsid.val[0] == volfs_id && !all_mounts[i]->unmounting) {
			if (!withref) { fputs("FAIL: lookup without a busy reference\n", stderr); exit(1); }
			if (all_mounts[i] == caller_mp) { fputs("FAIL: second busy of the caller's mount\n", stderr); exit(1); }
			all_mounts[i]->busy++;
			return all_mounts[i];
		}
	}
	return NULL;
}
static uint64_t k27_volgrp_native_id(mount_t mp, uint64_t id);
static void
must_be_busy(mount_t mp)
{
	if (mp != caller_mp && mp->busy <= 0) { fprintf(stderr, "FAIL: %%s used without busy\n", mp->name); exit(1); }
}
static int
VFS_ROOT(mount_t mp, vnode_t *vpp, vfs_context_t ctx)
{
	(void)ctx; must_be_busy(mp);
	mp->root->iocount++; *vpp = mp->root;
	return 0;
}
static int
VFS_VGET(mount_t mp, ino64_t ino, vnode_t *vpp, vfs_context_t ctx)
{
	(void)ctx; must_be_busy(mp);
	ino = k27_volgrp_native_id(mp, ino);            /* kpi_vfs.c */
	if (ino >= K27_VG_ID_BASE) { return ENOENT; }   /* the file system knows no such inode */
	if (ino == 2) { mp->root->iocount++; *vpp = mp->root; return 0; }
	for (int i = 0; i < mp->nfiles; i++) {
		if (mp->files[i].ino == ino) { mp->files[i].iocount++; *vpp = &mp->files[i]; return 0; }
	}
	return ENOENT;
}

%(tail)s
#undef printf

static int fails;
#define EXPECT(x) do { if (!(x)) { printf("FAIL line %%d: %%s\n", __LINE__, #x); fails++; } } while (0)
#define B K27_VG_ID_BASE

static struct vnode lower_root, top_root, data_root, other_root;
static struct vnode lower_files[] = { { .ino = 3148 }, { .ino = 774331 }, { .ino = 500000 } };
static struct vnode top_files[] = { { .ino = 2000003 }, { .ino = 2000500 }, { .ino = 500000 } };
static struct vnode data_files[] = { { .ino = 3148 }, { .ino = 815835 }, { .ino = 16 } };
static struct vnode other_files[] = { { .ino = 3148 } };
static struct mount lower = { .name = "lower", .files = lower_files, .nfiles = 3 }, top = { .name = "top", .files = top_files, .nfiles = 3 },
    data = { .name = "data", .files = data_files, .nfiles = 3 }, other = { .name = "other", .files = other_files, .nfiles = 1 };

static void
lookup(mount_t via, uint64_t id, int realfsid, bool want_handled, int want_error, mount_t want_mount, uint64_t want_ino, int line)
{
	vnode_t vp = NULLVP;
	int error = -1;
	bool handled;

	caller_mp = via;
	handled = k27_volgrp_vget(via, id, realfsid, &vp, NULL, &error);
	caller_mp = NULL;
	for (int i = 0; i < 4; i++) {
		if (all_mounts[i]->busy != 0) { printf("FAIL line %%d: %%s left busy %%d\n", line, all_mounts[i]->name, all_mounts[i]->busy); fails++; all_mounts[i]->busy = 0; }
	}
	if (handled != want_handled) { printf("FAIL line %%d: handled %%d\n", line, handled); fails++; return; }
	if (!handled) {
		if (error != -1 || vp != NULLVP) { printf("FAIL line %%d: unhandled lookup wrote its outputs\n", line); fails++; }
		return;
	}
	if (error != want_error) { printf("FAIL line %%d: error %%d, want %%d\n", line, error, want_error); fails++; return; }
	if (error) {
		if (vp != NULLVP) { printf("FAIL line %%d: a vnode with an error\n", line); fails++; }
		return;
	}
	if (vp == NULLVP || vp->v_mount != want_mount || vp->ino != want_ino || vp->iocount != 1) {
		printf("FAIL line %%d: got %%s ino %%llu iocount %%d\n", line, vp ? vp->v_mount->name : "none", vp ? (unsigned long long)vp->ino : 0, vp ? vp->iocount : 0);
		fails++;
	}
	if (vp) vp->iocount = 0;
}
#define LOOKUP(via, id, real, handled, error, mount, ino) lookup(via, id, real, handled, error, mount, ino, __LINE__)

static uint64_t
reported(vnode_t vp, int field, uint64_t raw)
{
	struct vnode_attr va = { .supported = BIT_va_fileid | BIT_va_linkid | BIT_va_parentid, .va_fileid = 7, .va_linkid = 7, .va_parentid = 7 };
	if (field == 0) va.va_fileid = raw; else if (field == 1) va.va_linkid = raw; else va.va_parentid = raw;
	k27_volgrp_report(vp, &va);
	return field == 0 ? va.va_fileid : field == 1 ? va.va_linkid : va.va_parentid;
}

int
main(void)
{
	mount_t mounts[] = { &top, &lower, &data, &other };
	struct vnode *roots[] = { &top_root, &lower_root, &data_root, &other_root };
	for (int i = 0; i < 4; i++) {
		all_mounts[i] = mounts[i];
		mounts[i]->mnt_vfsstat.f_fsid.val[0] = 0x1000003 + i;
		mounts[i]->root = roots[i]; roots[i]->v_mount = mounts[i]; roots[i]->v_flag = VROOT; roots[i]->ino = 2;
		for (int j = 0; j < mounts[i]->nfiles; j++) mounts[i]->files[j].v_mount = mounts[i];
	}
	/* the pad: the SystemOS volume union-mounted over the OS volume's root, rootvnode the upper root; the owner Data mount */
	top.mnt_flag = MNT_UNION; top.mnt_vnodecovered = &lower_root; rootvnode = &top_root;
	data.mnt_kern_flag = MNTK_SYSTEMDATA;
	k27_volgrp_data_volfsid = data.mnt_vfsstat.f_fsid.val[0];

	/* roles */
	EXPECT(k27_volgrp_ids_flags() == K27_VG_F_DEFAULT);
	EXPECT(k27_volgrp_role(&top) == K27_VG_SYSTEM && k27_volgrp_role(&lower) == K27_VG_SYSTEM);
	EXPECT(k27_volgrp_role(&data) == K27_VG_DATA && k27_volgrp_role(&other) == K27_VG_NONE && k27_volgrp_role(NULL) == K27_VG_NONE);
	other.mnt_kern_flag = MNTK_SYSTEMDATA;          /* another Data volume is not the pair's */
	EXPECT(k27_volgrp_role(&other) == K27_VG_NONE);
	other.mnt_kern_flag = 0;
	top.mnt_flag = 0;                               /* a root that is no union: its covered mount is not ours */
	EXPECT(k27_volgrp_role(&top) == K27_VG_SYSTEM && k27_volgrp_role(&lower) == K27_VG_NONE);
	top.mnt_flag = MNT_UNION;

	/* reported ids */
	EXPECT(lines == 0 && native_volgrp_ids == 0);
	EXPECT(reported(&lower_files[0], 0, 3148) == B + 3148 && reported(&lower_files[0], 1, 3148) == B + 3148);
	EXPECT(lines == 1 && native_volgrp_ids == (int)K27_VG_F_DEFAULT);
	EXPECT(reported(&lower_files[0], 2, 25) == B + 25 && reported(&top_files[0], 0, 2000003) == B + 2000003);
	EXPECT(reported(&top_files[0], 2, 2) == 2 && reported(&top_root, 0, 2) == 2 && reported(&top_root, 2, 1) == 1);
	EXPECT(reported(&data_files[0], 0, 3148) == 3148 && reported(&data_files[0], 2, 2) == 2);
	EXPECT(reported(&data_root, 0, 2) == B + 2 && reported(&data_root, 1, 2) == B + 2 && reported(&data_root, 2, 1) == B + 2);
	EXPECT(reported(&other_files[0], 0, 3148) == 3148 && reported(&other_root, 0, 2) == 2);
	EXPECT(lines == 1);
	{       /* an attribute the file system did not return stays untouched */
		struct vnode_attr va = { .supported = BIT_va_fileid, .va_fileid = 3148, .va_linkid = 3148, .va_parentid = 25 };
		k27_volgrp_report(&lower_files[0], &va);
		EXPECT(va.va_fileid == B + 3148 && va.va_linkid == 3148 && va.va_parentid == 25);
	}
	/* VFS_VGET's inverse, per mount */
	EXPECT(k27_volgrp_native_id(&lower, B + 3148) == 3148 && k27_volgrp_native_id(&top, B + 2000003) == 2000003);
	EXPECT(k27_volgrp_native_id(&data, B + 2) == 2 && k27_volgrp_native_id(&data, B + 3148) == B + 3148);
	EXPECT(k27_volgrp_native_id(&other, B + 3148) == B + 3148 && k27_volgrp_native_id(&lower, 3148) == 3148);

	/* by-id lookups through every fsid of the pair */
	mount_t pair[] = { &top, &lower, &data };
	for (int i = 0; i < 3; i++) {
		LOOKUP(pair[i], B + 3148, 0, true, 0, &lower, 3148);       /* Calculator.app: the covered layer */
		LOOKUP(pair[i], B + 2000003, 0, true, 0, &top, 2000003);   /* the top layer */
		LOOKUP(pair[i], B + 774331, 1, true, 0, &lower, 774331);
		LOOKUP(pair[i], B + 999, 0, true, ENOENT, NULL, 0);        /* in neither layer */
		LOOKUP(pair[i], 3148, 0, true, 0, &data, 3148);            /* a bare id is the Data volume's */
		LOOKUP(pair[i], 815835, 0, true, 0, &data, 815835);
		LOOKUP(pair[i], 2000003, 0, true, ENOENT, NULL, 0);        /* a root union inode without the base: not Data's */
		LOOKUP(pair[i], 2, 0, true, 0, &top, 2);                   /* "/" */
		LOOKUP(pair[i], 2, 1, false, 0, NULL, 0);                  /* FSOPT_ISREALFSID: the caller's VFS_ROOT(mp) */
		LOOKUP(pair[i], 0, 0, false, 0, NULL, 0);
		LOOKUP(pair[i], 1, 0, false, 0, NULL, 0);
	}
	LOOKUP(&data, B + 2, 0, true, 0, &data, 2);                    /* the Data root through the Data fsid */
	/* were the layers' inode ranges ever to overlap: the layer the caller named first, else the top one */
	LOOKUP(&lower, B + 500000, 0, true, 0, &lower, 500000);
	LOOKUP(&top, B + 500000, 0, true, 0, &top, 500000);
	LOOKUP(&data, B + 500000, 0, true, 0, &top, 500000);
	LOOKUP(&top, B + 2, 0, true, ENOENT, NULL, 0);
	LOOKUP(&lower, B + 2, 0, true, ENOENT, NULL, 0);
	LOOKUP(&other, B + 3148, 0, false, 0, NULL, 0);
	LOOKUP(&other, 3148, 0, false, 0, NULL, 0);
	LOOKUP(&other, 2, 0, false, 0, NULL, 0);
	/* a mount on its way out answers ENOENT, nothing stays busy */
	data.unmounting = true;
	LOOKUP(&top, 3148, 0, true, ENOENT, NULL, 0);
	data.unmounting = false;
	top.unmounting = true;
	LOOKUP(&data, B + 3148, 0, true, ENOENT, NULL, 0);
	LOOKUP(&data, 2, 0, true, ENOENT, NULL, 0);
	top.unmounting = false;
	lower.unmounting = true;
	LOOKUP(&data, B + 3148, 0, true, ENOENT, NULL, 0);
	LOOKUP(&data, B + 2000003, 0, true, 0, &top, 2000003);
	lower.unmounting = false;
	/* a root that is no union */
	top.mnt_flag = 0;
	LOOKUP(&data, B + 3148, 0, true, ENOENT, NULL, 0);
	LOOKUP(&data, B + 2000003, 0, true, 0, &top, 2000003);
	top.mnt_flag = MNT_UNION;

	/* k27-volgrp-ids=1: no Data root id */
	k27_volgrp_ids_model = K27_VG_F_IDS;
	EXPECT(reported(&data_root, 0, 2) == 2 && reported(&lower_files[0], 0, 3148) == B + 3148);
	LOOKUP(&data, B + 2, 0, true, ENOENT, NULL, 0);
	LOOKUP(&data, B + 3148, 0, true, 0, &lower, 3148);

	/* off: by the tunable (0, or 2 = the Data root bit alone), by 0081's, before 0079 marked the Data mount, without its fsid */
	for (int off = 0; off < 5; off++) {
		k27_volgrp_ids_model = off == 0 ? 0 : off == 1 ? K27_VG_F_DATAROOT : K27_VG_F_DEFAULT;
		k27_root_volgroups_model = off != 2;
		native_owner_data_systemdata_model = off == 3 ? -1 : 1;
		k27_volgrp_data_volfsid = off == 4 ? 0 : data.mnt_vfsstat.f_fsid.val[0];
		EXPECT(k27_volgrp_ids_flags() == 0);
		for (int i = 0; i < 4; i++) {
			EXPECT(k27_volgrp_role(mounts[i]) == K27_VG_NONE);
			LOOKUP(mounts[i], B + 3148, 0, false, 0, NULL, 0);
			LOOKUP(mounts[i], 3148, 0, false, 0, NULL, 0);
			LOOKUP(mounts[i], 2, 0, false, 0, NULL, 0);
			EXPECT(k27_volgrp_native_id(mounts[i], B + 3148) == B + 3148);
			EXPECT(reported(roots[i], 0, 2) == 2 && reported(&mounts[i]->files[0], 0, 3148) == 3148);
		}
	}
	EXPECT(lines == 1);
	puts(fails ? "FAIL" : "MODEL-OK");
	return fails != 0;
}
'''


def code_lines(source):
    source = re.sub(r'/\*.*?\*/', '', source, flags=re.S)
    return [' '.join(code.split()) for line in source.splitlines()
            if (code := line.partition('//')[0].strip())]


class VolgrpIdsTests(unittest.TestCase):
    xnu = None
    recipes = None

    @classmethod
    def setUpClass(cls):
        cls.scratch = tempfile.TemporaryDirectory(prefix='piano-volgrp-ids-')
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
        cls.lines = {rel: code_lines(text) for rel, text in cls.patched.items()}
        reverse = Path(cls.scratch.name) / 'reverse'
        subprocess.run(['cp', '-R', str(root), str(reverse)], check=True)
        subprocess.run([*apply, '--reverse', PATCH], cwd=reverse, check=True)
        cls.reversed = {rel: (reverse / rel).read_bytes() for rel in FILES}
        cls.reverse_header = (reverse / 'bsd/vfs/k27_volgrp_ids.h').exists()

    @classmethod
    def tearDownClass(cls):
        cls.scratch.cleanup()

    def test_patch_round_trip(self):
        self.assertEqual(self.reversed, self.baseline)
        self.assertFalse(self.reverse_header)

    def test_patch_touches_these_files_only(self):
        names = re.findall(r'^diff --git a/(\S+) b/', PATCH.read_text(), flags=re.M)
        self.assertEqual(sorted(names), sorted([*FILES, 'bsd/vfs/k27_volgrp_ids.h']))

    def test_header_is_the_host_tested_one(self):
        self.assertEqual((self.root / 'bsd/vfs/k27_volgrp_ids.h').read_bytes(), HEADER.read_bytes())

    def test_baseline_has_what_0083_builds_on(self):
        attrlist = code_lines(self.baseline['bsd/vfs/vfs_attrlist.c'].decode())
        self.assertIn('static TUNABLE(bool, k27_root_volgroups, "k27-root-volgroups", true);', attrlist)
        self.assertIn('volatile int native_owner_data_systemdata = -1;', code_lines(self.baseline['bsd/kern/kern_exec.c'].decode()))
        for rel in FILES:
            self.assertNotIn('volgrp', self.baseline[rel].decode(errors='replace'))

    def test_tunable_default_and_dependencies(self):
        subr = self.lines['bsd/vfs/vfs_subr.c']
        self.assertIn('static TUNABLE(uint32_t, k27_volgrp_ids, "k27-volgrp-ids", K27_VG_F_DEFAULT);', subr)
        self.assertIn('#define K27_VG_F_DEFAULT (K27_VG_F_IDS | K27_VG_F_DATAROOT)', code_lines(HEADER.read_text()))
        # on only with 0081's pairing: its tunable, 0079's state, and the Data mount's fsid
        start = subr.index('k27_volgrp_ids_flags(void)')
        self.assertEqual(subr[start + 1:start + 7], [
            '{',
            'if (!(k27_volgrp_ids & K27_VG_F_IDS) || !k27_root_volgroups || native_owner_data_systemdata != 1 ||',
            'k27_volgrp_data_volfsid == 0) {',
            'return 0;',
            '}',
            'return k27_volgrp_ids & K27_VG_F_DEFAULT;',
        ])
        attrlist = self.lines['bsd/vfs/vfs_attrlist.c']
        self.assertIn('TUNABLE(bool, k27_root_volgroups, "k27-root-volgroups", true);', attrlist)
        self.assertNotIn('static TUNABLE(bool, k27_root_volgroups, "k27-root-volgroups", true);', attrlist)

    def test_data_fsid_is_recorded_before_the_state_that_switches_on(self):
        lines = self.lines['bsd/kern/kern_exec.c']
        fsid = lines.index('k27_volgrp_data_volfsid = vfs_statfs(data_mount)->f_fsid.val[0];')
        self.assertEqual(lines[fsid + 1], 'if (k27_data_systemdata) vfs_setmntsystemdata(data_mount);')
        self.assertEqual(lines[fsid + 2], 'native_owner_data_systemdata = k27_data_systemdata ? 1 : 0;')

    def test_hooks_are_where_the_ids_leave_and_enter(self):
        kpi = self.lines['bsd/vfs/kpi_vfs.c']
        vget = kpi.index('VFS_VGET(mount_t mp, ino64_t ino, struct vnode **vpp, vfs_context_t ctx)')
        native = kpi.index('ino = (ino64_t)k27_volgrp_native_id(mp, (uint64_t)ino);')
        call = kpi.index('error = (*mp->mnt_op->vfs_vget)(mp, ino, vpp, ctx);')
        self.assertTrue(vget < native < call and call - vget < 16)
        getattr_ = next(i for i, line in enumerate(kpi) if line == 'vnode_getattr(vnode_t vp, struct vnode_attr *vap, vfs_context_t ctx)')
        report = kpi.index('k27_volgrp_report(vp, vap);')
        self.assertLess(kpi.index('error = VNOP_GETATTR(vp, vap, ctx);', getattr_), report)
        self.assertLess(report, kpi.index('vnode_get_va_fsid(struct vnode_attr *vap)'))
        self.assertEqual(sum('k27_volgrp_report(vp, vap);' in line for line in kpi), 1)

        sysc = self.lines['bsd/vfs/vfs_syscalls.c']
        start = sysc.index('vnode_getfromid(int volfs_id, uint64_t objid, vfs_context_t ctx, int realfsid, vnode_t *vpp)')
        hook = sysc.index('if (k27_volgrp_vget(mp, objid, realfsid, &vp, ctx, &error)) {', start)
        self.assertEqual(sysc[hook + 1:hook + 7], ['vfs_unbusy(mp);', 'if (!error) {', '*vpp = vp;', '}', 'return error;', '}'])
        self.assertLess(sysc.index('if ((mp = mount_lookupby_volfsid(volfs_id, 1)) == NULL) {', start), hook)
        self.assertLess(hook, sysc.index('if (objid == 2) {', start))
        rd = sysc.index('if (k27_volgrp_role(vp->v_mount) == K27_VG_SYSTEM) {')
        self.assertEqual(sysc[rd - 1:rd + 6], [
            'if (flags & VNODE_READDIR_EXTENDED) {',
            'if (k27_volgrp_role(vp->v_mount) == K27_VG_SYSTEM) {',
            'error = k27_volgrp_readdir64(vp, auio, flags, eofflag, &numdirent, &context);',
            '} else {',
            'error = vnode_readdir64(vp, auio, flags, eofflag, &numdirent, &context);',
            '}',
            'fp->fp_glob->fg_offset = uio_offset(auio);',
        ])

        lookup = self.lines['bsd/vfs/vfs_lookup.c']
        self.assertEqual(sum('k27_volgrp_vget(' in line for line in lookup), 3)      # the declaration and two calls
        kpi_call = lookup.index('if (k27_volgrp_vget(mp, ino, 1, vpp, ctx, &error)) {')
        self.assertEqual(lookup[kpi_call + 1], '} else if (ino == 2) {')
        volfs = lookup.index('if (k27_volgrp_vget(mp, ino, 0, &vp, ctx, &error)) {')
        self.assertEqual(lookup[volfs + 1:volfs + 3], ['} else if (ino == 2) {', 'struct vfs_attr vfsattr;'])
        self.assertLess(volfs, lookup.index('error = build_path(vp, realpath, (int)bufsize, &length, 0, ctx);'))

        attrlist = self.lines['bsd/vfs/vfs_attrlist.c']
        bulk = attrlist.index('k27_volgrp_role(dvp->v_mount) == K27_VG_SYSTEM) {')
        self.assertEqual(attrlist[bulk - 1], '!(al.commonattr & ATTR_CMN_OBJTYPE) ||')
        self.assertEqual(attrlist[bulk + 1], 'error = ENOTSUP;')
        self.assertLess(attrlist.index('unionread:'), bulk)      # judged again for the covered directory of a union

    def test_readdir_copy_keeps_the_file_systems_offset_and_frees_its_buffer(self):
        text = self.patched['bsd/vfs/vfs_syscalls.c']
        start = text.index('k27_volgrp_readdir64(struct vnode *vp, struct uio *uio, int flags')
        body = code_lines(text[start:text.index('\n}\n', start)])
        self.assertIn('auio->uio_offset = uio->uio_offset;', body)
        self.assertIn('error = VNOP_READDIR(vp, auio, flags, eofflag, numdirent, ctxp);', body)
        fix = body.index('(void)k27_vg_fix_direntries(k27_volgrp_ids_flags(), bufptr, bytesread);')
        self.assertEqual(body[fix + 1], 'error = uiomove((caddr_t)bufptr, (int)bytesread, uio);')
        self.assertIn('uio->uio_offset = auio->uio_offset;', body[fix:])
        self.assertEqual(body.count('kfree_data(bufptr, bufsize);'), 2)
        self.assertEqual(body.count('uio_free(auio);'), 1)
        self.assertEqual(body.count('return vnode_readdir64(vp, uio, flags, eofflag, numdirent, ctxp);'), 2)

    def test_mechanism_runs_on_the_host_model(self):
        text = self.patched['bsd/vfs/vfs_subr.c']
        self.assertEqual(text.count(MARK), 1)
        tail = text[text.index(MARK) + len('#include <vfs/k27_volgrp_ids.h>\n'):]
        tail = tail.replace('extern bool k27_root_volgroups;', '').replace('extern volatile int native_owner_data_systemdata;', '')
        mount_h = (self.xnu / 'bsd/sys/mount_internal.h').read_text()
        defs = {
            'systemdata': int(re.search(r'#define\s+MNTK_SYSTEMDATA\s+(0x[0-9a-fA-F]+)', mount_h).group(1), 16),
            'union': int(re.search(r'#define\s+MNT_UNION\s+(0x[0-9a-fA-F]+)', (self.xnu / 'bsd/sys/mount.h').read_text()).group(1), 16),
            'vroot': int(re.search(r'#define\s+VROOT\s+(0x[0-9a-fA-F]+)', (self.xnu / 'bsd/sys/vnode_internal.h').read_text()).group(1), 16),
            'tail': tail,
        }
        src = Path(self.scratch.name) / 'model.c'
        src.write_text(MODEL % defs)
        for extra in ([], ['-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all']):
            exe = Path(self.scratch.name) / 'model'
            subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror', '-Wno-unused-function', *extra,
                            '-I', str(HEADER.parent), '-o', str(exe), str(src)], check=True)
            self.assertEqual(subprocess.check_output([str(exe)], text=True).strip(), 'MODEL-OK')

    def test_compiles_with_the_kernel_recipes(self):
        if not self.recipes:
            self.skipTest('no --recipes')
        symbols = {}
        for rel in FILES:
            name = Path(rel).stem
            entry, _ = json.JSONDecoder().raw_decode((self.recipes / f'{name}.o.json').read_text())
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
            args[1:1] = ['-I', str(self.root / 'bsd'), '-iquote', str(Path(original).parent)]
            result = subprocess.run([*args, '-o', str(out)], cwd=entry['directory'], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr[-4000:])
            # no warning from the lines 0083 adds
            self.assertNotRegex(result.stderr, r'k27_volgrp|k27_vg_|K27_VG')
            symbols[name] = subprocess.check_output(['nm', str(out)], text=True)
            data = out.read_bytes()
            if name == 'vfs_subr':
                self.assertIn(b'k27-volgrp-ids\0', data)
                self.assertIn(b'k27: volgrp ids: flags 0x%x', data)
        for defined in ('_k27_volgrp_ids_flags', '_k27_volgrp_role', '_k27_volgrp_native_id', '_k27_volgrp_report', '_k27_volgrp_vget'):
            self.assertRegex(symbols['vfs_subr'], rf' T {defined}\n')
        self.assertRegex(symbols['vfs_subr'], r' S _native_volgrp_ids\n')
        self.assertRegex(symbols['vfs_subr'], r' S _k27_volgrp_data_volfsid\n')
        self.assertRegex(symbols['vfs_subr'], r' U _k27_root_volgroups\n')
        self.assertRegex(symbols['vfs_attrlist'], r' S _k27_root_volgroups\n')
        self.assertRegex(symbols['kpi_vfs'], r' U _k27_volgrp_report\n')
        self.assertRegex(symbols['kpi_vfs'], r' U _k27_volgrp_native_id\n')
        self.assertRegex(symbols['vfs_syscalls'], r' U _k27_volgrp_vget\n')
        self.assertRegex(symbols['vfs_lookup'], r' U _k27_volgrp_vget\n')
        self.assertRegex(symbols['kern_exec'], r' U _k27_volgrp_data_volfsid\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('xnu', type=Path, help='read-only k27 XNU source through 0082, before 0083')
    parser.add_argument('--recipes', type=Path, help="the kernel build's bsd/DEVELOPMENT object directory (<file>.o.json)")
    args = parser.parse_args()
    VolgrpIdsTests.xnu = args.xnu.resolve()
    VolgrpIdsTests.recipes = args.recipes
    unittest.main(argv=[__file__], verbosity=2)
