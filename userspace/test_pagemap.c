// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /proc/PID/pagemap as Linux lays it out: 8 bytes per page at offset
 * (address / page size) * 8. Bit 63 present, 61 a file's or shared page,
 * 56 mapped only here, 0-54 the frame number, shown only with CAP_SYS_ADMIN.
 * A touched private page is present and exclusive, an untouched one is not;
 * a page of a file mapping and of a shared anonymous mapping carry bit 61;
 * a hole reads as zeros, quickly; a misaligned offset or length is EINVAL;
 * past the end of user space a read returns 0 bytes; a task that dropped
 * root sees present but frame 0. LTP mmap12 checks a frame. Linux agrees. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define PRESENT   (1ULL << 63)
#define FILEPG    (1ULL << 61)
#define EXCL      (1ULL << 56)
#define FRAME     ((1ULL << 55) - 1)

static long ps;

static int entry(int fd, const void *a, uint64_t *e)
{
	off_t off = (off_t)((uintptr_t)a / (uintptr_t)ps) * 8;
	return pread(fd, e, 8, off) == 8 ? 0 : -1;
}

int main(void)
{
	ps = sysconf(_SC_PAGESIZE);
	int fd = open("/proc/self/pagemap", O_RDONLY);
	if (fd < 0) FAIL("open pagemap: %s", strerror(errno));

	char *a = mmap(NULL, 4 * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED) FAIL("mmap");
	a[0] = 1; a[2 * ps] = 1;
	uint64_t e[4];
	for (int i = 0; i < 4; i++) if (entry(fd, a + i * ps, &e[i])) FAIL("pread %d: %s", i, strerror(errno));
	if (!(e[0] & PRESENT) || !(e[2] & PRESENT)) FAIL("touched not present %llx %llx", (unsigned long long)e[0], (unsigned long long)e[2]);
	if ((e[1] & PRESENT) || (e[3] & PRESENT)) FAIL("untouched present %llx %llx", (unsigned long long)e[1], (unsigned long long)e[3]);
	if (!(e[0] & EXCL)) FAIL("private page not exclusive %llx", (unsigned long long)e[0]);
	if (e[0] & FILEPG) FAIL("anon page marked file %llx", (unsigned long long)e[0]);
	int root = geteuid() == 0;
	if (root && !(e[0] & FRAME)) FAIL("root sees no frame");
	if (root && (e[0] & FRAME) == (e[2] & FRAME)) FAIL("two pages, one frame");

	/* one read of several entries matches the single ones */
	uint64_t many[4];
	if (pread(fd, many, sizeof many, (off_t)((uintptr_t)a / ps) * 8) != sizeof many) FAIL("pread 4");
	if (memcmp(many, e, sizeof e)) FAIL("multi-entry read differs");

	/* a file's page and a shared anonymous page: bit 61 */
	char *s = mmap(NULL, ps, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (s == MAP_FAILED) FAIL("mmap shared");
	s[0] = 1;
	if (entry(fd, s, &e[0]) || !(e[0] & PRESENT) || !(e[0] & FILEPG)) FAIL("shared anon %llx", (unsigned long long)e[0]);
	int ff = open("/bin/test_pagemap", O_RDONLY);
	if (ff < 0) ff = open("/proc/self/exe", O_RDONLY);
	if (ff < 0) FAIL("open self");
	volatile char *m = mmap(NULL, ps, PROT_READ, MAP_PRIVATE, ff, 0);
	if (m == MAP_FAILED) FAIL("mmap file");
	(void)m[0];
	if (entry(fd, (void *)m, &e[0]) || !(e[0] & PRESENT) || !(e[0] & FILEPG)) FAIL("file page %llx", (unsigned long long)e[0]);

	/* a hole: unmap a 64 MB reservation and read its 16384 entries */
	size_t hl = 64UL << 20;
	char *h = mmap(NULL, hl, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (h == MAP_FAILED) FAIL("mmap hole");
	munmap(h, hl);
	size_t ne = hl / ps;
	uint64_t *buf = malloc(ne * 8);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	ssize_t r = pread(fd, buf, ne * 8, (off_t)((uintptr_t)h / ps) * 8);
	clock_gettime(CLOCK_MONOTONIC, &t1);
	if (r != (ssize_t)(ne * 8)) FAIL("hole read %zd", r);
	for (size_t i = 0; i < ne; i++) if (buf[i]) FAIL("hole entry %zu = %llx", i, (unsigned long long)buf[i]);
	double ms = (t1.tv_sec - t0.tv_sec) * 1e3 + (t1.tv_nsec - t0.tv_nsec) / 1e6;
	if (ms > 200) FAIL("hole read took %.0f ms", ms);

	/* whole entries only */
	if (pread(fd, e, 8, 4) != -1 || errno != EINVAL) FAIL("misaligned offset not EINVAL");
	if (pread(fd, e, 4, 0) != -1 || errno != EINVAL) FAIL("short length not EINVAL");
	/* past the end of user space: nothing */
	if (pread(fd, e, 8, (off_t)1 << 60) != 0) FAIL("read past end not 0");

	/* without CAP_SYS_ADMIN: present, frame hidden */
	if (root) {
		pid_t c = fork();
		if (c == 0) {
			if (setresuid(65534, 65534, 65534)) _exit(2);
			/* the uid change left it undumpable: /proc/self then belongs to
			 * root (0400) and does not open; dumpable again, it is the task's */
			prctl(PR_SET_DUMPABLE, 1);
			int f2 = open("/proc/self/pagemap", O_RDONLY);
			if (f2 < 0) _exit(3);
			uint64_t x;
			if (entry(f2, a, &x) || !(x & PRESENT)) _exit(4);
			_exit(x & FRAME ? 5 : 0);
		}
		int st;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("unprivileged child status %d", WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	}
	puts("OK");
	return 0;
}
