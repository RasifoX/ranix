/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What an fsync costs: the file's own blocks and what is needed to find them again,
 * however much other files have waiting. A database that commits by fdatasync and a
 * package manager that syncs file after file live from this. Each case runs with a
 * big file's contents unwritten, and counts what the disk was given (/proc/diskstats)
 * for a page written over and fdatasync, for an append and fsync, for an fsync with
 * nothing new, and for 100 new files each synced and renamed. The limits are some
 * times what Linux 6.1 writes. The best of a few tries: the flusher may come by.
 * Usage: test_fsynccost DIR (ext4 on a disk). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define OPS    16
#define FILES  100
#define TRIES  4
#define DBPAGE 8192

static char dir[256], big_name[300], db_name[300], log_name[300];
static char buf[1 << 20];
static size_t big_size;
static dev_t disk;

static void die(const char *what)
{
	printf("FAIL %s: %s\n", what, strerror(errno));
	exit(1);
}

/* bytes given to the disk DIR is on since it was found */
static long long disk_written(void)
{
	char l[512];
	long long v = -1;
	FILE *f = fopen("/proc/diskstats", "r");
	while (f && fgets(l, sizeof l, f)) {
		unsigned ma, mi;
		unsigned long long sectors;
		if (sscanf(l, "%u %u %*s %*u %*u %*u %*u %*u %*u %llu", &ma, &mi, &sectors) == 3 && ma == major(disk) && mi == minor(disk))
			v = (long long)sectors * 512;
	}
	if (f) fclose(f);
	return v;
}

static int xopen(const char *name, int flags)
{
	int fd = open(name, flags, 0644);
	if (fd < 0) die(name);
	return fd;
}

/* The big file's contents, all of them, changed and not written. */
static void leave_waiting(int big)
{
	static int round;
	memset(buf, 'a' + round++ % 26, sizeof buf);
	for (size_t at = 0; at < big_size; at += sizeof buf)
		if (pwrite(big, buf, sizeof buf, (off_t)at) != (ssize_t)sizeof buf) die("write the big file");
}

static int fd_db, fd_log;

static void page_over(int i)
{
	static int v;
	memset(buf, ++v, DBPAGE);
	if (pwrite(fd_db, buf, DBPAGE, (off_t)(i * 5 % 32) * DBPAGE) != DBPAGE || fdatasync(fd_db)) die("fdatasync");
}

static void append(int i)
{
	memset(buf, i, 4096);
	if (write(fd_log, buf, 4096) != 4096 || fsync(fd_log)) die("fsync");
}

static void nothing_new(int i)
{
	(void)i;
	if (fsync(fd_log)) die("fsync");
}

static const char *new_name(int i, const char *end)
{
	static char n[2][320];
	static int k;
	k = !k;
	snprintf(n[k], sizeof n[k], "%s/fsynccost-%d%s", dir, i, end);
	return n[k];
}

static void files_make(void)
{
	memset(buf, 'f', 2000);
	for (int i = 0; i < FILES; i++) {
		int fd = xopen(new_name(i, ".new"), O_CREAT | O_TRUNC | O_WRONLY);
		if (write(fd, buf, 2000) != 2000) die("write a new file");
		close(fd);
	}
}

static void file_install(int i)
{
	int fd = xopen(new_name(i, ".new"), O_WRONLY);
	if (fsync(fd)) die("fsync a new file");
	close(fd);
	if (rename(new_name(i, ".new"), new_name(i, ""))) die("rename");
}

/* n times op, with the big file waiting: at most `limit` bytes each, in the best try? */
static int costs(const char *what, int big, void (*prepare)(void), void (*op)(int), int n, long long limit)
{
	long long best = -1;
	for (int t = 0; t < TRIES && (best < 0 || best > limit * n); t++) {
		if (big_size > sizeof buf) sync();
		if (prepare) prepare();
		leave_waiting(big);
		long long before = disk_written();
		for (int i = 0; i < n; i++) op(i);
		long long wrote = disk_written() - before;
		if (best < 0 || wrote < best) best = wrote;
	}
	printf("%s: %.1f kB each (limit %.1f)\n", what, best / 1024.0 / n, limit / 1024.0);
	return best > limit * n;
}

int main(int argc, char **argv)
{
	struct stat st;
	struct statvfs v;
	if (argc < 2) { puts("FAIL usage: test_fsynccost DIR"); return 1; }
	snprintf(dir, sizeof dir, "%s", argv[1]);
	snprintf(big_name, sizeof big_name, "%s/fsynccost-big", dir);
	snprintf(db_name, sizeof db_name, "%s/fsynccost-db", dir);
	snprintf(log_name, sizeof log_name, "%s/fsynccost-log", dir);
	if (stat(dir, &st) || statvfs(dir, &v)) die(dir);
	disk = st.st_dev;
	if (disk_written() < 0) { printf("FAIL %s: no line for %u:%u in /proc/diskstats\n", dir, major(disk), minor(disk)); return 1; }
	big_size = (size_t)(v.f_bavail * v.f_frsize / 4) & ~(sizeof buf - 1);
	if (big_size > 16 * sizeof buf) big_size = 16 * sizeof buf;
	if (big_size < 3 * sizeof buf) { printf("FAIL %s: too small for this test\n", dir); return 1; }

	int big = xopen(big_name, O_CREAT | O_TRUNC | O_RDWR);
	fd_db = xopen(db_name, O_CREAT | O_TRUNC | O_RDWR);
	fd_log = xopen(log_name, O_CREAT | O_TRUNC | O_WRONLY);
	leave_waiting(big);
	for (int i = 0; i < 32; i++) if (pwrite(fd_db, buf, DBPAGE, (off_t)i * DBPAGE) != DBPAGE) die("write the database");
	sync();

	int bad = costs("a page written over, fdatasync", big, NULL, page_over, OPS, 32 << 10);
	bad += costs("an append, fsync", big, NULL, append, OPS, 96 << 10);
	bad += costs("nothing new, fsync", big, NULL, nothing_new, OPS, 1 << 10);
	bad += costs("a new file, fsync and rename", big, files_make, file_install, FILES, 64 << 10);

	unlink(big_name);
	unlink(db_name);
	unlink(log_name);
	for (int i = 0; i < FILES; i++) unlink(new_name(i, ""));
	printf(bad ? "FAIL %d of 4: the disk was given more than the file\n" : "OK\n", bad);
	return bad != 0;
}
