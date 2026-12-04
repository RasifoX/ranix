// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A large directory stays exact and fast (ext2's dirhash; tmpfs and ramfs
 * namedir, where 16000 subdirectories took 15.9 s).
 * Usage: test_ext2bigdir DIR. In DIR/bigdir.PID: 20000 random creates, unlinks,
 * renames (to a new name and over an existing one), mkdir/rmdir and links,
 * names of 1 to 200 bytes, each checked against a model of what must be there;
 * every 2500 operations every name is stat'ed, absent names are ENOENT, and a
 * readdir lists exactly the model; ENOSPC is an answer too (a small disk).
 * Then 16000 subdirectories (fewer, or plain files, as the disk's free inodes
 * and blocks allow) are made, stat'ed and removed within 15 s for 16000
 * (Ranix took 83 s, Linux ext2 0.84 s on the same disk image: LTP rename11
 * and renameat01 ran out of time). The directory is removed however it ends. OK. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#define MAXN 6000
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static char *names[MAXN];       /* the model: name -> kind (0 absent, 1 file, 2 dir) */
static int kind[MAXN];
static unsigned long long rng = 88172645463325252ULL;
static unsigned rnd(unsigned n) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (unsigned)(rng % n); }
static char dir[512];
static void cleanup(void) { char c[600]; if (chdir("/") == 0) { snprintf(c, sizeof c, "rm -rf %s", dir); (void)!system(c); } }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int check_all(void)
{
	struct stat st;
	int live = 0;
	for (int i = 0; i < MAXN; i++) {
		int r = lstat(names[i], &st);
		if (kind[i] && r) FAIL("%s missing (errno %d)", names[i], errno);
		if (!kind[i] && (r == 0 || errno != ENOENT)) FAIL("%s present, should be gone", names[i]);
		if (kind[i] == 2 && !S_ISDIR(st.st_mode)) FAIL("%s not a directory", names[i]);
		live += kind[i] != 0;
	}
	DIR *d = opendir(".");
	if (!d) FAIL("opendir");
	int seen = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		int idx = atoi(e->d_name + 1);   /* names start "n<index>_" */
		if (e->d_name[0] != 'n' || idx < 0 || idx >= MAXN || strcmp(names[idx], e->d_name) || !kind[idx])
			FAIL("readdir shows %s", e->d_name);
		seen++;
	}
	closedir(d);
	if (seen != live) FAIL("readdir %d names, model %d", seen, live);
	return 0;
}

int main(int argc, char **argv)
{
	snprintf(dir, sizeof dir, "%s/bigdir.%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
	if (mkdir(dir, 0755) || chdir(dir)) FAIL("mkdir %s: errno %d", dir, errno);
	atexit(cleanup);
	for (int i = 0; i < MAXN; i++) {   /* index first, then padding to a random length */
		int len = 1 + (int)rnd(200);
		names[i] = malloc(256);
		int n = snprintf(names[i], 256, "n%d_", i);
		while (n < len) names[i][n++] = (char)('a' + rnd(26));
		names[i][n] = 0;
	}
	for (int op = 0; op < 20000; op++) {
		int i = (int)rnd(MAXN), j = (int)rnd(MAXN);
		switch (rnd(6)) {
		case 0: case 1: {   /* create */
			int fd = open(names[i], O_CREAT | O_EXCL | O_WRONLY, 0644);
			if (fd < 0 && !kind[i] && errno == ENOSPC) break;
			if (kind[i] ? !(fd < 0 && errno == EEXIST) : fd < 0) FAIL("create %s: fd %d errno %d, kind %d", names[i], fd, errno, kind[i]);
			if (fd >= 0) { close(fd); kind[i] = 1; }
			break; }
		case 2: {   /* unlink or rmdir */
			int r = kind[i] == 2 ? rmdir(names[i]) : unlink(names[i]);
			if (kind[i] ? r != 0 : !(r < 0 && errno == ENOENT)) FAIL("remove %s: %d errno %d", names[i], r, errno);
			kind[i] = 0;
			break; }
		case 3: {   /* rename, to a new name or over a file */
			if (i == j || kind[i] != 1 || kind[j] == 2) break;
			if (rename(names[i], names[j])) { if (errno == ENOSPC) break; FAIL("rename %s -> %s: errno %d", names[i], names[j], errno); }
			kind[j] = 1; kind[i] = 0;
			break; }
		case 4: {   /* mkdir */
			int r = mkdir(names[i], 0755);
			if (r && !kind[i] && errno == ENOSPC) break;
			if (kind[i] ? !(r < 0 && errno == EEXIST) : r != 0) FAIL("mkdir %s: %d errno %d", names[i], r, errno);
			if (!r) kind[i] = 2;
			break; }
		case 5: {   /* link */
			if (i == j || kind[i] != 1 || kind[j]) break;
			if (link(names[i], names[j])) { if (errno == ENOSPC) break; FAIL("link %s -> %s: errno %d", names[i], names[j], errno); }
			kind[j] = 1;
			break; }
		}
		if (op % 2500 == 2499 && check_all()) return 1;
	}
	if (check_all()) return 1;
	for (int i = 0; i < MAXN; i++)
		if (kind[i] && (kind[i] == 2 ? rmdir(names[i]) : unlink(names[i]))) FAIL("cleanup %s: errno %d", names[i], errno);

	/* as many as the disk holds: a directory takes an inode and a block */
	struct statvfs sv;
	if (statvfs(".", &sv)) FAIL("statvfs");
	long n = 16000, inodes = (long)sv.f_ffree - 200, blocks = (long)sv.f_bavail - 200;
	if (n > inodes) n = inodes;
	int dirs = blocks >= n;
	if (n < 1000) FAIL("only %ld free inodes", inodes);
	double t0 = now();
	char b[32];
	for (long i = 0; i < n; i++) {
		snprintf(b, sizeof b, "d%06ld", i);
		int fd = dirs ? mkdir(b, 0755) : open(b, O_CREAT | O_EXCL | O_WRONLY, 0644);
		if (fd < 0) FAIL("make %s: errno %d", b, errno);
		if (!dirs) close(fd);
	}
	struct stat st;
	for (long i = 0; i < n; i++) { snprintf(b, sizeof b, "d%06ld", i); if (stat(b, &st)) FAIL("stat %s", b); }
	snprintf(b, sizeof b, "d%06ld", n);
	if (stat(b, &st) == 0 || errno != ENOENT) FAIL("absent name found");
	for (long i = n - 1; i >= 0; i--) {
		snprintf(b, sizeof b, "d%06ld", i);
		if (dirs ? rmdir(b) : unlink(b)) FAIL("remove %s: errno %d", b, errno);
	}
	double secs = now() - t0;
	if (chdir("..") || rmdir(dir)) FAIL("rmdir %s: errno %d", dir, errno);
	if (secs > 15.0 * n / 16000 + 1) FAIL("%ld %s took %.1f s", n, dirs ? "subdirectories" : "files", secs);
	printf("%ld %s: %.2f s\nOK\n", n, dirs ? "subdirectories" : "files", secs);
	return 0;
}
