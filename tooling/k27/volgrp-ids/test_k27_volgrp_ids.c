/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test of k27 0083's decisions (k27_volgrp_ids.h, the bytes the kernel includes). The expected values are the ones a Mac's
 * System + Data volume group reported to vgidprobe (private/host-checks/20261129-wechat-ls/probe/mini-vgid-reference.txt). */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "k27_volgrp_ids.h"

static unsigned checks;
#define CHECK(x) do { checks++; if (!(x)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

#define B K27_VG_ID_BASE
#define ALL K27_VG_F_DEFAULT

static void
test_report(void)
{
	/* the Mac: /System inode 23 -> 1152921500311879703, Calculator.app 3370 -> 1152921500311883050, "/" -> 2 */
	CHECK(B == 1152921500311879680ULL);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, 23) == 1152921500311879703ULL);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, 3370) == 1152921500311883050ULL);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 1, 2) == 2);            /* "/" */
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, 2) == 2);            /* the parent of /System */
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 1, 1) == 1);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, 0) == 0);
	/* the pad: the lower layer's Calculator.app 3148, the upper layer's first inode 2000003 */
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, 3148) == B + 3148);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, 2000003) == B + 2000003);
	/* never twice, never past 64 bits */
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, B + 3148) == B + 3148);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, B) == B);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, UINT64_MAX) == UINT64_MAX);
	CHECK(k27_vg_report(ALL, K27_VG_SYSTEM, 0, B - 1) == 2 * B - 1);
	/* the Mac's Data volume: /Applications 2764104 as is, parent 2; its root 1152921500311879682 */
	CHECK(k27_vg_report(ALL, K27_VG_DATA, 0, 2764104) == 2764104);
	CHECK(k27_vg_report(ALL, K27_VG_DATA, 0, 2) == 2);
	CHECK(k27_vg_report(ALL, K27_VG_DATA, 1, 2) == 1152921500311879682ULL);
	CHECK(k27_vg_report(ALL, K27_VG_DATA, 1, 1) == B + 2);          /* the root's parent, 1 from the file system */
	CHECK(k27_vg_report(ALL, K27_VG_DATA, 1, 815835) == 815835);
	CHECK(k27_vg_report(K27_VG_F_IDS, K27_VG_DATA, 1, 2) == 2);     /* without the Data root bit */
	CHECK(k27_vg_report(K27_VG_F_IDS, K27_VG_SYSTEM, 0, 3148) == B + 3148);
	/* off, and other mounts */
	for (int role = K27_VG_NONE; role <= K27_VG_DATA; role++) {
		for (int vroot = 0; vroot < 2; vroot++) {
			CHECK(k27_vg_report(0, role, vroot, 3148) == 3148);
			CHECK(k27_vg_report(K27_VG_F_DATAROOT, role, vroot, 2) == 2);   /* the Data root bit alone is off */
			CHECK(k27_vg_report(ALL, K27_VG_NONE, vroot, 3148) == 3148);
			CHECK(k27_vg_report(ALL, K27_VG_NONE, vroot, 2) == 2);
		}
	}
}

static void
test_native_is_the_inverse(void)
{
	static const uint64_t raws[] = { 0, 1, 2, 3, 16, 3148, 774331, 2000003, 0xFFFFFFFFULL, 0x100000000ULL, B - 1 };
	static const unsigned flagsets[] = { 0, K27_VG_F_IDS, K27_VG_F_DATAROOT, ALL };

	for (unsigned f = 0; f < 4; f++) {
		for (int role = K27_VG_NONE; role <= K27_VG_DATA; role++) {
			for (int vroot = 0; vroot < 2; vroot++) {
				for (unsigned i = 0; i < sizeof(raws) / sizeof(raws[0]); i++) {
					uint64_t raw = raws[i], rep = k27_vg_report(flagsets[f], role, vroot, raw);
					uint64_t back = k27_vg_native(flagsets[f], role, rep);
					if (role == K27_VG_DATA && vroot && raw == 1 && rep != raw) {
						CHECK(back == 2);       /* the Data root's parent comes back as the root */
					} else if (role == K27_VG_SYSTEM && raw == B - 1 && rep != raw) {
						CHECK(back == raw);
					} else {
						CHECK(back == raw);
					}
					CHECK(k27_vg_native(flagsets[f], role, raw) == raw || raw >= B);   /* a native id stays */
				}
			}
		}
	}
	CHECK(k27_vg_native(ALL, K27_VG_SYSTEM, B + 2) == B + 2);       /* never reported for the root union */
	CHECK(k27_vg_native(ALL, K27_VG_DATA, B + 3148) == B + 3148);   /* not the Data mount's: the file system says ENOENT */
	CHECK(k27_vg_native(ALL, K27_VG_NONE, B + 3148) == B + 3148);
}

