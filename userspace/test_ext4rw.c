// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* test_ext4rw DIR: a writable directory (meant: an ext4 mount with
 * metadata_csum, then held to e2fsck -fn) takes 200 files of several sizes
 * (direct, indirect and double indirect blocks at 1 KB), fsync, renames, a
 * rename over an existing name, unlinks, 200 directories made and half removed,
 * a file in each, a 1 MB file; everything read back and listed, then all of it
 * removed again. EXT4RW_KEEP=1 leaves the tree. Works on any writable
 * directory. OK. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); return 1; } while (0)
#define N 200

static char base[4096];
static unsigned char buf[1 << 20], rbuf[1 << 20];

static const char *path(const char *fmt, int i)
{
	static char p[2][4400];
	static int w;
	char name[64];
	snprintf(name, sizeof name, fmt, i);
	w ^= 1;
	snprintf(p[w], sizeof p[w], "%s/%s", base, name);
	return p[w];
}

static size_t size_of(int i) { return i % 5 ? (size_t)(i * 977 % 70000) : 0; }

static void fill(int seed, size_t len)
{
	for (size_t k = 0; k < len; k++) buf[k] = (unsigned char)(seed * 37 + k * 11 + (k >> 10));
}

static int put(const char *p, int seed, size_t len, int do_fsync)
{
	int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return -1;
	fill(seed, len);
	size_t done = 0;
	while (done < len) {   /* in odd pieces, so writes cross blocks */
		size_t n = len - done < 3001 ? len - done : 3001;
		if (write(fd, buf + done, n) != (ssize_t)n) { close(fd); return -1; }
		done += n;
	}
	if (do_fsync && fsync(fd)) { close(fd); return -1; }
	return close(fd);
}

static int same(const char *p, int seed, size_t len)
{
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	struct stat st;
	ssize_t r = fstat(fd, &st) ? -1 : read(fd, rbuf, sizeof rbuf);
	close(fd);
	fill(seed, len);
	return st.st_size == (off_t)len && r == (ssize_t)len && !memcmp(buf, rbuf, len) ? 0 : -1;
}

static int count(const char *dir)
{
	DIR *d = opendir(dir);
	if (!d) return -1;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d)))
		if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..")) n++;
	closedir(d);
	return n;
}

int main(int argc, char **argv)
{
	if (argc != 2) { fprintf(stderr, "usage: %s DIR\n", argv[0]); return 2; }
	snprintf(base, sizeof base, "%s/ext4rw.%d", argv[1], (int)getpid());
	if (mkdir(base, 0755)) FAIL("mkdir %s", base);
	int names = 0;

	/* files: created, written, every tenth fsynced */
	for (int i = 0; i < N; i++) {
		if (put(path("f%03d", i), i, size_of(i), i % 10 == 0)) FAIL("write f%03d", i);
		names++;
	}
	int dfd = open(base, O_RDONLY | O_DIRECTORY);
	if (dfd < 0 || fsync(dfd)) FAIL("fsync of the directory");
	close(dfd);

	/* renames, one over an existing name, unlinks */
	for (int i = 0; i < N; i += 3)
		if (rename(path("f%03d", i), path("r%03d", i))) FAIL("rename f%03d", i);
	if (rename(path("f%03d", 2), path("f%03d", 4))) FAIL("rename over f004");   /* f004 now holds f002 */
	names--;
	for (int i = 1; i < N; i += 3)
		if (i != 4 && unlink(path("f%03d", i))) FAIL("unlink f%03d", i);
		else if (i != 4) names--;

	/* directories: made, a file in each, half removed */
	for (int i = 0; i < N; i++) {
		if (mkdir(path("d%03d", i), 0755)) FAIL("mkdir d%03d", i);
		char f[4500];
		snprintf(f, sizeof f, "%s/inner", path("d%03d", i));
		if (put(f, 1000 + i, (size_t)i * 13, 0)) FAIL("file in d%03d", i);
		names++;
	}
	for (int i = 0; i < N; i += 2) {
		char f[4500];
		snprintf(f, sizeof f, "%s/inner", path("d%03d", i));
		if (rmdir(path("d%03d", i)) == 0 || errno != ENOTEMPTY) FAIL("rmdir of a full d%03d", i);
		if (unlink(f) || rmdir(path("d%03d", i))) FAIL("rmdir d%03d", i);
		names--;
	}

	/* a file of 1 MB, past the double indirect start at 1 KB blocks */
	if (put(path("big%d", 0), 77, sizeof buf, 1)) FAIL("write big");
	names++;
	sync();

	/* read back */
	for (int i = 0; i < N; i++) {
		if (i % 3 == 1 && i != 4) continue;
		const char *p = i % 3 == 0 ? path("r%03d", i) : path("f%03d", i);
		int seed = i == 4 ? 2 : i;
		if (i == 2) continue;   /* renamed over f004 */
		if (same(p, seed, size_of(seed))) FAIL("read back %s", p);
	}
	for (int i = 1; i < N; i += 2) {
		char f[4500];
		snprintf(f, sizeof f, "%s/inner", path("d%03d", i));
		if (same(f, 1000 + i, (size_t)i * 13)) FAIL("read back %s", f);
	}
	if (same(path("big%d", 0), 77, sizeof buf)) FAIL("read back big");
	int n = count(base);
	if (n != names) FAIL("%d names listed, %d expected", n, names);

	const char *keep = getenv("EXT4RW_KEEP");
	if (!keep || strcmp(keep, "1")) {
		DIR *d = opendir(base);
		struct dirent *e;
		char p[4500];
		while (d && (e = readdir(d))) {
			if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
			snprintf(p, sizeof p, "%s/%s", base, e->d_name);
			if (e->d_name[0] == 'd') {
				char f[4600];
				snprintf(f, sizeof f, "%s/inner", p);
				if (unlink(f) || rmdir(p)) FAIL("remove %s", p);
			} else if (unlink(p)) {
				FAIL("remove %s", p);
			}
		}
		if (d) closedir(d);
		if (rmdir(base)) FAIL("rmdir %s", base);
		sync();
	}
	puts("OK");
	return 0;
}
