// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* On ext2, a directory at the link limit (Ranix and Linux's ext2 driver: 32000,
 * 31998 subdirectories; Linux's ext4 driver on ext2: 65000) takes no more: mkdir there is EMLINK, and so is renaming a
 * directory into it from elsewhere, as Linux (Ranix let the rename through,
 * LTP renameat01). Renaming over an existing subdirectory still works: it adds
 * no link. Run in a directory on ext2 given as argv[1]; on a filesystem
 * without the limit (ext4 dir_nlink) it says so. Slow (32000 mkdirs): run by
 * hand on hardware, not in the suite. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static char base[256];

static void cleanup(int n)
{
	char p[300];
	for (int i = 0; i < n; i++) { snprintf(p, sizeof p, "%s/full/%d", base, i); rmdir(p); }
	snprintf(p, sizeof p, "%s/full/over", base); rmdir(p);
	snprintf(p, sizeof p, "%s/full", base); rmdir(p);
	snprintf(p, sizeof p, "%s/mover", base); rmdir(p);
	snprintf(p, sizeof p, "%s/mover2", base); rmdir(p);
	rmdir(base);
}

int main(int argc, char **argv)
{
	snprintf(base, sizeof base, "%s/emlink.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	struct statvfs sv;
	if (statvfs(argc > 1 ? argv[1] : "/tmp", &sv) == 0 && sv.f_favail < 66000) { puts("OK (not enough inodes here: skipped)"); return 0; }
	char p[300], q[300];
	if (mkdir(base, 0755)) FAIL("mkdir %s: %m", base);
	snprintf(p, sizeof p, "%s/full", base);
	if (mkdir(p, 0755)) FAIL("mkdir full");
	int n = 0;
	for (; n < 70000; n++) {
		snprintf(p, sizeof p, "%s/full/%d", base, n);
		if (mkdir(p, 0755)) break;
	}
	if (n >= 70000 || errno != EMLINK) { cleanup(n); printf("OK (no directory link limit here: %d made)\n", n); return 0; }
	snprintf(p, sizeof p, "%s/mover", base);
	snprintf(q, sizeof q, "%s/full/moved", base);
	if (mkdir(p, 0755)) { cleanup(n); FAIL("mkdir mover"); }
	errno = 0;
	if (rename(p, q) != -1 || errno != EMLINK) { int e = errno; rmdir(q); cleanup(n); FAIL("rename a directory into the full one: errno %d, want EMLINK", e); }
	/* over an existing subdirectory: no new link, so it is allowed */
	snprintf(q, sizeof q, "%s/full/0", base);
	if (rename(p, q)) { cleanup(n); FAIL("rename over an empty subdirectory of the full one: %m"); }
	cleanup(n);
	puts("OK");
	return 0;
}
