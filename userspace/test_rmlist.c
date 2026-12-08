/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A listing that removes as it reads, as rm -r does, must see every name once.
 * tmpfs and ramfs gave readdir positions by index, so each unlink moved the
 * rest back by one and the next getdents skipped as many: rm -rf of 3000 files
 * left 1468 ("Directory not empty"). For each directory given: 3000 files,
 * then readdir + unlink in libc's batches until nothing is left; then 3000
 * again, listed while 3000 more are created and some of the old ones removed
 * ahead of the listing: each old name that stayed is seen exactly once.
 *   test_rmlist DIR...   (each on a different filesystem)
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define NF 3000
static int fails;

static int make(const char *dir, const char *pfx, int n)
{
	char p[512];
	for (int i = 0; i < n; i++) {
		snprintf(p, sizeof p, "%s/%s%d", dir, pfx, i);
		int fd = open(p, O_CREAT | O_WRONLY, 0600);
		if (fd < 0) { printf("FAIL %s: create %s: %s\n", dir, p, strerror(errno)); return -1; }
		close(fd);
	}
	return 0;
}

static void one(const char *base)
{
	char dir[256], p[512];
	snprintf(dir, sizeof dir, "%s/rmlist.%d", base, (int)getpid());
	if (mkdir(dir, 0700) != 0) { printf("FAIL %s: mkdir: %s\n", base, strerror(errno)); fails++; return; }
	if (make(dir, "f", NF)) { fails++; return; }
	/* rm -r */
	DIR *d = opendir(dir);
	struct dirent *de;
	int removed = 0;
	while (d && (de = readdir(d))) {
		if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
		snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
		if (unlink(p) == 0) removed++;
	}
	if (d) closedir(d);
	if (removed != NF) { printf("FAIL %s: removing while listing took %d of %d names\n", base, removed, NF); fails++; }
	/* created while listed */
	if (make(dir, "o", NF)) { fails++; goto out; }
	static int seen[NF];
	memset(seen, 0, sizeof seen);
	d = opendir(dir);
	int k = 0, gone = 0;
	while (d && (de = readdir(d))) {
		int i;
		if (sscanf(de->d_name, "o%d", &i) == 1 && i >= 0 && i < NF) seen[i]++;
		if (k < NF) { snprintf(p, sizeof p, "%s/n%d", dir, k++); close(open(p, O_CREAT | O_WRONLY, 0600)); }
		if (k % 7 == 0 && gone < NF / 10) {   /* an old one goes, from the far end */
			int v = NF - 1 - gone++;
			snprintf(p, sizeof p, "%s/o%d", dir, v);
			if (unlink(p) == 0 && !seen[v]) seen[v] = 1;   /* gone before the listing got there */
		}
	}
	if (d) closedir(d);
	int bad = 0, first = -1;
	for (int i = 0; i < NF; i++) if (seen[i] != 1) { bad++; if (first < 0) first = i; }
	if (bad) { printf("FAIL %s: %d old names not seen exactly once while names were created (o%d: %d)\n", base, bad, first, seen[first]); fails++; }
out:
	d = opendir(dir);   /* clean up, in as many passes as it takes */
	for (int pass = 0; d && pass < 20; pass++) {
		int any = 0;
		rewinddir(d);
		while ((de = readdir(d))) {
			if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
			snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
			unlink(p); any = 1;
		}
		if (!any) break;
	}
	if (d) closedir(d);
	if (rmdir(dir) != 0) { printf("FAIL %s: rmdir after: %s\n", base, strerror(errno)); fails++; }
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) one(argv[i]);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
