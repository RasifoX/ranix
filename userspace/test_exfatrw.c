// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* test_exfatrw DIR: the namespace and data operations a writable exFAT must do,
 * through the C library on DIR (a directory of any writable filesystem, an exFAT
 * mount on Ranix): create, a write that grows a file, ftruncate and truncate
 * both ways (the grown part reads zero), rename in and across directories and
 * over an existing file, mkdir, rmdir (ENOTEMPTY while it holds a name), unlink,
 * a file unlinked while open, everything read back. Assumes nothing of the
 * names' case or of the mode bits. Prints OK last. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define CHECK(c, ...) do { if (!(c)) FAIL(__VA_ARGS__); } while (0)

static char base[512];

static void path(char *out, const char *rel) { snprintf(out, 1024, "%s/%s", base, rel); }

static unsigned char pat(int seed, long k) { return (unsigned char)(seed * 31 + k * 7 + (k >> 9)); }

static int put(const char *rel, int seed, long len, long chunk)
{
	char p[1024];
	path(p, rel);
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0) return -1;
	unsigned char *b = malloc((size_t)chunk);
	long done = 0;
	while (done < len) {
		long n = len - done < chunk ? len - done : chunk;
		for (long k = 0; k < n; k++) b[k] = pat(seed, done + k);
		if (write(fd, b, (size_t)n) != n) { free(b); close(fd); return -1; }
		done += n;
	}
	free(b);
	return close(fd);
}

/* the file holds len bytes: the first valid of the pattern, the rest zero */
static int check(const char *rel, int seed, long len, long valid)
{
	char p[1024];
	path(p, rel);
	struct stat st;
	if (stat(p, &st) || st.st_size != len) return -1;
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	unsigned char *b = malloc((size_t)len + 1);
	long got = 0;
	while (got < len) {
		ssize_t r = read(fd, b + got, (size_t)(len - got) < 3001 ? (size_t)(len - got) : 3001);
		if (r <= 0) break;
		got += r;
	}
	int bad = got != len;
	for (long k = 0; !bad && k < len; k++) bad = b[k] != (k < valid ? pat(seed, k) : 0);
	free(b);
	close(fd);
	return bad ? -1 : 0;
}

static int exists(const char *rel)
{
	char p[1024];
	struct stat st;
	path(p, rel);
	return stat(p, &st) == 0;
}

static int rn(const char *a, const char *b)
{
	char p[1024], q[1024];
	path(p, a); path(q, b);
	return rename(p, q);
}

