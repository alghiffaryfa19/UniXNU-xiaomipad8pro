/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * k27 0083 (k27-volgrp-ids): the file ids of the paired boot volumes, as an APFS volume group reports and resolves them.
 * Pure decisions, no kernel types: the kernel includes this file as <vfs/k27_volgrp_ids.h>, the host test compiles the same
 * bytes (tooling/k27/volgrp-ids/, test-k27-volgrp-ids.sh).
 *
 * Measured on a Mac (macOS 27, System + Data volume group, vgidprobe):
 *   - a System volume object reports file id = its inode + 0x0FFFFFFF00000000 (st_ino, ATTR_CMN_FILEID, PARENTID, LINKID, d_ino;
 *     OBJID = {low 32 bits, 0x0FFFFFFF}); the root directory "/" reports 2, and so does the parent of its children;
 *   - a Data volume object reports its inode; the Data volume's root directory reports 0x0FFFFFFF00000002 (its children's
 *     parent is 2);
 *   - fsgetpath, /.vol and openbyid resolve every id through the fsid of either volume: an id above the base is the System
 *     volume's, 2 is "/", any other id is the Data volume's. 0x0FFFFFFF00000002 is the Data root through the Data fsid and
 *     ENOENT through the System fsid.
 * So the two volumes share one id space. Here "System" is the root union (the SystemOS volume over the OS volume, whose inode
 * ranges are disjoint) and "Data" is the owner Data mount.
 */
#ifndef K27_VOLGRP_IDS_H
#define K27_VOLGRP_IDS_H

#include <stdint.h>

#define K27_VG_ID_BASE          0x0FFFFFFF00000000ULL
#define K27_VG_ROOT_ID          2ULL

/* k27-volgrp-ids bits */
#define K27_VG_F_IDS            0x1u    /* root union ids above the base; by-id lookups resolve group-wide */
#define K27_VG_F_DATAROOT       0x2u    /* the Data root directory reports base + 2 (needs K27_VG_F_IDS) */
#define K27_VG_F_DEFAULT        (K27_VG_F_IDS | K27_VG_F_DATAROOT)

/* what a mount is to the group */
#define K27_VG_NONE             0
#define K27_VG_SYSTEM           1       /* the root mount, or the mount its union covers */
#define K27_VG_DATA             2       /* the MNTK_SYSTEMDATA mount */

/* where a by-id lookup goes */
#define K27_VG_TO_SAME          0       /* not ours: the caller's own course */
#define K27_VG_TO_SYSTEM_ROOT   1       /* "/" */
#define K27_VG_TO_SYSTEM        2       /* the root union, native id in *native */
#define K27_VG_TO_DATA_ROOT     3       /* the Data mount's root directory */
#define K27_VG_TO_DATA          4       /* the Data mount, native id in *native */
#define K27_VG_TO_NOENT         5

/* The id user space sees for the file system's id raw of an object on a mount of that role (vroot: the mount's root directory). */
static inline uint64_t
k27_vg_report(unsigned flags, int role, int vroot, uint64_t raw)
{
	if (!(flags & K27_VG_F_IDS)) {
		return raw;
	}
	if (role == K27_VG_SYSTEM) {
		return (raw > K27_VG_ROOT_ID && raw < K27_VG_ID_BASE) ? raw + K27_VG_ID_BASE : raw;
	}
	if (role == K27_VG_DATA && vroot && (flags & K27_VG_F_DATAROOT) && (raw == K27_VG_ROOT_ID || raw == 1)) {
		return K27_VG_ID_BASE + K27_VG_ROOT_ID;         /* its own id and its parent's (1 or 2 from the file system) */
	}
	return raw;
}

/* The file system's id for a reported id handed back to the same mount (VFS_VGET): the inverse of k27_vg_report. */
static inline uint64_t
k27_vg_native(unsigned flags, int role, uint64_t id)
{
	if (!(flags & K27_VG_F_IDS)) {
		return id;
	}
	if (role == K27_VG_SYSTEM) {
		return id > K27_VG_ID_BASE + K27_VG_ROOT_ID ? id - K27_VG_ID_BASE : id;
	}
	if (role == K27_VG_DATA && (flags & K27_VG_F_DATAROOT) && id == K27_VG_ID_BASE + K27_VG_ROOT_ID) {
		return K27_VG_ROOT_ID;
	}
	return id;
}

/*
 * A by-id lookup (fsgetpath, /.vol/<fsid>/<id>, openbyid) that named a mount of that role by its fsid. realfsid is
 * FSOPT_ISREALFSID: XNU then takes id 2 as the named mount's own root, also on a Mac.
 */
static inline int
k27_vg_route(unsigned flags, int role, int realfsid, uint64_t id, uint64_t *native)
{
	*native = id;
	if (!(flags & K27_VG_F_IDS) || (role != K27_VG_SYSTEM && role != K27_VG_DATA) || id < K27_VG_ROOT_ID) {
		return K27_VG_TO_SAME;
	}
	if (id == K27_VG_ROOT_ID) {
		return realfsid ? K27_VG_TO_SAME : K27_VG_TO_SYSTEM_ROOT;
	}
	if (id == K27_VG_ID_BASE + K27_VG_ROOT_ID) {
		return ((flags & K27_VG_F_DATAROOT) && role == K27_VG_DATA) ? K27_VG_TO_DATA_ROOT : K27_VG_TO_NOENT;
	}
	if (id > K27_VG_ID_BASE) {
		*native = id - K27_VG_ID_BASE;
		return K27_VG_TO_SYSTEM;
	}
	return K27_VG_TO_DATA;
}

/*
 * getdirentries64 of a root union directory: d_ino of every struct direntry in buf[0..len) as k27_vg_report gives it.
 * Layout: d_ino u64 at 0, d_seekoff u64 at 8, d_reclen u16 at 16, d_namlen u16 at 18, d_type u8 at 20, d_name at 21.
 * Stops at the first record that does not fit. Returns the number of records seen.
 */
static inline unsigned
k27_vg_fix_direntries(unsigned flags, void *buf, uint64_t len)
{
	unsigned char *p = (unsigned char *)buf;
	uint64_t off = 0;
	unsigned n = 0;

	while (len - off >= 21) {
		uint64_t ino, fixed;
		uint16_t reclen;

		__builtin_memcpy(&reclen, p + off + 16, sizeof(reclen));
		if (reclen < 21 || reclen > len - off) {
			break;
		}
		__builtin_memcpy(&ino, p + off, sizeof(ino));
		fixed = k27_vg_report(flags, K27_VG_SYSTEM, 0, ino);
		if (fixed != ino) {
			__builtin_memcpy(p + off, &fixed, sizeof(fixed));
		}
		off += reclen;
		n++;
	}
	return n;
}

#endif /* K27_VOLGRP_IDS_H */
