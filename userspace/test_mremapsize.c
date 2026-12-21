/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* mremap's sizes are page-rounded before they are judged, as Linux's: a size
 * that rounds to 0 (one near SIZE_MAX wraps) is EINVAL, as an old range running
 * past user space, a new size past it ENOMEM (EINVAL for a fixed move),
 * and every refused call leaves the mapping as it was, mapped and holding its
 * data. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/* the system call itself: musl's wrapper answers ENOMEM for a size past
 * PTRDIFF_MAX without asking the kernel */
static void *sys_mremap(void *a, size_t o, size_t n, int f, void *to)
{
	return (void *)syscall(SYS_mremap, a, o, n, f, to);
}

static int fails;

static void expect(const char *what, void *r, int want, char *p)
{
	int e = errno;
	if (r != MAP_FAILED) printf("FAIL %s: returned %p, want %s\n", what, r, strerror(want)), fails++;
	else if (e != want) printf("FAIL %s: %s, want %s\n", what, strerror(e), strerror(want)), fails++;
	unsigned char v;
	if (mincore(p, 4096, &v) != 0) printf("FAIL %s: the mapping is gone (%s)\n", what, strerror(errno)), fails++;
	else if (p[0] != 'm' || p[4095] != 'r') printf("FAIL %s: the data changed\n", what), fails++;
}

int main(void)
{
	char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *q = mmap(NULL, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED || q == MAP_FAILED) { puts("FAIL mmap"); return 1; }
	p[0] = 'm'; p[4095] = 'r';
	expect("new size SIZE_MAX-100", sys_mremap(p, 4096, SIZE_MAX - 100, MREMAP_MAYMOVE, NULL), EINVAL, p);
	expect("new size SIZE_MAX-100, no move", sys_mremap(p, 4096, SIZE_MAX - 100, 0, NULL), EINVAL, p);
	expect("new size 0", sys_mremap(p, 4096, 0, MREMAP_MAYMOVE, NULL), EINVAL, p);
	expect("old size SIZE_MAX-100", sys_mremap(p, SIZE_MAX - 100, 4096, MREMAP_MAYMOVE, NULL), EINVAL, p);
	expect("old size 2^60", sys_mremap(p, (size_t)1 << 60, 4096, MREMAP_MAYMOVE, NULL), EINVAL, p);
	expect("new size 2^60", sys_mremap(p, 4096, (size_t)1 << 60, MREMAP_MAYMOVE, NULL), ENOMEM, p);
	expect("new size 2^60, fixed", sys_mremap(p, 4096, (size_t)1 << 60, MREMAP_MAYMOVE | MREMAP_FIXED, q), EINVAL, p);
	expect("unknown flag", sys_mremap(p, 4096, 8192, MREMAP_MAYMOVE | 0x80, NULL), EINVAL, p);
	/* a move keeps the protection: read-only stays read-only */
	if (mprotect(p, 4096, PROT_READ)) { puts("FAIL mprotect"); return 1; }
	char *n = sys_mremap(p, 4096, 8192, MREMAP_MAYMOVE | MREMAP_FIXED, q);
	if (n == MAP_FAILED) printf("FAIL fixed move: %s\n", strerror(errno)), fails++;
	else {
		if (n[0] != 'm' || n[4095] != 'r') printf("FAIL fixed move: the data did not come along\n"), fails++;
		if (mprotect(n, 4096, PROT_READ) || msync(n, 4096, MS_ASYNC)) printf("FAIL moved mapping: %s\n", strerror(errno)), fails++;
	}
	if (fails) return 1;
	puts("OK");
	return 0;
}
