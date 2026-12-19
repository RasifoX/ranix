// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mseal(2), Linux 6.10 (462, 64-bit only): sealed mappings cannot be
 * unmapped, reprotected, moved, resized or mapped over (EPERM, and nothing in
 * the call's range changes), and read-only private memory cannot be discarded
 * by madvise; writable memory may be. Sealing part of a mapping splits it; a
 * gap in the range is ENOMEM and seals nothing; flags or an unaligned address
 * are EINVAL; len 0 and sealing twice succeed. A forked child keeps the seal,
 * and /proc/self/smaps names it "sl". Ranix answered ENOSYS. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef __x86_64__
int main(void)
{
	printf("OK (x86_64 only)\n");
	return 0;
}
#else
#define NR_MSEAL 462
#define PG 4096UL
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long ms(void *a, size_t len, unsigned long fl) { return syscall(NR_MSEAL, a, len, fl); }
#define EPERM_OR_FAIL(call, what) do { errno = 0; long r_ = (long)(call); \
	if (r_ != -1 || errno != EPERM) FAIL("%s: %ld %s", what, r_, strerror(errno)); } while (0)

/* the VmFlags line of the smaps entry that starts at a */
static int smaps_sealed(void *a)
{
	FILE *f = fopen("/proc/self/smaps", "r");
	if (!f) return -1;
	char line[512];
	int in = 0, r = -1;
	unsigned long lo, hi;
	char perm[8];
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perm) == 3)   /* an entry's first line */
			in = lo == (unsigned long)a;
		else if (in && !strncmp(line, "VmFlags:", 8)) { r = strstr(line, " sl") != NULL; break; }
	}
	fclose(f);
	return r;
}

static int arguments(char *p)
{
	if (ms(p, PG, 1) != -1 || errno != EINVAL) FAIL("flags 1: %s", strerror(errno));
	if (ms(p + 1, PG, 0) != -1 || errno != EINVAL) FAIL("unaligned: %s", strerror(errno));
	if (ms(p, 0, 0) != 0) FAIL("len 0: %s", strerror(errno));
	char *g = mmap(NULL, 3 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	munmap(g + PG, PG);
	if (ms(g, 3 * PG, 0) != -1 || errno != ENOMEM) FAIL("gap: %s", strerror(errno));
	if (munmap(g, PG) || munmap(g + 2 * PG, PG)) FAIL("a failed mseal sealed: %s", strerror(errno));
	return 0;
}

int main(void)
{
	char *p = mmap(NULL, 4 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED) FAIL("mmap");
	memset(p, 'a', 4 * PG);
	if (ms(p + PG, 2 * PG, 0)) FAIL("mseal: %s", strerror(errno));
	if (ms(p + PG, 2 * PG, 0)) FAIL("mseal again: %s", strerror(errno));
	if (arguments(p)) return 1;

	EPERM_OR_FAIL(munmap(p + PG, PG), "munmap sealed");
	EPERM_OR_FAIL(munmap(p, 4 * PG), "munmap across");
	if (p[0] != 'a' || p[3 * PG] != 'a') FAIL("a refused munmap unmapped");
	EPERM_OR_FAIL(mprotect(p + PG, PG, PROT_READ), "mprotect sealed");
	EPERM_OR_FAIL(mprotect(p, 2 * PG, PROT_READ), "mprotect across");
	p[0] = 'b';   /* still writable: the refused mprotect changed nothing */
	EPERM_OR_FAIL(mremap(p + PG, PG, 4 * PG, MREMAP_MAYMOVE), "mremap grow");
	EPERM_OR_FAIL(mremap(p + PG, 2 * PG, PG, 0), "mremap shrink");
	errno = 0;
	if (mmap(p + PG, PG, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) != MAP_FAILED || errno != EPERM)
		FAIL("MAP_FIXED over sealed: %s", strerror(errno));
	char *o = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	EPERM_OR_FAIL(mremap(o, PG, PG, MREMAP_MAYMOVE | MREMAP_FIXED, p + PG), "mremap onto sealed");
	if (madvise(p + PG, PG, MADV_DONTNEED)) FAIL("DONTNEED of writable sealed: %s", strerror(errno));

	int s = smaps_sealed(p + PG);
	if (s != 1) FAIL("smaps VmFlags sl: %d", s);
	if (smaps_sealed(p) == 1) FAIL("the unsealed head is sealed in smaps");
	if (munmap(p, PG) || mprotect(p + 3 * PG, PG, PROT_READ)) FAIL("unsealed ends: %s", strerror(errno));

	pid_t c = fork();
	if (c == 0) _exit(munmap(p + PG, PG) == -1 && errno == EPERM ? 0 : 1);
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("forked child unmapped a sealed page");

	char *r = mmap(NULL, 2 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	memset(r, 'r', 2 * PG);
	if (mprotect(r, 2 * PG, PROT_READ) || ms(r, 2 * PG, 0)) FAIL("read-only seal: %s", strerror(errno));
	EPERM_OR_FAIL(madvise(r, PG, MADV_DONTNEED), "DONTNEED of read-only sealed");
	EPERM_OR_FAIL(madvise(r, PG, MADV_FREE), "FREE of read-only sealed");
	if (madvise(r, PG, MADV_WILLNEED)) FAIL("WILLNEED of sealed: %s", strerror(errno));
	if (r[0] != 'r' || r[PG] != 'r') FAIL("read-only sealed contents lost");
	printf("OK\n");
	return 0;
}
#endif