static void
route_is(unsigned flags, int role, int realfsid, uint64_t id, int want, uint64_t want_native)
{
	uint64_t native = 0xdeadbeef;
	int got = k27_vg_route(flags, role, realfsid, id, &native);

	checks++;
	if (got != want || native != want_native) {
		printf("FAIL route flags %u role %d real %d id %llu: %d native %llu, want %d %llu\n", flags, role, realfsid,
		    (unsigned long long)id, got, (unsigned long long)native, want, (unsigned long long)want_native);
		exit(1);
	}
}

static void
test_route(void)
{
	for (int role = K27_VG_SYSTEM; role <= K27_VG_DATA; role++) {
		/* the Mac, through either fsid: a System id, "/", a Data id */
		route_is(ALL, role, 0, 1152921500311883050ULL, K27_VG_TO_SYSTEM, 3370);
		route_is(ALL, role, 1, 1152921500311883050ULL, K27_VG_TO_SYSTEM, 3370);
		route_is(ALL, role, 0, B + 3148, K27_VG_TO_SYSTEM, 3148);
		route_is(ALL, role, 0, B + 2000003, K27_VG_TO_SYSTEM, 2000003);
		route_is(ALL, role, 0, 2, K27_VG_TO_SYSTEM_ROOT, 2);
		route_is(ALL, role, 1, 2, K27_VG_TO_SAME, 2);           /* FSOPT_ISREALFSID: the named mount's own root */
		route_is(ALL, role, 0, 2764104, K27_VG_TO_DATA, 2764104);
		route_is(ALL, role, 0, 3148, K27_VG_TO_DATA, 3148);     /* the pad's bug: this id is the Data volume's file */
		route_is(ALL, role, 0, 815835, K27_VG_TO_DATA, 815835);
		route_is(ALL, role, 0, 3, K27_VG_TO_DATA, 3);
		route_is(ALL, role, 0, B - 1, K27_VG_TO_DATA, B - 1);
		route_is(ALL, role, 0, B, K27_VG_TO_DATA, B);           /* base + 0 is nobody's: the Data mount says ENOENT */
		route_is(ALL, role, 0, B + 1, K27_VG_TO_SYSTEM, 1);
		route_is(ALL, role, 0, UINT64_MAX, K27_VG_TO_SYSTEM, UINT64_MAX - B);
		route_is(ALL, role, 0, 0, K27_VG_TO_SAME, 0);
		route_is(ALL, role, 0, 1, K27_VG_TO_SAME, 1);
		route_is(K27_VG_F_IDS, role, 0, B + 2, K27_VG_TO_NOENT, B + 2);
		route_is(K27_VG_F_IDS, role, 0, 2, K27_VG_TO_SYSTEM_ROOT, 2);
		route_is(K27_VG_F_IDS, role, 0, B + 3148, K27_VG_TO_SYSTEM, 3148);
		/* off */
		route_is(0, role, 0, B + 3148, K27_VG_TO_SAME, B + 3148);
		route_is(0, role, 0, 2, K27_VG_TO_SAME, 2);
		route_is(K27_VG_F_DATAROOT, role, 0, 3148, K27_VG_TO_SAME, 3148);
	}
	/* the Data root: found through the Data fsid, ENOENT through the System fsid (the Mac) */
	route_is(ALL, K27_VG_DATA, 0, 1152921500311879682ULL, K27_VG_TO_DATA_ROOT, B + 2);
	route_is(ALL, K27_VG_SYSTEM, 0, 1152921500311879682ULL, K27_VG_TO_NOENT, B + 2);
	/* any other mount is never ours */
	route_is(ALL, K27_VG_NONE, 0, B + 3148, K27_VG_TO_SAME, B + 3148);
	route_is(ALL, K27_VG_NONE, 0, 2, K27_VG_TO_SAME, 2);
	route_is(ALL, K27_VG_NONE, 0, 3148, K27_VG_TO_SAME, 3148);
	route_is(ALL, 7, 0, 3148, K27_VG_TO_SAME, 3148);

	/* every reported id finds its way back: report on its mount, route through either fsid, native id on the target */
	static const uint64_t raws[] = { 3, 16, 3148, 774331, 2000003, 0xFFFFFFFFULL };
	for (unsigned i = 0; i < sizeof(raws) / sizeof(raws[0]); i++) {
		for (int via = K27_VG_SYSTEM; via <= K27_VG_DATA; via++) {
			uint64_t native;
			CHECK(k27_vg_route(ALL, via, 0, k27_vg_report(ALL, K27_VG_SYSTEM, 0, raws[i]), &native) == K27_VG_TO_SYSTEM &&
			    native == raws[i]);
			CHECK(k27_vg_route(ALL, via, 0, k27_vg_report(ALL, K27_VG_DATA, 0, raws[i]), &native) == K27_VG_TO_DATA &&
			    native == raws[i]);
		}
	}
}