int main(int argc, char **argv)
{
	char p[1024], q[1024];
	if (argc != 2) { puts("usage: test_exfatrw DIR"); return 2; }
	snprintf(base, sizeof base, "%s/exfatrw.%d", argv[1], (int)getpid());
	if (mkdir(base, 0755)) FAIL("mkdir %s: %s", base, strerror(errno));

	/* create, write that grows, read back: short and long names, odd sizes */
	static const char *const names[] = { "A.TXT", "lower.txt", "Mixed Case File.Data", "a long name that needs several entries.txt",
	                                     "verylongname1.txt", "verylongname2.txt", "verylongname3.txt", "x.tar.gz" };
	static const long sizes[] = { 0, 1, 511, 512, 4097, 70000, 200000, 12345 };
	for (int i = 0; i < 8; i++)
		if (put(names[i], i + 1, sizes[i], 1000 + i * 333)) FAIL("create/write %s: %s", names[i], strerror(errno));
	for (int i = 0; i < 8; i++)
		if (check(names[i], i + 1, sizes[i], sizes[i])) FAIL("read back %s", names[i]);

	/* a second open appends: the file grows */
	path(p, "A.TXT");
	int fd = open(p, O_WRONLY | O_APPEND);
	CHECK(fd >= 0, "open A.TXT for append");
	CHECK(write(fd, "tail", 4) == 4, "append");
	close(fd);
	struct stat st;
	CHECK(stat(p, &st) == 0 && st.st_size == 4, "size after append %ld", (long)st.st_size);

	/* truncate and ftruncate, shrinking and growing */
	path(p, "x.tar.gz");
	CHECK(truncate(p, 5000) == 0, "truncate shrink");
	CHECK(check("x.tar.gz", 8, 5000, 5000) == 0, "after shrink");
	CHECK(truncate(p, 9000) == 0, "truncate grow");
	CHECK(check("x.tar.gz", 8, 9000, 5000) == 0, "grown part is zero");
	fd = open(p, O_RDWR);
	CHECK(fd >= 0 && ftruncate(fd, 100) == 0, "ftruncate shrink");
	CHECK(ftruncate(fd, 1000) == 0, "ftruncate grow");
	close(fd);
	CHECK(check("x.tar.gz", 8, 1000, 100) == 0, "after ftruncate");
	path(p, "lower.txt");
	CHECK(truncate(p, 0) == 0, "truncate to 0");
	CHECK(check("lower.txt", 2, 0, 0) == 0, "empty after truncate");
	fd = open(p, O_RDWR);
	CHECK(fd >= 0 && pwrite(fd, "end", 3, 6000) == 3, "write past the end");
	CHECK(stat(p, &st) == 0 && st.st_size == 6003, "size after a write past the end");
	unsigned char hole[6003];
	CHECK(pread(fd, hole, sizeof hole, 0) == 6003, "read the hole");
	close(fd);
	for (int k = 0; k < 6000; k++) CHECK(hole[k] == 0, "the gap reads zero at %d", k);
	CHECK(memcmp(hole + 6000, "end", 3) == 0, "the tail after the gap");

	/* rename: same directory, over an existing file, into a directory */
	CHECK(rn("verylongname1.txt", "renamed to another quite long name.txt") == 0, "rename to a long name");
	CHECK(!exists("verylongname1.txt") && check("renamed to another quite long name.txt", 5, sizes[4], sizes[4]) == 0, "renamed file intact");
	CHECK(rn("verylongname2.txt", "verylongname3.txt") == 0, "rename over an existing file");
	CHECK(!exists("verylongname2.txt") && check("verylongname3.txt", 6, sizes[5], sizes[5]) == 0, "target replaced by the source");

	/* directories */
	path(p, "dir one");
	CHECK(mkdir(p, 0755) == 0, "mkdir");
	CHECK(mkdir(p, 0755) == -1 && errno == EEXIST, "mkdir twice is EEXIST");
	CHECK(rn("Mixed Case File.Data", "dir one/moved.data") == 0, "rename into a directory");
	CHECK(check("dir one/moved.data", 3, sizes[2], sizes[2]) == 0, "moved file intact");
	CHECK(rmdir(p) == -1 && errno == ENOTEMPTY, "rmdir of a full directory is ENOTEMPTY");
	path(q, "dir two");
	CHECK(mkdir(q, 0755) == 0, "mkdir two");
	CHECK(rn("dir one", "dir two/sub") == 0, "move a directory");
	CHECK(check("dir two/sub/moved.data", 3, sizes[2], sizes[2]) == 0, "file after the directory move");
	CHECK(rn("dir two/sub/moved.data", "back.data") == 0, "move the file back up");
	path(p, "dir two/sub");
	CHECK(rmdir(p) == 0, "rmdir the empty directory");
	CHECK(!exists("dir two/sub"), "directory is gone");
	for (int i = 0; i < 60; i++) {
		char r[64];
		snprintf(r, sizeof r, "dir two/entry with a long name %03d", i);
		CHECK(put(r, i, 100 + i, 100) == 0, "fill the directory");
	}
	for (int i = 0; i < 60; i++) {
		char r[64];
		snprintf(r, sizeof r, "dir two/entry with a long name %03d", i);
		CHECK(check(r, i, 100 + i, 100 + i) == 0, "directory file %d", i);
		path(p, r);
		CHECK(unlink(p) == 0, "unlink %d", i);
	}
	path(p, "dir two");
	CHECK(rmdir(p) == 0, "rmdir the emptied directory");

	/* unlink, and a file unlinked while open keeps its data */
	path(p, "A.TXT");
	CHECK(unlink(p) == 0 && !exists("A.TXT"), "unlink");
	CHECK(unlink(p) == -1 && errno == ENOENT, "unlink of a missing name");
	CHECK(put("open.bin", 9, 30000, 4096) == 0, "create open.bin");
	path(p, "open.bin");
	fd = open(p, O_RDWR);
	CHECK(fd >= 0 && unlink(p) == 0, "unlink an open file");
	CHECK(!exists("open.bin"), "no name left");
	struct stat ost;
	CHECK(fstat(fd, &ost) == 0 && ost.st_nlink == 0, "the open file has %lu links after its unlink", (unsigned long)ost.st_nlink);
	unsigned char *b = malloc(30000);
	CHECK(pread(fd, b, 30000, 0) == 30000, "read after unlink");
	for (long k = 0; k < 30000; k++) CHECK(b[k] == pat(9, k), "data after unlink at %ld", k);
	free(b);
	close(fd);

	/* two files grown in turn: neither may eat the other's clusters */
	for (int round = 0; round < 12; round++) {
		for (int k = 0; k < 2; k++) {
			char r[16];
			snprintf(r, sizeof r, "grow%d", k);
			path(p, r);
			fd = open(p, O_CREAT | O_WRONLY | O_APPEND, 0644);
			CHECK(fd >= 0, "open %s", r);
			unsigned char blk[5000];
			for (int j = 0; j < 5000; j++) blk[j] = pat(20 + k, (long)round * 5000 + j);
			CHECK(write(fd, blk, sizeof blk) == (ssize_t)sizeof blk, "append %s", r);
			close(fd);
		}
	}
	CHECK(check("grow0", 20, 60000, 60000) == 0 && check("grow1", 21, 60000, 60000) == 0, "interleaved growth");
	CHECK(rn("grow0", "grow1") == 0 && check("grow1", 20, 60000, 60000) == 0, "rename over a grown file");

	/* a name of 255 characters, and one of 256 */
	char longn[300];
	memset(longn, 'n', 255);
	longn[255] = 0;
	CHECK(put(longn, 4, 100, 100) == 0, "255-character name");
	CHECK(check(longn, 4, 100, 100) == 0, "255-character name reads back");
	longn[255] = 'n';
	longn[256] = 0;
	path(p, longn);
	CHECK(open(p, O_CREAT | O_WRONLY, 0644) == -1 && errno == ENAMETOOLONG, "256-character name");
	memset(longn, 'n', 255);
	longn[255] = 0;
	path(p, longn);
	CHECK(unlink(p) == 0, "remove the long name");

	/* times: the modify time to the 10 ms an exFAT keeps, the access time to two seconds */
	path(p, "lower.txt");
	struct timespec ts[2] = { { 1700050000, 0 }, { 1700000001, 120000000 } };
	CHECK(utimensat(AT_FDCWD, p, ts, 0) == 0, "utimensat");
	CHECK(stat(p, &st) == 0 && st.st_mtim.tv_sec == 1700000001, "mtime seconds");
	CHECK(st.st_mtim.tv_nsec % 10000000 == 0 || st.st_mtim.tv_nsec == 120000000, "mtime has at most the filesystem's precision");
	CHECK(st.st_atim.tv_sec == 1700050000 || st.st_atim.tv_sec == 1700050000 - 1700050000 % 86400, "atime");

	/* clean up what is left */
	static const char *const left[] = { "lower.txt", "x.tar.gz", "renamed to another quite long name.txt",
	                                    "verylongname3.txt", "back.data", "a long name that needs several entries.txt", "grow1" };
	for (int i = 0; i < 7; i++) { path(p, left[i]); CHECK(unlink(p) == 0, "final unlink %s", left[i]); }
	CHECK(rmdir(base) == 0, "rmdir the test directory: %s", strerror(errno));
	puts("OK");
	return 0;
}
