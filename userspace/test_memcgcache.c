/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A cgroup at its memory.max finds its own clean cache, however much of others'
 * is older. A file is read outside the cgroup first (12 MB in the cache), then a
 * task in a cgroup with memory.max 8 MB reads its own 6 MB file and touches 6 MB
 * of memory: its cache makes the room, nothing is killed and memory.current
 * stays within memory.max, as on Linux. The argument is a directory on a disk
 * (default /mnt). FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MB (1L << 20)
#define MAX (8 * MB)
static char buf[MB], cg[256];

static int put(const char *name, const char *v)
{
	char p[320];
	snprintf(p, sizeof p, "%s/%s", cg, name);
	int fd = open(p, O_WRONLY);
	int bad = fd < 0 || write(fd, v, strlen(v)) != (ssize_t)strlen(v);
	if (bad) printf("FAIL write %s to %s: %s\n", v, p, strerror(errno));
	if (fd >= 0) close(fd);
	return bad;
}

static long current(void)
{
	char p[320], b[32] = "";
	snprintf(p, sizeof p, "%s/memory.current", cg);
	int fd = open(p, O_RDONLY);
	if (fd < 0 || read(fd, b, sizeof b - 1) <= 0) return -1;
	close(fd);
	return atol(b);
}

/* mb MB in path, on the disk and in the cache */
static int file(const char *path, int mb)
{
	int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0600);
	if (fd < 0) { printf("FAIL %s: %s\n", path, strerror(errno)); return 1; }
	for (int i = 0; i < mb; i++)
		if (write(fd, buf, MB) != MB) { printf("FAIL write %s at %d MB: %s\n", path, i, strerror(errno)); close(fd); return 1; }
	int bad = fsync(fd) != 0;
	if (bad) printf("FAIL fsync %s: %s\n", path, strerror(errno));
	lseek(fd, 0, SEEK_SET);
	while (read(fd, buf, MB) > 0) ;
	close(fd);
	return bad;
}

static int inside(const char *own)
{
	if (put("cgroup.procs", "0") || file(own, 6)) return 1;
	char *m = mmap(NULL, 6 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { printf("FAIL mmap: %s\n", strerror(errno)); return 1; }
	long peak = 0;
	for (long i = 0; i < 6 * MB; i += 4096) {
		m[i] = 1;
		if (i % (MB / 4)) continue;
		long c = current();
		if (c > peak) peak = c;
	}
	if (peak > MAX || peak < MAX / 2) { printf("FAIL memory.current reached %ld, memory.max %ld\n", peak, MAX); return 1; }
	return 0;
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/mnt", *root = "/sys/fs/cgroup";
	char a[256], b[256], v[32];
	setvbuf(stdout, NULL, _IONBF, 0);
	memset(buf, 'c', sizeof buf);
	snprintf(a, sizeof a, "%s/memcgcache.other", dir);
	snprintf(b, sizeof b, "%s/memcgcache.own", dir);
	snprintf(cg, sizeof cg, "%s/memcgcache.%d", root, (int)getpid());
	if (mkdir(cg, 0755)) {
		root = "/cgroup";
		mkdir(root, 0755);
		if (access("/cgroup/cgroup.controllers", F_OK)) mount("none", root, "cgroup2", 0, NULL);
		snprintf(cg, sizeof cg, "%s/memcgcache.%d", root, (int)getpid());
		if (mkdir(cg, 0755)) { printf("FAIL mkdir %s: %s\nFAIL\n", cg, strerror(errno)); return 1; }
	}
	snprintf(v, sizeof v, "%ld", MAX);
	int fails = put("memory.max", v) || file(a, 12);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	pid_t c = fails ? -1 : fork();
	if (c == 0) _exit(inside(b));
	int st = 0;
	if (c > 0) {
		waitpid(c, &st, 0);
		clock_gettime(CLOCK_MONOTONIC, &t1);
		double s = t1.tv_sec - t0.tv_sec + (t1.tv_nsec - t0.tv_nsec) / 1e9;
		if (WIFSIGNALED(st)) { printf("FAIL killed by signal %d after %.1f s with its own clean cache there\n", WTERMSIG(st), s); fails++; }
		else if (WEXITSTATUS(st)) fails++;
		printf("%.2f s\n", s);
	}
	unlink(a); unlink(b); rmdir(cg);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
