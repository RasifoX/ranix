// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* MAP_GROWSDOWN, as Linux: a region mapped with it grows down when the page
 * just below it is touched, as long as the region under it stays the stack
 * guard gap (256 pages) away; with a page mapped in its way it does not grow
 * and the touch is SIGSEGV. Ranix only grew the main stack (LTP mmap18). The
 * child touches 64 pages down from an 8-page region; /proc/self/maps then shows
 * the region 64 pages long. OK. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long pg;

static unsigned long region_start(unsigned long end)
{
	FILE *f = fopen("/proc/self/maps", "r");
	char l[512];
	unsigned long a, b, r = 0;
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "%lx-%lx", &a, &b) == 2 && b == end) r = a;
	if (f) fclose(f);
	return r;
}

/* the child: map 8 of 64 stack pages at the top of a hole, optionally a page
 * in its way, touch every page down to the bottom; exit 0 if all went */
static int child(int block)
{
	long stack = 64 * pg, reserved = 256 * pg + stack;
	char *start = mmap(NULL, reserved, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (start == MAP_FAILED) return 10;
	munmap(start, reserved);
	char *top = start + reserved, *bottom = top - stack;
	if (mmap(top - 8 * pg, 8 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_GROWSDOWN, -1, 0) == MAP_FAILED) return 11;
	if (block && mmap(bottom, pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == MAP_FAILED) return 12;
	for (char *a = top - pg; a >= bottom + (block ? pg : 0); a -= pg) *(volatile char *)a = 1;
	if (!block && region_start((unsigned long)top) != (unsigned long)bottom) return 13;
	return 0;
}

int main(void)
{
	pg = sysconf(_SC_PAGESIZE);
	int st;
	pid_t c = fork();
	if (c == 0) _exit(child(0));
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st))
		FAIL("growing a MAP_GROWSDOWN region down 56 pages: %s %d (13: maps does not show it grown)",
		     WIFSIGNALED(st) ? "killed by signal" : "status", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
	c = fork();
	if (c == 0) _exit(child(1));
	waitpid(c, &st, 0);
	if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV)
		FAIL("with a page in its way the region grew (status %d), want SIGSEGV", st);
	puts("OK");
	return 0;
}
