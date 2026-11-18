/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* madvise(MADV_DONTFORK) and MADV_DOFORK, as Linux has them: a forked child
 * gets no mapping where the parent said DONTFORK (touching it is SIGSEGV),
 * the rest of the region as usual, and the parent keeps its pages untouched.
 * MADV_DOFORK undoes it. MADV_WIPEONFORK gives the child the region
 * zero-filled (private anonymous memory only), MADV_KEEPONFORK undoes it.
 * QEMU marks guest RAM DONTFORK so a fork (libslirp spawning a guestfwd
 * command) does not turn the RAM a device is using into copy-on-write pages; without it the guest kept the old pages while QEMU
 * wrote into new ones. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int failed;
static sigjmp_buf jb;

static void on_segv(int sig) { (void)sig; siglongjmp(jb, 1); }

/* in a child: 0 if p reads as want, 1 if it reads otherwise, 2 if SIGSEGV */
static int child_reads(volatile char *p, char want)
{
	pid_t c = fork();
	if (c == 0) {
		struct sigaction sa;
		memset(&sa, 0, sizeof sa);
		sa.sa_handler = on_segv;
		sigaction(SIGSEGV, &sa, NULL);
		if (sigsetjmp(jb, 1)) _exit(2);
		_exit(*p == want ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 3;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *m = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { printf("FAIL: mmap\n"); return 1; }
	memset(m, 'a', pg);
	memset(m + pg, 'b', pg);
	memset(m + 2 * pg, 'c', pg);

	if (madvise(m + pg, pg, MADV_DONTFORK)) { printf("FAIL: MADV_DONTFORK: %s\n", strerror(errno)); return 1; }
	int r0 = child_reads(m, 'a'), r1 = child_reads(m + pg, 'b'), r2 = child_reads(m + 2 * pg, 'c');
	if (r0) { printf("FAIL: the child lost the page before the DONTFORK one (%d)\n", r0); failed = 1; }
	if (r1 != 2) { printf("FAIL: the child reached the DONTFORK page (%d), want SIGSEGV\n", r1); failed = 1; }
	if (r2) { printf("FAIL: the child lost the page after the DONTFORK one (%d)\n", r2); failed = 1; }
	/* the parent's pages are its own still, and writable */
	m[pg] = 'B';
	if (m[0] != 'a' || m[pg] != 'B' || m[2 * pg] != 'c') { printf("FAIL: the parent's region changed\n"); failed = 1; }

	if (madvise(m + pg, pg, MADV_DOFORK)) { printf("FAIL: MADV_DOFORK: %s\n", strerror(errno)); failed = 1; }
	r1 = child_reads(m + pg, 'B');
	if (r1) { printf("FAIL: after MADV_DOFORK the child does not see the page (%d)\n", r1); failed = 1; }

	/* WIPEONFORK: the child has the page, zero-filled; KEEPONFORK undoes it */
	if (madvise(m + 2 * pg, pg, MADV_WIPEONFORK)) { printf("FAIL: MADV_WIPEONFORK: %s\n", strerror(errno)); failed = 1; }
	r2 = child_reads(m + 2 * pg, 0);
	if (r2) { printf("FAIL: a WIPEONFORK page in the child is not zero (%d)\n", r2); failed = 1; }
	if (m[2 * pg] != 'c') { printf("FAIL: WIPEONFORK wiped the parent's page\n"); failed = 1; }
	if (madvise(m + 2 * pg, pg, MADV_KEEPONFORK)) { printf("FAIL: MADV_KEEPONFORK: %s\n", strerror(errno)); failed = 1; }
	r2 = child_reads(m + 2 * pg, 'c');
	if (r2) { printf("FAIL: after MADV_KEEPONFORK the child does not see the page (%d)\n", r2); failed = 1; }
	/* only private anonymous memory can be wiped */
	char *sh = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (sh != MAP_FAILED && (madvise(sh, pg, MADV_WIPEONFORK) == 0 || errno != EINVAL))
		{ printf("FAIL: WIPEONFORK on shared memory not EINVAL\n"); failed = 1; }

	if (madvise(m, pg, 12345) == 0 || errno != EINVAL) { printf("FAIL: unknown advice not EINVAL\n"); failed = 1; }

	printf(failed ? "FAIL\n" : "OK\n");
	return failed;
}
