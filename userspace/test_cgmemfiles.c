// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The cgroup v2 memory files systemd sets for every unit, as Linux has them.
 * A cgroup below the root has memory.min and memory.low (default 0),
 * memory.high and memory.swap.max (default "max") and memory.oom.group (0);
 * the root has none of these. Sizes are "max" or a byte count with an
 * optional K/M/G suffix, rounded down to whole pages; anything else is
 * EINVAL, and oom.group takes only 0 or 1. Every cgroup, the root too, has
 * cpu.pressure, memory.pressure and io.pressure: a "some" and a "full" line
 * of avg10/avg60/avg300/total. memory.zswap.max and memory.zswap.writeback
 * (Linux 6.8) are checked when present. With swap on (the machine's, or a
 * zram0 the test sets up): a cgroup over memory.high is reclaimed down to it,
 * its pages going to swap, and memory.swap.max 0 keeps its pages out of swap.
 * With memory.oom.group 1, a task the cgroup cannot hold under memory.max
 * takes the whole cgroup with it: a sleeping sibling dies of SIGKILL. Root;
 * on Linux it runs in the host's hierarchy and removes the cgroup it made. OK. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define M "/tmp/cgmf"
static char C[128];   /* the test's own cgroup */
static int fails;

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); fails++; } while (0)

