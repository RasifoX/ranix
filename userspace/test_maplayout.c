/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A program's own regions, as Linux has them: the stack, the heap, the vDSO and
 * its data page are mappings /proc/self/maps names; the stack's grows with it,
 * right down to a PROT_NONE page but not to within a megabyte of memory that
 * can be touched; the heap can pass 1 GB and the vDSO is not in its way; a
 * debugger and a core dump see the vDSO; a large bss costs nothing until it is
 * touched, and reads as zeros again after MADV_DONTNEED. Prints FAIL lines,
 * then OK or FAIL. */
#define _GNU_SOURCE
#include <alloca.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define KB 1024UL
#define MB (1UL << 20)

static int fails;
static char big[64 * MB];

static void ok(int good, const char *what)
{
	if (good) return;
	printf("FAIL %s\n", what);
	fails++;
}

/* the region /proc/self/maps calls name; 0 if none */
static int region(const char *name, unsigned long *lo, unsigned long *hi, char *perms)
{
	char line[256], tail[32];
	int found = 0;
	snprintf(tail, sizeof tail, " %s\n", name);
	FILE *f = fopen("/proc/self/maps", "r");
	while (f && !found && fgets(line, sizeof line, f)) {
		size_t n = strlen(line), t = strlen(tail);
		if (n > t && !strcmp(line + n - t, tail)) found = sscanf(line, "%lx-%lx %7s", lo, hi, perms) == 3;
	}
	if (f) fclose(f);
	return found;
}

static __attribute__((noinline)) char touch_below(size_t n)
{
	volatile char *p = alloca(n);
	p[0] = 1;
	return p[0];
}

