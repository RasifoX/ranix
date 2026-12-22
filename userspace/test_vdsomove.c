/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A program moves its own vDSO with mremap, [vvar] and [vdso] together, as CRIU's
 * restorer does. The moved code reads the kernel's live time page, not a copy of
 * it; /proc/self/maps names both at the new place; a signal handler returns; a
 * fork has them there too; and neither can grow. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <link.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
#define TRIES 50   /* of 20 ms: the time page must change at least once in a second */

static int fails;
static volatile sig_atomic_t handled;

static void ok(int good, const char *what)
{
	if (good) return;
	printf("FAIL %s: %s\n", what, strerror(errno));
	fails++;
}

static int region(const char *name, uintptr_t *lo, uintptr_t *hi)
{
	char l[256];
	int found = 0;
	size_t n = strlen(name);
	FILE *f = fopen("/proc/self/maps", "r");
	while (f && !found && fgets(l, sizeof l, f)) {
		size_t k = strcspn(l, "\n");
		l[k] = 0;
		if (k > n && !strcmp(l + k - n, name)) found = sscanf(l, "%lx-%lx", lo, hi) == 2;
	}
	if (f) fclose(f);
	return found;
}

/* a symbol's offset in the image mapped at base; 0: not there */
static uintptr_t symbol(uintptr_t base, const char *want)
{
	const ElfW(Ehdr) *e = (const void *)base;
	const ElfW(Phdr) *p = (const void *)(base + e->e_phoff);
	const ElfW(Dyn) *d = NULL;
	const ElfW(Sym) *s = NULL;
	const ElfW(Word) *hash = NULL;
	const char *str = NULL;
	uintptr_t load = 0;
	for (int i = 0; i < e->e_phnum; i++) {
		if (p[i].p_type == PT_LOAD && !load) load = base - p[i].p_vaddr + p[i].p_offset;
		if (p[i].p_type == PT_DYNAMIC) d = (const void *)(base + p[i].p_offset);
	}
	for (; d && d->d_tag; d++) {
		if (d->d_tag == DT_SYMTAB) s = (const void *)(load + d->d_un.d_ptr);
		if (d->d_tag == DT_STRTAB) str = (const void *)(load + d->d_un.d_ptr);
		if (d->d_tag == DT_HASH) hash = (const void *)(load + d->d_un.d_ptr);
	}
	for (unsigned i = 0; s && str && hash && i < hash[1]; i++)
		if (!strcmp(str + s[i].st_name, want)) return s[i].st_value + load - base;
	return 0;
}

static void on_signal(int sig) { (void)sig; handled = 1; }

/* the kernel writes the time page all the time: a copy of it never changes */
static int live(const void *page)
{
	unsigned char was[PG];
	memcpy(was, page, PG);
	for (int i = 0; i < TRIES; i++) {
		usleep(20000);
		if (memcmp(was, page, PG)) return 1;
	}
	return 0;
}

static int same_time(int (*gettime)(clockid_t, struct timespec *))
{
	struct timespec a, b;
	if (syscall(SYS_clock_gettime, CLOCK_MONOTONIC, &a) || gettime(CLOCK_MONOTONIC, &b)) return 0;
	return b.tv_sec - a.tv_sec <= 1 && a.tv_sec - b.tv_sec <= 1;
}

int main(void)
{
	uintptr_t vl, vh, dl, dh, l, h;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (!region("[vdso]", &dl, &dh) || !region("[vvar]", &vl, &vh)) { puts("FAIL no [vdso] or [vvar] in maps"); puts("FAIL"); return 1; }
	uintptr_t off = symbol(dl, "__vdso_clock_gettime"), lo = vl < dl ? vl : dl, len = (vh > dh ? vh : dh) - lo;
	ok(live((void *)vl), "the time page changes before the move");
	errno = 0;
	ok(mremap((void *)dl, dh - dl, dh - dl + PG, MREMAP_MAYMOVE) == MAP_FAILED && errno == EFAULT, "[vdso] cannot grow: EFAULT");

	char *to = mmap(NULL, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	void *v = mremap((void *)vl, vh - vl, vh - vl, MREMAP_MAYMOVE | MREMAP_FIXED, to + (vl - lo));
	ok(v == to + (vl - lo), "mremap of [vvar]");
	void *d = mremap((void *)dl, dh - dl, dh - dl, MREMAP_MAYMOVE | MREMAP_FIXED, to + (dl - lo));
	ok(d == to + (dl - lo), "mremap of [vdso]");
	/* no clock call of the C library from here on: it would use the old place */
	if (v == MAP_FAILED || d == MAP_FAILED) { puts("FAIL"); return 1; }

	int (*gettime)(clockid_t, struct timespec *) = off ? (int (*)(clockid_t, struct timespec *))((uintptr_t)d + off) : NULL;
	ok(live(v), "the moved time page changes: it is the kernel's, not a copy");
	ok(!gettime || same_time(gettime), "the moved clock_gettime agrees with the system call");
	ok(region("[vdso]", &l, &h) && l == (uintptr_t)d && h - l == dh - dl, "maps names [vdso] at the new place");
	ok(region("[vvar]", &l, &h) && l == (uintptr_t)v && h - l == vh - vl, "maps names [vvar] at the new place");
	signal(SIGUSR1, on_signal);
	raise(SIGUSR1);
	ok(handled, "a signal handler returns after the move");

	int st = 0;
	pid_t kid = fork();
	if (!kid) _exit(!(live(v) && (!gettime || same_time(gettime))));
	waitpid(kid, &st, 0);
	ok(WIFEXITED(st) && !WEXITSTATUS(st), "a fork's time page and clock at the new place");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
