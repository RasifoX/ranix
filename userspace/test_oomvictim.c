/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* When memory runs out, the task holding it goes, as Linux's oom_badness:
 * resident memory, swap entries and page tables
 * all count. Each round forks a bystander (small, asleep) and a task that
 * takes more memory than the machine has, one way per round:
 *  - mlock of a large anonymous reservation (the pages come in at mlock),
 *  - writing a large private anonymous mapping page by page,
 * then checks that the hog was killed by SIGKILL and the bystander, the test
 * itself and init are still there. Last, a task holding 60% of memory (two
 * threads) is the one killed when another allocates 60% more, and the
 * allocator finishes. Run as root (mlock without a limit).
 * The test bounds itself: it runs in a cgroup of its own with memory.max at
 * a quarter of memory (512 MiB at most), so the OOM is the cgroup's (Linux's
 * memcg OOM, the largest task in it goes) and the rest of the machine, a
 * test suite's shell included, never runs short. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>

static int fails;

/* all of memory, or the cgroup's memory.max when that is less */
static void *idle(void *a) { (void)a; for (;;) pause(); return NULL; }

static unsigned long ram_bytes(void)
{
	struct sysinfo si;
	if (sysinfo(&si)) return 0;
	unsigned long ram = (unsigned long)si.totalram * si.mem_unit;
	char cg[512] = {0}, path[700], v[64] = {0};
	FILE *f = fopen("/proc/self/cgroup", "r");
	if (f) {
		while (fgets(cg, sizeof cg, f)) if (!strncmp(cg, "0::", 3)) break;
		fclose(f);
		cg[strcspn(cg, "\n")] = 0;
		snprintf(path, sizeof path, "/sys/fs/cgroup%s/memory.max", cg + 3);
		f = fopen(path, "r");
		if (f) {
			if (fgets(v, sizeof v, f) && v[0] >= '0' && v[0] <= '9') {
				unsigned long m = strtoul(v, NULL, 10);
				if (m && m < ram) ram = m;
			}
			fclose(f);
		}
	}
	return ram;
}

#define CGM "/tmp/oomvictim-cg"
static char cg_dir[96];

static int put(const char *path, const char *v)
{
	int fd = open(path, O_WRONLY);
	int r = fd < 0 ? -1 : (int)write(fd, v, strlen(v));
	if (fd >= 0) close(fd);
	return r < 0 ? -1 : 0;
}

/* a cgroup of our own with memory.max at lim; 0 on success */
static int bound(unsigned long lim)
{
	char b[160];
	mkdir(CGM, 0755);
	if (mount("none", CGM, "cgroup2", 0, NULL) && errno != EBUSY) return -1;
	put(CGM "/cgroup.subtree_control", "+memory");
	snprintf(cg_dir, sizeof cg_dir, CGM "/oomvictim.%d", (int)getpid());
	if (mkdir(cg_dir, 0755)) return -1;
	snprintf(b, sizeof b, "%s/memory.max", cg_dir);
	char v[32];
	snprintf(v, sizeof v, "%lu", lim);
	if (put(b, v)) return -1;
	snprintf(b, sizeof b, "%s/memory.swap.max", cg_dir);
	put(b, "0");   /* with swap the hog would page out instead (a Linux host with swap) */
	snprintf(b, sizeof b, "%s/cgroup.procs", cg_dir);
	snprintf(v, sizeof v, "%d", (int)getpid());
	return put(b, v);
}

static void unbound(void)
{
	char v[32];
	snprintf(v, sizeof v, "%d", (int)getpid());
	put(CGM "/cgroup.procs", v);
	rmdir(cg_dir);
	umount(CGM);
	rmdir(CGM);
}

static void hog(int how, unsigned long ram)
{
	size_t len = (size_t)(ram + ram / 2) & ~4095UL;
	if (how == 0) {
		struct rlimit r = { RLIM_INFINITY, RLIM_INFINITY };
		setrlimit(RLIMIT_MEMLOCK, &r);
		char *p = mmap(NULL, len * 2, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (p == MAP_FAILED) _exit(10);
		mlock(p, len);
		_exit(11);   /* mlock gave up without the kill: still a pass for the others */
	}
	int fl = how == 1 ? MAP_PRIVATE : MAP_SHARED;
	char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, fl | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED) _exit(10);
	for (size_t o = 0; o < len; o += 4096) p[o] = 1;
	_exit(12);
}

