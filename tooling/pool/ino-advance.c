// SPDX-License-Identifier: GPL-2.0-or-later
// ino-advance: move a fresh APFS volume's object-id counter (the next st_ino it hands out) to TARGET or above, so that the
// SystemOS copy's entries never share an st_ino with the System copy below it in the k27 union (virt_union_top gives both layers
// the upper volume's st_dev and keeps each volume's own st_ino; two fresh volumes both number from 16 up). One file in DIR is
// created and unlinked until a new file gets st_ino >= TARGET (APFS never hands an object id out twice).
// The same binary runs on the host and on the tablet (tooling/pool/build-pool-manifest.sh builds both tools).
//
//   ino-advance DIR TARGET DEVICE [MAX]
//
// Refuses unless DIR (resolved) is the mount root of DEVICE on an APFS file system (statfs f_mntonname, f_mntfromname,
// f_fstypename): it can only churn the root of a volume the caller names, never a subfolder of another file system.
// MAX (default 10000000) bounds the creates. Prints "INO_ADVANCE_DONE creates=N last_ino=I seconds=S" and exits 0 once
// last_ino >= TARGET; exit 1 on a refusal or an error, 2 on a usage error.
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int number(const char *s, unsigned long long *out)
{
	char *end;
	if (!*s || *s == '-')
		return 0;
	errno = 0;
	*out = strtoull(s, &end, 10);
	return !errno && !*end;
}

int main(int argc, char **argv)
{
	unsigned long long target, max = 10000000ULL, n = 0, last = 0;
	char dir[PATH_MAX], path[PATH_MAX];
	struct statfs sf;
	struct stat st;
	time_t t0 = time(NULL);

	if (argc < 4 || argc > 5 || !number(argv[2], &target) || (argc == 5 && !number(argv[4], &max)) || !max) {
		fprintf(stderr, "usage: ino-advance DIR TARGET DEVICE [MAX]\n");
		return 2;
	}
	if (!realpath(argv[1], dir)) {
		fprintf(stderr, "ino-advance: %s: %s\n", argv[1], strerror(errno));
		return 1;
	}
	if (statfs(dir, &sf) != 0) {
		fprintf(stderr, "ino-advance: statfs %s: %s\n", dir, strerror(errno));
		return 1;
	}
	if (strcmp(sf.f_mntfromname, argv[3]) != 0 || strcmp(sf.f_mntonname, dir) != 0) {
		fprintf(stderr, "refused: %s is on %s mounted on %s, not the mount root of %s\n", dir, sf.f_mntfromname, sf.f_mntonname,
			argv[3]);
		return 1;
	}
	if (strcmp(sf.f_fstypename, "apfs") != 0) {
		fprintf(stderr, "refused: %s is %s, not apfs\n", dir, sf.f_fstypename);
		return 1;
	}
	if (snprintf(path, sizeof path, "%s/.ino-advance-tmp", dir) >= (int)sizeof path) {
		fprintf(stderr, "ino-advance: path too long\n");
		return 1;
	}
	for (;;) {
		int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0600);
		if (fd < 0) {
			fprintf(stderr, "ino-advance: open %s: %s\n", path, strerror(errno));
			return 1;
		}
		if (fstat(fd, &st) != 0) {
			fprintf(stderr, "ino-advance: fstat: %s\n", strerror(errno));
			close(fd);
			unlink(path);
			return 1;
		}
		close(fd);
		if (unlink(path) != 0) {
			fprintf(stderr, "ino-advance: unlink %s: %s\n", path, strerror(errno));
			return 1;
		}
		n++;
		last = (unsigned long long)st.st_ino;
		if (last >= target)
			break;
		if (n >= max) {
			fprintf(stderr, "ino-advance: stopped at max %llu creates, last ino %llu < target %llu\n", n, last, target);
			return 1;
		}
		if (n % 200000 == 0)
			fprintf(stderr, "ino-advance: %llu creates, ino %llu, %ld s\n", n, last, (long)(time(NULL) - t0));
	}
	printf("INO_ADVANCE_DONE creates=%llu last_ino=%llu seconds=%ld\n", n, last, (long)(time(NULL) - t0));
	return 0;
}