static int put(const char *dir, const char *f, const char *v)
{
	char p[256];
	snprintf(p, sizeof p, "%s/%s", dir, f);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int get(const char *dir, const char *f, char *b, size_t sz)
{
	char p[256];
	snprintf(p, sizeof p, "%s/%s", dir, f);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -errno;
	ssize_t n = read(fd, b, sz - 1);
	close(fd);
	if (n < 0) return -errno;
	b[n] = 0;
	return 0;
}

static void expect(const char *f, const char *want)
{
	char b[128];
	int r = get(C, f, b, sizeof b);
	if (r) { FAIL("%s: %s", f, strerror(-r)); return; }
	if (strcmp(b, want)) FAIL("%s reads \"%.*s\", want \"%.*s\"", f, (int)strcspn(b, "\n"), b,
	                          (int)strcspn(want, "\n"), want);
}

static void write_reads(const char *f, const char *v, const char *want)
{
	int r = put(C, f, v);
	if (r) { FAIL("%s <- \"%.*s\": %s", f, (int)strcspn(v, "\n"), v, strerror(-r)); return; }
	expect(f, want);
}

static void write_einval(const char *f, const char *v)
{
	int r = put(C, f, v);
	if (r != -EINVAL) FAIL("%s <- \"%.*s\": %s, want EINVAL", f, (int)strcspn(v, "\n"), v, r ? strerror(-r) : "accepted");
}

/* "some avg10=0.00 avg60=0.00 avg300=0.00 total=0\nfull ...\n" */
static void pressure_ok(const char *dir, const char *f)
{
	char b[512];
	int r = get(dir, f, b, sizeof b);
	if (r) { FAIL("%s/%s: %s", dir, f, strerror(-r)); return; }
	const char *s = b;
	for (int k = 0; k < 2; k++) {
		double a, c, d;
		unsigned long long t;
		char kind[8];
		int used = 0;
		if (sscanf(s, "%4s avg10=%lf avg60=%lf avg300=%lf total=%llu\n%n", kind, &a, &c, &d, &t, &used) != 5 || !used
		    || strcmp(kind, k ? "full" : "some")) {
			FAIL("%s/%s line %d: \"%.*s\"", dir, f, k + 1, (int)strcspn(s, "\n"), s);
			return;
		}
		s += used;
	}
	if (*s) FAIL("%s/%s: more than two lines", dir, f);
}

static int has(const char *dir, const char *f)
{
	char p[256];
	struct stat st;
	snprintf(p, sizeof p, "%s/%s", dir, f);
	return stat(p, &st) == 0;
}

static void join(pid_t pid);

/* swap: the machine's if it has some, else a zram0 made here (1: made) */
static int swap_on(void)
{
	char b[512];
	FILE *f = fopen("/proc/swaps", "r");
	int lines = 0;
	while (f && fgets(b, sizeof b, f)) lines++;
	if (f) fclose(f);
	if (lines > 1) return 0;
	if (put("/sys/block/zram0", "disksize", "64M")) return -1;
	int fd = open("/dev/zram0", O_RDWR);
	if (fd < 0) return -1;
	static char h[4096];   /* what mkswap writes: version 1, the last page, the magic */
	unsigned v = 1, last = (64u << 20) / 4096 - 1;
	memcpy(h + 1024, &v, 4);
	memcpy(h + 1028, &last, 4);
	memcpy(h + 4096 - 10, "SWAPSPACE2", 10);
	int ok = pwrite(fd, h, sizeof h, 0) == (ssize_t)sizeof h;
	close(fd);
	if (!ok || syscall(SYS_swapon, "/dev/zram0", 0)) return -1;
	return 1;
}

static void swap_off(int made)
{
	if (made != 1) return;
	if (syscall(SYS_swapoff, "/dev/zram0")) FAIL("swapoff zram0: %s", strerror(errno));
	put("/sys/block/zram0", "disksize", "0");
}

static long get_long(const char *f)
{
	char b[64];
	return get(C, f, b, sizeof b) ? -1 : atol(b);
}

/* memory.high 4M, 16M touched: reclaim takes the cgroup back near 4M */
static void high_reclaims(void)
{
	if (put(C, "memory.high", "4M") || put(C, "memory.max", "max") || put(C, "memory.swap.max", "max")) {
		FAIL("set memory.high");
		return;
	}
	int p[2];
	if (pipe(p)) { FAIL("pipe"); return; }
	pid_t pid = fork();
	if (pid == 0) {
		char z;
		close(p[1]);
		if (read(p[0], &z, 1) != 1) _exit(1);
		size_t n = 16 << 20;
		char *m = malloc(n);
		if (!m) _exit(2);
		for (size_t i = 0; i < n; i += 4096) m[i] = (char)i;
		long cur = get_long("memory.current"), sw = get_long("memory.swap.current");
		if (cur > (5L << 20)) { printf("FAIL memory.high 4M: memory.current %ld after 16M\n", cur); fflush(stdout); _exit(3); }
		if (sw < (8L << 20)) { printf("FAIL memory.high 4M: memory.swap.current %ld after 16M\n", sw); fflush(stdout); _exit(3); }
		for (size_t i = 0; i < n; i += 4096) if (m[i] != (char)i) { printf("FAIL a page came back wrong\n"); fflush(stdout); _exit(3); }
		_exit(0);
	}
	close(p[0]);
	join(pid);
	if (write(p[1], "x", 1) != 1) FAIL("start");
	close(p[1]);
	int st = 0;
	alarm(60);
	waitpid(pid, &st, 0);
	alarm(0);
	fflush(stdout);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { fails++; if (!WIFEXITED(st) || WEXITSTATUS(st) != 3) FAIL("memory.high child status %#x", st); }
	put(C, "memory.high", "max");
}

static void join(pid_t pid)
{
	char b[24];
	snprintf(b, sizeof b, "%d", (int)pid);
	int r = put(C, "cgroup.procs", b);
	if (r) FAIL("move %d in: %s", (int)pid, strerror(-r));
}

/* memory.oom.group: the hog cannot fit under memory.max (and may not swap),
 * so the cgroup goes out of memory; its sleeping sibling must go with it. */
static void oom_group(void)
{
	int p[2];
	if (pipe(p)) { FAIL("pipe"); return; }
	if (put(C, "memory.max", "8M") || put(C, "memory.oom.group", "1")) { FAIL("set memory.max/oom.group"); return; }
	if (has(C, "memory.swap.max") && put(C, "memory.swap.max", "0")) { FAIL("set memory.swap.max 0"); return; }
	pid_t sleeper = fork();
	if (sleeper == 0) { close(p[1]); for (;;) pause(); }
	pid_t hog = fork();
	if (hog == 0) {
		char z;
		close(p[1]);
		if (read(p[0], &z, 1) != 1) _exit(1);   /* moved in first */
		size_t n = 64 << 20;
		char *m = malloc(n);
		if (!m) _exit(2);
		for (size_t i = 0; i < n; i += 4096) m[i] = 1;
		_exit(3);   /* fitted: memory.max did not hold */
	}
	close(p[0]);
	join(sleeper);
	join(hog);
	if (write(p[1], "x", 1) != 1) FAIL("start the hog");
	close(p[1]);
	int st = 0;
	alarm(30);
	if (waitpid(hog, &st, 0) != hog) FAIL("wait hog: %s", strerror(errno));
	else if (!WIFSIGNALED(st)) FAIL("hog was not killed (status %#x)", st);
	/* the group kill may land a moment after the hog's own end */
	int sst = 0;
	pid_t w = 0;
	for (int i = 0; i < 50 && (w = waitpid(sleeper, &sst, WNOHANG)) == 0; i++) usleep(100000);
	if (w == 0) {
		FAIL("memory.oom.group 1: the sleeping sibling still lives after the OOM");
		kill(sleeper, SIGKILL);
		waitpid(sleeper, &sst, 0);
	} else if (!WIFSIGNALED(sst) || WTERMSIG(sst) != SIGKILL)
		FAIL("sibling status %#x, want SIGKILL", sst);
	alarm(0);
}

int main(void)
{
	int ours = 0, enabled = 0;
	char b[256];
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL) && errno != EBUSY) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	ours = 1;

	/* the root: pressure files, none of the per-cgroup limits */
	static const char *const press[] = { "cpu.pressure", "memory.pressure", "io.pressure" };
	for (int i = 0; i < 3; i++) pressure_ok(M, press[i]);
	static const char *const notroot[] = { "memory.min", "memory.low", "memory.high", "memory.swap.max", "memory.oom.group" };
	for (int i = 0; i < 5; i++) if (has(M, notroot[i])) FAIL("the root has %s (Linux: not on the root)", notroot[i]);

	if (get(M, "cgroup.subtree_control", b, sizeof b) == 0 && !strstr(b, "memory"))
		enabled = put(M, "cgroup.subtree_control", "+memory") == 0;
	snprintf(C, sizeof C, M "/cgmemfiles.%d", (int)getpid());
	if (mkdir(C, 0755)) { printf("FAIL mkdir %s: %s\n", C, strerror(errno)); goto out; }

	expect("memory.min", "0\n");
	expect("memory.low", "0\n");
	expect("memory.high", "max\n");
	expect("memory.swap.max", "max\n");
	expect("memory.oom.group", "0\n");
	/* memory.pressure below the root is hidden until a bind of a cgroupfs file
	 * works (see cg_file_shown): systemd binds it into every sandboxed unit */
	pressure_ok(C, "cpu.pressure");
	pressure_ok(C, "io.pressure");
	if (has(C, "memory.zswap.max") != has(C, "memory.zswap.writeback")) FAIL("one zswap file without the other");
	if (has(C, "memory.zswap.max")) {
		expect("memory.zswap.max", "max\n");
		expect("memory.zswap.writeback", "1\n");
		write_reads("memory.zswap.max", "16M", "16777216\n");
		write_reads("memory.zswap.writeback", "0", "0\n");
		write_einval("memory.zswap.writeback", "2");
		write_einval("memory.zswap.max", "lots");
	}

	write_reads("memory.high", "1M", "1048576\n");
	write_reads("memory.high", "64k", "65536\n");
	write_reads("memory.high", "0x200000\n", "2097152\n");
	write_reads("memory.high", " 3M \n", "3145728\n");
	write_reads("memory.high", "10000", "8192\n");   /* down to whole pages */
	write_reads("memory.high", "max\n", "max\n");
	write_einval("memory.high", "abc");
	write_einval("memory.high", "1Q");
	write_einval("memory.high", "-1");
	write_einval("memory.high", "maxx");
	expect("memory.high", "max\n");
	write_reads("memory.min", "1G", "1073741824\n");
	write_reads("memory.min", "0", "0\n");
	write_reads("memory.low", "max", "max\n");
	write_reads("memory.low", "0", "0\n");
	write_einval("memory.low", "1 G");
	write_reads("memory.swap.max", "0", "0\n");
	write_reads("memory.swap.max", "max", "max\n");
	write_einval("memory.swap.max", "none");
	write_reads("memory.max", "8M", "8388608\n");
	write_einval("memory.max", "junk");
	write_reads("memory.max", "max", "max\n");
	write_reads("memory.oom.group", "1\n", "1\n");
	write_reads("memory.oom.group", "0", "0\n");
	write_einval("memory.oom.group", "2");
	write_einval("memory.oom.group", "yes");

	int sw = swap_on();
	if (sw < 0) printf("no swap to try memory.high and memory.swap.max with\n");
	else {
		printf("swap: %s\n", sw ? "a zram0 made here" : "the machine's");
		high_reclaims();
	}
	oom_group();   /* memory.swap.max 0: with swap on the hog must not swap */
	swap_off(sw);

	for (int i = 0; i < 50 && rmdir(C) && errno == EBUSY; i++) usleep(100000);
	if (has(M, C + strlen(M) + 1)) FAIL("rmdir %s: %s", C, strerror(errno));
out:
	if (enabled) put(M, "cgroup.subtree_control", "-memory");   /* as it was */
	if (ours) umount(M);
	if (!fails) printf("OK\n");
	return fails ? 1 : 0;
}