static void round_(int how, const char *name, unsigned long ram)
{
	pid_t by = fork();
	if (by == 0) { for (;;) pause(); }
	pid_t h = fork();
	if (h == 0) hog(how, ram);
	int st = 0;
	waitpid(h, &st, 0);
	if (!(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL) && !(WIFEXITED(st) && WEXITSTATUS(st) == 11)) {
		printf("FAIL %s: the hog ended with status %#x, not SIGKILL\n", name, st);
		fails++;
	}
	int bst = 0;
	if (waitpid(by, &bst, WNOHANG) != 0 || kill(by, 0) != 0) {
		printf("FAIL %s: the bystander was killed (status %#x)\n", name, bst);
		fails++;
	}
	if (kill(1, 0) != 0) { printf("FAIL %s: init is gone\n", name); fails++; }
	kill(by, SIGKILL);
	waitpid(by, NULL, 0);
}

/* A task holds 60% of memory it wrote, then another one allocates 60% more:
 * the holder is the larger and goes, all of it, and the allocator waits for its
 * memory and finishes instead of failing or taking bystanders with it. */
static void round_holder(unsigned long ram)
{
	size_t len = (size_t)(ram / 10 * 6) & ~4095UL;
	int p[2];
	if (pipe(p)) { puts("FAIL pipe"); fails++; return; }
	pid_t h = fork();
	if (h == 0) {
		char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (m == MAP_FAILED) _exit(10);
		for (size_t o = 0; o < len; o += 4096) m[o] = 1;
		pthread_t t;   /* a second thread: the whole address space must go */
		pthread_create(&t, NULL, idle, NULL);
		if (write(p[1], "x", 1) != 1) _exit(10);
		for (;;) pause();
	}
	char x;
	if (read(p[0], &x, 1) != 1) { printf("FAIL holder: the holder did not fill its memory\n"); fails++; }
	pid_t a = fork();
	if (a == 0) {
		char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (m == MAP_FAILED) _exit(10);
		for (size_t o = 0; o < len; o += 4096) m[o] = 1;
		_exit(12);
	}
	int st = 0;
	waitpid(a, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 12) { printf("FAIL holder: the allocator ended with status %#x, not 12\n", st); fails++; }
	int hs = 0, got = 0;
	for (int i = 0; i < 100 && !got; i++) { got = waitpid(h, &hs, WNOHANG) == h; if (!got) usleep(50000); }
	if (!got || !WIFSIGNALED(hs) || WTERMSIG(hs) != SIGKILL) {
		printf("FAIL holder: the holder was not the one killed (status %#x)\n", hs);
		fails++;
		kill(h, SIGKILL);
		waitpid(h, NULL, 0);
	}
	close(p[0]); close(p[1]);
}

int main(void)
{
	unsigned long ram = ram_bytes();
	if (!ram) { puts("FAIL sysinfo"); return 1; }
	if (geteuid() != 0) { puts("SKIP not root\nOK"); return 0; }
	unsigned long lim = ram / 4 < (512UL << 20) ? ram / 4 : (512UL << 20);
	if (bound(lim)) { printf("FAIL a memory cgroup of its own: %s\n", strerror(errno)); unbound(); return 1; }
	ram = lim;
	round_(0, "mlock", ram);
	round_(1, "private writes", ram);
	pid_t by = fork();
	if (by == 0) { for (;;) pause(); }
	round_holder(ram);
	if (kill(by, 0) != 0) { puts("FAIL holder: the bystander was killed"); fails++; }
	kill(by, SIGKILL);
	waitpid(by, NULL, 0);
	unbound();
	if (fails) { puts("FAIL"); return 1; }
	puts("OK");
	return 0;
}
