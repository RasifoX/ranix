/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* memory.high and memory.events without swap. On Linux the page cache of a
 * disk file is charged to the cgroup of the task that read or wrote it. A
 * cgroup past memory.high gets its clean cache reclaimed back down to it
 * before the task returns to user space, and a task still over is put to
 * sleep for a while that grows with the excess; the allocation itself never
 * fails. Writing memory.high below the usage reclaims at once. memory.events
 * counts, for the cgroup and its subtree, the times it went over memory.low,
 * memory.high and memory.max and the OOM kills, one "name count" line each,
 * and its watchers get IN_MODIFY when a count changes. At memory.max the
 * cache is reclaimed too, so reading a file larger than the limit works.
 *
 * Here a child in a new cgroup writes a 64 MB file (smaller, at least 22 MB,
 * when the disk has less room; charged to it), sets
 * memory.high to 16 MB and reads the file twice in 1 MB pieces, looking at
 * memory.current after each: it must stay within 4 MB of memory.high (a
 * piece, readahead and the 64 page charge batch of Linux fit in that) and
 * above half of it (the cache is really charged). Then it touches anonymous
 * memory 2 MB past memory.high, which must not fail, and reads the file
 * again under a 20 MB memory.max. memory.events' high and max must have
 * risen and the parent's inotify watch must have heard of it.
 * argv[1]: a directory on a disk filesystem (default /mnt). Prints FAIL
 * lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>

#define MB        (1024L * 1024L)
#define FILE_MB   64    /* the file, or what the filesystem has room for */
#define FILE_MIN  22    /* past memory.max (20 MB) with room: below this the test cannot work */
#define HIGH      (16 * MB)
#define MARGIN    (4 * MB)
#define MAX       (20 * MB)

static char cg[256], file[256];
static long file_mb = FILE_MB;
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static int put(const char *name, const char *text)
{
	char path[320];
	snprintf(path, sizeof path, "%s/%s", cg, name);
	int fd = open(path, O_WRONLY);
	if (fd < 0) return -1;
	int ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
	close(fd);
	return ok ? 0 : -1;
}

static int get(const char *name, char *buf, size_t sz)
{
	char path[320];
	snprintf(path, sizeof path, "%s/%s", cg, name);
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, sz - 1);
	close(fd);
	if (n < 0) return -1;
	buf[n] = 0;
	return 0;
}

static long current(void)
{
	char b[64];
	return get("memory.current", b, sizeof b) ? -1 : atol(b);
}

/* one memory.events count by its name, -1 when the line is missing */
static long event(const char *key)
{
	char b[512];
	if (get("memory.events", b, sizeof b)) return -1;
	size_t kl = strlen(key);
	for (char *l = b; l && *l; l = strchr(l, '\n') ? strchr(l, '\n') + 1 : NULL)
		if (!strncmp(l, key, kl) && l[kl] == ' ') return atol(l + kl + 1);
	return -1;
}

/* the whole file in 1 MB pieces; the largest memory.current seen after one */
static long read_file(long *least)
{
	char *buf = malloc(MB);
	int fd = open(file, O_RDONLY);
	long peak = 0, total = 0;
	*least = -1;
	if (fd < 0 || !buf) { printf("FAIL open %s: %s\n", file, strerror(errno)); fails++; free(buf); return -1; }
	ssize_t n;
	while ((n = read(fd, buf, MB)) > 0) {
		total += n;
		long c = current();
		if (c > peak) peak = c;
		if (*least < 0 || c < *least) *least = c;
	}
	close(fd);
	free(buf);
	CHECK(total == file_mb * MB, "read %ld bytes of %ld", total, file_mb * MB);
	return peak;
}

