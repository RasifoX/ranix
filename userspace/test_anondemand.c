/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Anonymous memory is demand-paged, as Linux: a reservation costs no resident
 * memory until it is touched, whatever its protection (write-only, exec-only,
 * PROT_NONE), private or shared, and however it is made: mmap, brk, mprotect
 * of a PROT_NONE reservation, mremap growth and move. Only MAP_POPULATE asks for
 * the pages up front. Run as an unprivileged user (nobody), reservations of 40%
 * of RAM, three at a time, leave a bystander process alive, and one reservation
 * larger than RAM and swap together is refused (vm.overcommit_memory 0). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>

#define MB (1024UL * 1024)
#define RES (64 * MB)          /* each reservation */
#define SLACK (8 * MB)         /* page tables and the test's own pages */

static long rss_bytes(void)
{
	char b[128];
	int fd = open("/proc/self/statm", O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return -1;
	b[n] = 0;
	unsigned long size = 0, res = 0;
	if (sscanf(b, "%lu %lu", &size, &res) != 2) return -1;
	return (long)(res * 4096);
}

static uintptr_t kbrk(uintptr_t a) { return (uintptr_t)syscall(SYS_brk, a); }

static int fails;
static void bad(const char *what, long a, long b)
{
	printf("FAIL %s (%ld %ld)\n", what, a, b);
	fails++;
}

/* a reservation of RES with prot and flags must not raise the resident size */
static void reserve(const char *what, int prot, int flags)
{
	long r0 = rss_bytes();
	void *p = mmap(NULL, RES, prot, flags | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) {
		if (errno == EINVAL && (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC))) return;   /* an odd prot refused: fine */
		bad(what, errno, 0);
		return;
	}
	long r1 = rss_bytes();
	if (r1 - r0 > (long)SLACK) bad(what, r0, r1);
	munmap(p, RES);
}

static void part_mmap(void)
{
	static const struct { const char *n; int prot; } P[] = {
		{ "write", PROT_WRITE }, { "exec", PROT_EXEC }, { "write-exec", PROT_WRITE | PROT_EXEC },
		{ "read-write", PROT_READ | PROT_WRITE }, { "none", PROT_NONE },
		{ "growsdown-bit", 0x01000000 },
	};
	char n[64];
	for (unsigned i = 0; i < sizeof P / sizeof P[0]; i++) {
		snprintf(n, sizeof n, "private %s reservation resident", P[i].n);
		reserve(n, P[i].prot, MAP_PRIVATE);
		snprintf(n, sizeof n, "shared %s reservation resident", P[i].n);
		reserve(n, P[i].prot, MAP_SHARED);
	}
	long r0 = rss_bytes();
	void *g = mmap(NULL, RES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_GROWSDOWN, -1, 0);
	if (g == MAP_FAILED) bad("growsdown mmap", errno, 0);
	else { if (rss_bytes() - r0 > (long)SLACK) bad("growsdown reservation resident", r0, rss_bytes()); munmap(g, RES); }
}

