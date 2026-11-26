/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* x86_64 address space as AddressSanitizer needs it, as Linux lays it out:
 * nothing in [0x7fff8000, 0x10007fff8000), where ASan maps its shadow with
 * MAP_FIXED (Ranix put mmap at 1-65 GB and an ASan program aborted: "Shadow
 * memory range interleaves with an existing memory mapping"); and MAP_32BIT
 * gives a page-aligned address below 2 GB, in every new process (a fresh address
 * space started its MAP_32BIT cursor from whatever its page held before: an odd
 * address, a segfault). Checks: the whole range reserves with
 * MAP_FIXED_NOREPLACE, PROT_NONE and MAP_NORESERVE, as ASan does; a fresh
 * mapping and libc's own code lie outside it; MAP_32BIT lands below 2 GB.
 * Other arches: OK (their sanitizer layouts differ).
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

#if defined(__x86_64__)
static int map32_ok(void)
{
	void *b = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	int ok = b != MAP_FAILED && !((uintptr_t)b & 4095) && (uintptr_t)b + 8192 <= 0x80000000UL;
	if (ok) { ((volatile char *)b)[0] = 1; munmap(b, 8192); }
	return ok;
}
#endif

int main(int argc, char **argv)
{
#if defined(__x86_64__)
	if (argc > 1 && !strcmp(argv[1], "map32")) return map32_ok() ? 0 : 1;
	int bad = 0;
	for (int i = 0; i < 20; i++) {   /* new address spaces, on recycled pages */
		pid_t c = fork();
		if (c == 0) { execl("/proc/self/exe", argv[0], "map32", (char *)0); _exit(2); }
		int st = 0;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) bad++;
	}
	CHECK(!bad, "MAP_32BIT in %d of 20 new processes gave no page below 2 GB", bad);
	const uintptr_t lo = 0x7fff8000UL, hi = 0x10007fff8000UL;
	void *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	CHECK(a != MAP_FAILED && ((uintptr_t)a < lo || (uintptr_t)a >= hi), "a fresh mapping at %p is in the shadow range", a);
	uintptr_t code = (uintptr_t)&memcpy;
	CHECK(code < lo || code >= hi, "libc code at %#lx is in the shadow range", (unsigned long)code);
	void *s = mmap((void *)lo, hi - lo, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
	CHECK(s == (void *)lo, "reserving the shadow range: %p (%s)", s, strerror(errno));
	if (s == (void *)lo) munmap(s, hi - lo);
	CHECK(map32_ok(), "MAP_32BIT gave no page-aligned page below 2 GB");
#else
	(void)argc; (void)argv;
#endif
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