/* the first byte of the stack page n bytes under the stack's region, touched */
static int grows_to(unsigned long lo, size_t n)
{
	volatile char *p = (volatile char *)(lo - n);
	pid_t kid = fork();
	if (!kid) {
		signal(SIGSEGV, SIG_DFL);
		/* move the stack pointer there first: some kernels ask that of a stack access */
		touch_below((size_t)((char *)__builtin_frame_address(0) - (char *)p) + 256);
		*p = 1;
		_exit(0);
	}
	int st = 0;
	waitpid(kid, &st, 0);
	return WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

static void stack(void)
{
	unsigned long lo = 0, hi = 0, lo2 = 0, hi2 = 0, here = (unsigned long)&lo;
	char pr[8] = "";
	ok(region("[stack]", &lo, &hi, pr) && !strncmp(pr, "rw", 2), "[stack] in maps");
	if (!hi) return;
	ok(here >= lo && here < hi && hi - lo <= 512 * KB, "it holds the stack pointer, and is small at the start");
	touch_below(2 * MB);
	ok(region("[stack]", &lo2, &hi2, pr) && hi2 == hi && lo2 < lo && here - lo2 >= 2 * MB, "and grows with the stack");

	/* under it: a page nobody can touch is a guard already */
	void *g = mmap((void *)(lo2 - 256 * KB), 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	ok(g == (void *)(lo2 - 256 * KB), "a page under the stack");
	ok(grows_to(lo2, 128 * KB), "it grows towards a PROT_NONE page");
	ok(!grows_to(lo2, 256 * KB), "not into it");
	mprotect(g, 4096, PROT_READ | PROT_WRITE);
	ok(!grows_to(lo2, 128 * KB), "not to within 1 MB of memory that can be touched");
	munmap(g, 4096);
	ok(grows_to(lo2, 256 * KB), "with that gone it does");
}

/* in a child: f of the region [at, at + len), 1 if it went as it should */
static void in_child(int (*f)(char *, size_t), unsigned long at, size_t len, const char *what)
{
	int st = 0;
	pid_t kid = fork();
	if (!kid) _exit(f((char *)at, len) ? 0 : 1);
	waitpid(kid, &st, 0);
	ok(WIFEXITED(st) && WEXITSTATUS(st) == 0, what);
}

static int clock_ok(void)
{
	struct timespec t;
	return clock_gettime(CLOCK_MONOTONIC, &t) == 0;
}

/* the ELF header's first byte is 0x7f; nothing runs from there */
static int vdso_write(char *v, size_t len)
{
	if (mprotect(v, len, PROT_READ | PROT_WRITE | PROT_EXEC)) return 0;
	v[0] = 1;
	return v[0] == 1 && clock_ok();
}

static int vdso_back(char *v, size_t len)
{
	int prot = PROT_READ | ((unsigned long)v == getauxval(AT_SYSINFO_EHDR) ? PROT_EXEC : 0);
	return !mprotect(v, len, PROT_NONE) && !mprotect(v, len, prot) && clock_ok();
}

static int put(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	ssize_t r = fd < 0 ? -1 : write(fd, s, strlen(s));
	if (fd >= 0) close(fd);
	return r < 0 ? -1 : 0;
}

/* a debugger reads the vDSO and sets a breakpoint in it, for that process alone */
static void debugger(unsigned long at)
{
	int st = 0;
	pid_t kid = fork();
	if (!kid) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		_exit(!clock_ok());
	}
	waitpid(kid, &st, 0);
	long w = ptrace(PTRACE_PEEKDATA, kid, at, 0);
	ok(!memcmp(&w, "\x7f" "ELF", 4), "a debugger reads the vDSO");
	errno = 0;
	ok(ptrace(PTRACE_PEEKDATA, kid, at - 4096, 0) == -1 && errno == EIO, "but not [vvar], the kernel's page");
	long trap = ~w;
	ok(!ptrace(PTRACE_POKEDATA, kid, at, trap) && ptrace(PTRACE_PEEKDATA, kid, at, 0) == trap &&
	   ((unsigned char *)at)[0] == 0x7f, "and writes the process's own copy");
	ptrace(PTRACE_CONT, kid, 0, 0);
	waitpid(kid, &st, 0);
	ok(WIFEXITED(st) && !WEXITSTATUS(st), "which runs on");
}

/* the vDSO is in a core dump, even one asked to hold nothing (coredump_filter 0) */
static void core(unsigned long at)
{
	char pat[256] = "", dir[] = "/tmp/maplayoutXXXXXX";
	int fd = open("/proc/sys/kernel/core_pattern", O_RDONLY), st = 0, there = 0;
	if (fd < 0 || read(fd, pat, sizeof pat - 1) < 0 || !mkdtemp(dir) || chdir(dir)) { ok(0, "a place for a core"); return; }
	close(fd);
	put("/proc/sys/kernel/core_pattern", "core");
	pid_t kid = fork();
	if (!kid) {
		struct rlimit big = { RLIM_INFINITY, RLIM_INFINITY };
		setrlimit(RLIMIT_CORE, &big);
		put("/proc/self/coredump_filter", "0");
		abort();
	}
	waitpid(kid, &st, 0);
	put("/proc/sys/kernel/core_pattern", pat);
	ElfW(Ehdr) h = { 0 };
	char name[32] = "core";
	if ((fd = open(name, O_RDONLY)) < 0) {   /* kernel.core_uses_pid */
		snprintf(name, sizeof name, "core.%d", (int)kid);
		fd = open(name, O_RDONLY);
	}
	ok(fd >= 0 && pread(fd, &h, sizeof h, 0) == sizeof h, "a core");
	for (int i = 0; i < h.e_phnum && !there; i++) {
		ElfW(Phdr) ph;
		char magic[4] = "";
		if (pread(fd, &ph, sizeof ph, (off_t)(h.e_phoff + (size_t)i * sizeof ph)) != sizeof ph) break;
		if (ph.p_type != PT_LOAD || ph.p_vaddr != at || ph.p_filesz != ph.p_memsz) continue;
		there = pread(fd, magic, 4, (off_t)ph.p_offset) == 4 && !memcmp(magic, "\x7f" "ELF", 4);
	}
	ok(there, "with the vDSO in it");
	if (fd >= 0) close(fd);
	unlink(name);
	if (!chdir("/")) rmdir(dir);
}

static void vdso(void)
{
	unsigned long lo = 0, hi = 0, vlo = 0, vhi = 0, at = getauxval(AT_SYSINFO_EHDR);
	char pr[8] = "";
	struct timespec t;
	if (!at) return;   /* no vDSO to see */
	ok(region("[vdso]", &lo, &hi, pr) && !strncmp(pr, "r-x", 3) && lo == at, "[vdso] in maps, at AT_SYSINFO_EHDR");
	ok(region("[vvar]", &vlo, &vhi, pr) && !strncmp(pr, "r--", 3), "[vvar] in maps");
	if (!hi || !vhi) return;
	ok(mprotect((void *)vlo, 4096, PROT_READ | PROT_WRITE) == -1 && errno == EACCES, "[vvar] is never writable");
	ok(mmap((void *)lo, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0) == MAP_FAILED &&
	   errno == EEXIST, "the vDSO is a mapping: MAP_FIXED_NOREPLACE over it is EEXIST");
	ok(!clock_gettime(CLOCK_MONOTONIC, &t), "the clock");
	in_child(vdso_write, lo, hi - lo, "a program may write its own copy of the vDSO");
	in_child(vdso_back, lo, hi - lo, "the vDSO comes back after PROT_NONE");
	in_child(vdso_back, vlo, vhi - vlo, "[vvar] comes back after PROT_NONE");
	ok(((unsigned char *)lo)[0] == 0x7f, "what a child wrote to the vDSO stays the child's");
	debugger(lo);
	core(lo);
}

static void heap(void)
{
	unsigned long lo = 0, hi = 0;
	char pr[8] = "";
	struct timespec t;
	char *b = (char *)syscall(SYS_brk, 0), *cur = b;
	if ((unsigned long)b < 1UL << 30 && sizeof(long) == 8)   /* a program linked at a fixed low address */
		for (int i = 0; i < 6; i++) {   /* in steps: one request may not be more than there is memory */
			char *n = (char *)syscall(SYS_brk, cur + 256 * MB);
			ok(n == cur + 256 * MB, "the heap grows past 1 GB");
			if (n != cur + 256 * MB) break;
			cur = n;
			n[-1] = 1;
		}
	else ok((char *)syscall(SYS_brk, cur = b + MB) == b + MB, "the heap grows");
	cur[-1] = 1;
	ok(region("[heap]", &lo, &hi, pr) && lo <= (unsigned long)cur - 1 && hi >= (unsigned long)cur - 1, "[heap] in maps");
	/* everything between the heap's ends is the heap's: nothing of ours may be there */
	munmap((void *)(((unsigned long)b + 4095) & ~4095UL), (size_t)(cur - b) & ~4095UL);
	ok(!clock_gettime(CLOCK_REALTIME, &t) && t.tv_sec > 0, "the clock with the heap unmapped");
}

static void bss(void)
{
	long total = 0, res = 0;
	FILE *f = fopen("/proc/self/statm", "r");
	ok(f && fscanf(f, "%ld %ld", &total, &res) == 2, "statm");
	if (f) fclose(f);
	if (res * 4 >= 32 * 1024) { printf("FAIL a 64 MB bss nobody touched: %ld KB resident\n", res * 4); fails++; }
	char *p = (char *)(((uintptr_t)big + 32 * MB) & ~4095UL);
	ok(!p[0] && !p[4096], "bss reads as zeros");
	p[0] = 1;
	ok(!madvise(p, 4096, MADV_DONTNEED) && !p[0], "and again after MADV_DONTNEED");
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	bss();
	stack();
	vdso();
	heap();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