/* a write-only page is written, then read back after mprotect */
static void part_writeonly(void)
{
	volatile unsigned char *p = mmap(NULL, 4096, PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { bad("write-only mmap", errno, 0); return; }
	p[17] = 0x5a;
	if (mprotect((void *)p, 4096, PROT_READ)) bad("write-only mprotect", errno, 0);
	else if (p[17] != 0x5a) bad("write-only readback", p[17], 0x5a);
	munmap((void *)p, 4096);
}

/* PROT_NONE reserved, then opened up: still nothing resident until touched */
static void part_mprotect(void)
{
	long r0 = rss_bytes();
	unsigned char *p = mmap(NULL, RES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { bad("none mmap", errno, 0); return; }
	if (mprotect(p, RES, PROT_WRITE)) bad("mprotect write", errno, 0);
	if (rss_bytes() - r0 > (long)SLACK) bad("mprotect write resident", r0, rss_bytes());
	if (mprotect(p, RES, PROT_READ | PROT_WRITE)) bad("mprotect rw", errno, 0);
	if (rss_bytes() - r0 > (long)SLACK) bad("mprotect rw resident", r0, rss_bytes());
	p[RES - 1] = 1;
	if (p[RES - 1] != 1 || p[0] != 0) bad("mprotect touch", p[RES - 1], p[0]);
	munmap(p, RES);
}

/* the heap grows by reservation too */
static void part_brk(void)
{
	uintptr_t cur = kbrk(0);
	long r0 = rss_bytes();
	if (kbrk(cur + RES) != cur + RES) { bad("brk grow", (long)cur, (long)kbrk(0)); return; }
	if (rss_bytes() - r0 > (long)SLACK) bad("brk reservation resident", r0, rss_bytes());
	volatile char *top = (volatile char *)(cur + RES - 1);
	*top = 7;
	if (*top != 7) bad("brk touch", *top, 7);
	if (kbrk(cur) != cur) bad("brk shrink", (long)kbrk(0), (long)cur);
}

/* mremap: growth adds a reservation; a move carries only the touched pages */
static void part_mremap(void)
{
	long r0 = rss_bytes();
	char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) { bad("mremap mmap", errno, 0); return; }
	p[0] = 'r';
	char *q = mremap(p, 4096, RES, MREMAP_MAYMOVE);
	if (q == MAP_FAILED) { bad("mremap grow", errno, 0); munmap(p, 4096); return; }
	if (rss_bytes() - r0 > (long)SLACK) bad("mremap grow resident", r0, rss_bytes());
	if (q[0] != 'r') bad("mremap grow data", q[0], 'r');
	/* move it, untouched pages and all, to a fixed place */
	char *hole = mmap(NULL, RES + 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (hole == MAP_FAILED) { bad("mremap hole", errno, 0); munmap(q, RES); return; }
	char *m = mremap(q, RES, RES + 4096, MREMAP_MAYMOVE | MREMAP_FIXED, hole);
	if (m == MAP_FAILED) { bad("mremap move", errno, 0); munmap(q, RES); munmap(hole, RES + 4096); return; }
	if (rss_bytes() - r0 > (long)SLACK) bad("mremap move resident", r0, rss_bytes());
	if (m[0] != 'r' || m[RES / 2] != 0) bad("mremap move data", m[0], m[RES / 2]);
	munmap(m, RES + 4096);
}

/* MAP_POPULATE does fill: that is what it asks for */
static void part_populate(void)
{
	long r0 = rss_bytes();
	void *p = mmap(NULL, 8 * MB, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (p == MAP_FAILED) { bad("populate mmap", errno, 0); return; }
	if (rss_bytes() - r0 < (long)(7 * MB)) bad("populate not resident", r0, rss_bytes());
	munmap(p, 8 * MB);
}

/* Reservations as large as RAM leave others alone; one larger than RAM and
 * swap is refused (the overcommit heuristic, mode 0). */
static void part_big(void)
{
	struct sysinfo si;
	if (sysinfo(&si)) { bad("sysinfo", errno, 0); return; }
	unsigned long ram = (unsigned long)si.totalram * si.mem_unit;
	unsigned long swp = (unsigned long)si.totalswap * si.mem_unit;
	size_t big = (size_t)(ram / 5 * 2) & ~4095UL;

	pid_t by = fork();
	if (by == 0) { for (;;) pause(); }
	for (int i = 0; i < 3; i++) {
		if (mmap(NULL, big, PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) bad("big write-only", errno, i);
		if (mmap(NULL, big, PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0) == MAP_FAILED) bad("big shared", errno, i);
		uintptr_t cur = kbrk(0);
		/* a heap that starts under the vDSO ends there: malloc goes on with mmap */
		size_t up = cur <= 0x3fff0000UL && big > 0x3fff0000UL - cur ? (0x3fff0000UL - cur) & ~4095UL : big;
		if (kbrk(cur + up) != cur + up) bad("big brk", i, 0);
	}
	int st = 0;
	if (waitpid(by, &st, WNOHANG) != 0 || kill(by, 0) != 0) bad("bystander gone", st, 0);
	kill(by, SIGKILL);
	waitpid(by, &st, 0);

	char oc = '?';
	int fd = open("/proc/sys/vm/overcommit_memory", O_RDONLY);
	if (fd >= 0) { if (read(fd, &oc, 1) != 1) oc = '?'; close(fd); }
	if (oc == '0') {
		size_t huge = (size_t)((ram + swp) * 2) & ~4095UL;
		if (mmap(NULL, huge, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED)
			bad("over RAM+swap mmap accepted", (long)huge, 0);
		uintptr_t cur = kbrk(0);
		if (kbrk(cur + huge) != cur) bad("over RAM+swap brk accepted", (long)huge, 0);
	}
}

int main(void)
{
	pid_t c = fork();
	if (c == 0) {
		if (getuid() == 0 && (setgid(65534) || setuid(65534))) { printf("FAIL setuid\n"); _exit(1); }
		part_mmap();
		part_writeonly();
		part_mprotect();
		part_brk();
		part_mremap();
		part_populate();
		part_big();
		_exit(fails ? 1 : 0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL child status=%x\n", st); return 1; }
	printf("OK\n");
	return 0;
}