struct de { uint64_t ino, seekoff; uint16_t reclen, namlen; uint8_t type; char name[11]; };   /* 32 bytes, as a short direntry */

static void
test_direntries(void)
{
	_Static_assert(sizeof(struct de) == 32, "direntry model");
	_Static_assert(__builtin_offsetof(struct de, reclen) == 16 && __builtin_offsetof(struct de, name) == 21, "direntry model");
	static const uint64_t inos[] = { 2000003, 2, 3148, 0, B + 77, 1 };
	static const uint64_t want[] = { B + 2000003, 2, B + 3148, 0, B + 77, 1 };
	enum { N = 6 };
	unsigned char *buf = malloc(N * 32 + 40), *copy = malloc(N * 32 + 40);
	struct de e;

	assert(buf && copy);
	memset(buf, 0xA5, N * 32 + 40);
	for (int i = 0; i < N; i++) {
		memset(&e, 0, sizeof(e));
		e.ino = inos[i]; e.seekoff = 0x1111111111111111ULL * (unsigned)(i + 1); e.reclen = 32; e.namlen = 3; e.type = 4;
		memcpy(e.name, "abc", 4);
		memcpy(buf + i * 32, &e, 32);
	}
	memcpy(copy, buf, N * 32 + 40);
	CHECK(k27_vg_fix_direntries(ALL, buf, N * 32) == N);
	for (int i = 0; i < N; i++) {
		memcpy(&e, buf + i * 32, 32);
		CHECK(e.ino == want[i]);
		memcpy(copy + i * 32, &want[i], 8);     /* nothing but d_ino may differ */
	}
	CHECK(memcmp(buf, copy, N * 32 + 40) == 0);
	/* twice is once; off changes nothing */
	CHECK(k27_vg_fix_direntries(ALL, buf, N * 32) == N && memcmp(buf, copy, N * 32 + 40) == 0);
	CHECK(k27_vg_fix_direntries(0, buf, N * 32) == N && memcmp(buf, copy, N * 32 + 40) == 0);
	/* short and broken buffers: stop, never read or write past len */
	for (uint64_t len = 0; len <= N * 32; len++) {
		unsigned char *tight = malloc(len ? len : 1);   /* the sanitizer sees any access past len */
		assert(tight);
		for (int i = 0; i < N; i++) {
			memset(&e, 0, sizeof(e));
			e.ino = inos[i]; e.reclen = 32;
			if ((uint64_t)i * 32 < len) {
				memcpy(tight + i * 32, &e, (uint64_t)(i + 1) * 32 <= len ? 32 : len - (uint64_t)i * 32);
			}
		}
		CHECK(k27_vg_fix_direntries(ALL, tight, len) == len / 32);
		for (uint64_t i = 0; i < len / 32; i++) {
			memcpy(&e, tight + i * 32, 32);
			CHECK(e.ino == want[i]);
		}
		free(tight);
	}
	{
		unsigned char bad[64];
		memset(bad, 0, sizeof(bad));
		e.ino = 3148; e.reclen = 0; memcpy(bad, &e, 32);        /* reclen 0 would loop */
		CHECK(k27_vg_fix_direntries(ALL, bad, 64) == 0);
		e.reclen = 20; memcpy(bad, &e, 32);                     /* shorter than a record head */
		CHECK(k27_vg_fix_direntries(ALL, bad, 64) == 0);
		e.reclen = 65; memcpy(bad, &e, 32);                     /* past the buffer */
		CHECK(k27_vg_fix_direntries(ALL, bad, 64) == 0);
		memcpy(&e, bad, 32);
		CHECK(e.ino == 3148);
		e.reclen = 64; memcpy(bad, &e, 32);                     /* exactly the buffer */
		CHECK(k27_vg_fix_direntries(ALL, bad, 64) == 1);
		memcpy(&e, bad, 32);
		CHECK(e.ino == B + 3148);
		e.ino = 5; e.reclen = 21; memcpy(bad, &e, 32);          /* odd lengths, unaligned next record */
		e.ino = 6; e.reclen = 43; memcpy(bad + 21, &e, 32);
		CHECK(k27_vg_fix_direntries(ALL, bad, 64) == 2);
		memcpy(&e, bad + 21, 21);
		CHECK(e.ino == B + 6);
	}
	free(buf);
	free(copy);
}

int
main(void)
{
	test_report();
	test_native_is_the_inverse();
	test_route();
	test_direntries();
	printf("k27_volgrp_ids: %u checks OK\n", checks);
	return 0;
}