static int child(void)
{
	char b[32];
	snprintf(b, sizeof b, "%d\n", (int)getpid());
	if (put("cgroup.procs", b)) { printf("FAIL join the cgroup: %s\n", strerror(errno)); return 1; }

	/* the file, written by the cgroup: its cache is charged here */
	char *buf = malloc(MB);
	int fd = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || !buf) { printf("FAIL create %s: %s\n", file, strerror(errno)); return 1; }
	for (int i = 0; i < file_mb; i++) {
		memset(buf, 'a' + i % 26, MB);
		if (write(fd, buf, MB) != MB) { printf("FAIL write: %s\n", strerror(errno)); return 1; }
	}
	fsync(fd);
	close(fd);
	free(buf);
	long written = current();
	CHECK(written > file_mb * MB / 2, "memory.current %ld after writing %ld MB: the cache is not charged", written, file_mb);

	/* memory.high below the usage: reclaimed down to it at once */
	if (put("memory.high", "16777216")) { printf("FAIL write memory.high\n"); return 1; }
	long now = current();
	CHECK(now <= HIGH + MARGIN, "memory.current %ld right after memory.high %ld", now, HIGH);

	for (int pass = 0; pass < 2; pass++) {
		long least, peak = read_file(&least);
		CHECK(peak <= HIGH + MARGIN, "pass %d: memory.current reached %ld, memory.high %ld", pass, peak, HIGH);
		CHECK(peak > HIGH / 2, "pass %d: memory.current only %ld reading %ld MB", pass, peak, file_mb);
	}
	CHECK(event("high") > 0, "memory.events high %ld after reading past memory.high", event("high"));

	/* anonymous memory past memory.high: the cache makes room, then the task
	 * is slowed down, never refused */
	size_t an = HIGH + 2 * MB;
	char *m = mmap(NULL, an, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { printf("FAIL mmap\n"); return 1; }
	for (size_t i = 0; i < an; i += 4096) m[i] = 1;
	now = current();
	CHECK(now <= (long)an + MARGIN, "memory.current %ld with %zu anonymous", now, an);
	munmap(m, an);

	/* at memory.max the cache gives way: the file still reads whole */
	put("memory.high", "max");
	long max0 = event("max");
	if (put("memory.max", "20971520")) { printf("FAIL write memory.max\n"); return 1; }
	long least, peak = read_file(&least);
	CHECK(peak <= MAX, "memory.current %ld over memory.max %ld", peak, MAX);
	CHECK(event("max") > max0, "memory.events max %ld, was %ld, after reading past memory.max", event("max"), max0);
	CHECK(event("oom_kill") == 0, "memory.events oom_kill %ld reading a file", event("oom_kill"));
	return fails != 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);   /* the child's FAIL lines too, when stdout is a pipe */
	const char *dir = argc > 1 ? argv[1] : "/mnt";
	/* the file as large as the disk allows, up to FILE_MB (the suite's /mnt is a
	 * 32 MB partition): what matters is that it is well past memory.high and max */
	struct statvfs sv;
	if (statvfs(dir, &sv) == 0) {
		long room = (long)((sv.f_bavail * sv.f_frsize) / MB) - 1;   /* 1 MB for its block maps */
		if (room < file_mb) file_mb = room;
	}
	if (file_mb < FILE_MIN) {
		printf("FAIL %s has room for a %ld MB file, the test needs %d MB\nFAIL\n", dir, file_mb, FILE_MIN);
		return 1;
	}
	/* where cgroup2 is mounted and writable; else mounted at /cgroup */
	const char *root = "/sys/fs/cgroup";
	char probe[64];
	snprintf(probe, sizeof probe, "/sys/fs/cgroup/memhigh.probe.%d", (int)getpid());
	if (mkdir(probe, 0755)) {
		root = "/cgroup";
		mkdir(root, 0755);
		if (access("/cgroup/cgroup.controllers", F_OK) && mount("none", root, "cgroup2", 0, NULL)) {
			printf("FAIL mount cgroup2: %s\nFAIL\n", strerror(errno));
			return 1;
		}
	} else {
		rmdir(probe);
	}
	char sub[300];
	snprintf(sub, sizeof sub, "%s/cgroup.subtree_control", root);
	int fd = open(sub, O_WRONLY);
	if (fd >= 0) { if (write(fd, "+memory", 7) < 0) { /* already on, or not offered */ } close(fd); }
	snprintf(cg, sizeof cg, "%s/memhigh.%d", root, (int)getpid());
	snprintf(file, sizeof file, "%s/memhigh.%d.dat", dir, (int)getpid());
	if (mkdir(cg, 0755)) { printf("FAIL mkdir %s: %s\nFAIL\n", cg, strerror(errno)); return 1; }

	char ev[512];
	CHECK(get("memory.events", ev, sizeof ev) == 0, "no memory.events");
	if (!fails) {
		static const char *const keys[] = { "low", "high", "max", "oom", "oom_kill" };
		for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++)
			CHECK(event(keys[i]) == 0, "a new cgroup's memory.events %s is %ld, want 0", keys[i], event(keys[i]));
	}
	int in = inotify_init1(IN_NONBLOCK);
	char evpath[320];
	snprintf(evpath, sizeof evpath, "%s/memory.events", cg);
	int wd = in >= 0 ? inotify_add_watch(in, evpath, IN_MODIFY) : -1;
	CHECK(wd >= 0, "inotify watch on memory.events: %s", strerror(errno));

	if (!fails) {
		pid_t c = fork();
		if (c == 0) _exit(child());
		int st = 0;
		waitpid(c, &st, 0);
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "child %s %d", WIFSIGNALED(st) ? "killed by signal" : "status",
		      WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
		struct pollfd p = { in, POLLIN, 0 };
		CHECK(wd < 0 || poll(&p, 1, 2000) == 1, "no IN_MODIFY on memory.events");
	}
	unlink(file);
	rmdir(cg);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
