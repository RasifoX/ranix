// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_AS counts what the address space maps, exactly: with the limit set
 * to VmSize plus a margin, mapping the margin succeeds and one page more is
 * ENOMEM — after a split and a merge (mprotect and back), a hole punched by
 * munmap, an mremap that grows, a MAP_GROWSDOWN region grown by a touch, and
 * in a forked child. Ranix summed every VMA on each mmap (O(n)); the space
 * now keeps the total, and this checks it never drifts from VmSize, which
 * still sums the VMAs. Linux agrees. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static long ps;
static unsigned long lim;

/* VmSize in bytes, read without stdio (its buffer would be a mapping) */
static unsigned long vmsize(void)
{
	char b[4096];
	int fd = open("/proc/self/status", O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return 0;
	b[n] = 0;
	char *p = strstr(b, "VmSize:");
	return p ? strtoul(p + 7, NULL, 10) * 1024 : 0;
}

/* the limit's room maps exactly: all of it, and not a page more */
static int exact(const char *where)
{
	unsigned long used = vmsize();
	if (used > lim) { printf("FAIL %s: VmSize %lu over limit %lu\n", where, used, lim); return 1; }
	size_t room = lim - used;
	void *r = NULL;
	if (room) {
		r = mmap(NULL, room, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
		if (r == MAP_FAILED) { printf("FAIL %s: room %zu does not map: %s\n", where, room, strerror(errno)); return 1; }
	}
	void *x = mmap(NULL, ps, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (x != MAP_FAILED) { printf("FAIL %s: a page past the limit mapped\n", where); return 1; }
	if (errno != ENOMEM) { printf("FAIL %s: past the limit errno %d\n", where, errno); return 1; }
	if (r) munmap(r, room);
	return 0;
}

int main(void)
{
	ps = sysconf(_SC_PAGESIZE);
	setvbuf(stdout, NULL, _IONBF, 0);   /* no stdio buffer mapping later */
	unsigned long v0 = vmsize();
	if (!v0) { puts("FAIL no VmSize"); return 1; }
	lim = v0 + 256 * ps;
	struct rlimit rl = { lim, RLIM_INFINITY };   /* the soft limit counts; raised briefly below */
	if (setrlimit(RLIMIT_AS, &rl)) { puts("FAIL setrlimit"); return 1; }
	if (exact("start")) return 1;

	char *a = mmap(NULL, 32 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED) { puts("FAIL mmap a"); return 1; }
	if (exact("mmap")) return 1;
	if (mprotect(a + 5 * ps, ps, PROT_READ)) { puts("FAIL mprotect"); return 1; }
	if (exact("split")) return 1;
	if (mprotect(a + 5 * ps, ps, PROT_READ | PROT_WRITE)) { puts("FAIL mprotect back"); return 1; }
	if (exact("merge")) return 1;
	if (munmap(a + 10 * ps, 2 * ps)) { puts("FAIL munmap"); return 1; }
	if (exact("hole")) return 1;
	/* grow the last piece (a+12..a+32) by 8 pages, moving if it must */
	char *g = mremap(a + 12 * ps, 20 * ps, 28 * ps, MREMAP_MAYMOVE);
	if (g == MAP_FAILED) { printf("FAIL mremap %s\n", strerror(errno)); return 1; }
	if (exact("mremap")) return 1;

	/* a stack-like region grown down by a touch below its start */
	/* it grows only with stack_guard_gap (256 pages) free under it: find a
	 * hole that wide with the limit lifted for the probe, then map at its top */
	struct rlimit open_rl = { RLIM_INFINITY, RLIM_INFINITY };
	if (setrlimit(RLIMIT_AS, &open_rl)) { puts("FAIL lift"); return 1; }
	char *h = mmap(NULL, 1024 * ps, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (h == MAP_FAILED) { puts("FAIL probe"); return 1; }
	munmap(h, 1024 * ps);
	if (setrlimit(RLIMIT_AS, &rl)) { puts("FAIL restore"); return 1; }
	char *s = mmap(h + 1020 * ps, 4 * ps, PROT_READ | PROT_WRITE,
	               MAP_PRIVATE | MAP_ANONYMOUS | MAP_GROWSDOWN | MAP_FIXED_NOREPLACE, -1, 0);
	if (s != h + 1020 * ps) { puts("FAIL mmap growsdown"); return 1; }
	unsigned long before = vmsize();
	s[-1] = 1;   /* the page under it: the region grows */
	if (vmsize() <= before) { puts("FAIL growsdown did not grow"); return 1; }
	if (exact("growsdown")) return 1;

	pid_t c = fork();
	if (c == 0) _exit(exact("child") || munmap(a, ps) || exact("child munmap"));
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { puts("FAIL child"); return 1; }
	if (exact("after child")) return 1;
	puts("OK");
	return 0;
}
