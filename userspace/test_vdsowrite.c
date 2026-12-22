/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The vDSO and vvar pages are one copy the kernel shares with every process,
 * so a process may never write them in place, as on Linux:
 *  - a plain store into the vDSO is SIGSEGV;
 *  - mprotect(PROT_WRITE) on the vDSO does not make the shared page writable
 *    (a later store is SIGSEGV or lands in a private copy);
 *  - mprotect(PROT_WRITE) on the vvar page is EACCES;
 *  - PTRACE_POKEDATA into a tracee's vDSO changes only the tracee's own copy,
 *    and its vvar page is refused to a debugger, reads too (EIO).
 * Each case checks the parent's own view of the page afterwards: one process
 * writing must never change what another process sees. A child that did
 * manage to write puts the old byte back, so the machine keeps working. */
#define _GNU_SOURCE
#include <errno.h>
#include <elf.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096UL
static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static sigjmp_buf jb;
static void on_segv(int s) { (void)s; siglongjmp(jb, 1); }

/* A byte of the vDSO's last page past the image (zero), the place to probe. */
static volatile uint8_t *probe_byte(uintptr_t base)
{
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)base;
	uintptr_t end = 0;
	for (int i = 0; i < eh->e_phnum; i++) {
		const Elf64_Phdr *ph = (const Elf64_Phdr *)(base + eh->e_phoff + (uintptr_t)i * eh->e_phentsize);
		if (ph->p_type != PT_LOAD) continue;
		uintptr_t e = ph->p_vaddr + ph->p_memsz;
		if (e > end) end = e;
	}
	uintptr_t last = base + ((end + PG - 1) & ~(PG - 1)) - 1;
	for (uintptr_t a = last; a > base + end; a--)
		if (*(volatile uint8_t *)a == 0) return (volatile uint8_t *)a;
	return NULL;
}

/* child: try to store 0x5A at b (after mprotect when mp); report through the
 * pipe whether the store went through, wait for the parent's look, restore */
static void store_child(volatile uint8_t *b, int mp, int wfd, int rfd)
{
	struct sigaction sa; memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_segv; sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL);
	volatile char st = 'S';   /* kept across the siglongjmp */
	if (mp) {
		uintptr_t pg = (uintptr_t)b & ~(PG - 1);
		if (mprotect((void *)pg, PG, PROT_READ | PROT_WRITE | PROT_EXEC) != 0) st = 'M';
	}
	if (st == 'S' && sigsetjmp(jb, 1) == 0) {
		*b = 0x5A;
		st = 'W';
	}
	char r = st;
	(void)!write(wfd, &r, 1);
	char c; (void)!read(rfd, &c, 1);
	if (r == 'W') *b = 0;
	_exit(0);
}

static void store_case(const char *name, volatile uint8_t *b, int mp)
{
	int a[2], z[2];
	if (pipe(a) || pipe(z)) { FAIL("%s pipe", name); return; }
	pid_t c = fork();
	if (c == 0) { close(a[0]); close(z[1]); store_child(b, mp, a[1], z[0]); }
	close(a[1]); close(z[0]);
	char st = 0;
	(void)!read(a[0], &st, 1);
	uint8_t seen = *b;
	(void)!write(z[1], "x", 1);
	int ws; waitpid(c, &ws, 0);
	close(a[0]); close(z[1]);
	if (seen != 0) FAIL("%s: a store in one process changed the vDSO of another (0x%02x)", name, seen);
	if (!mp && st == 'W') FAIL("%s: a store into the read-only vDSO succeeded", name);
}

static void vvar_mprotect_case(uintptr_t vvar)
{
	pid_t c = fork();
	if (c == 0) {
		int r = mprotect((void *)vvar, PG, PROT_READ | PROT_WRITE);
		_exit(r == -1 && errno == EACCES ? 0 : r == 0 ? 1 : 2);
	}
	int ws; waitpid(c, &ws, 0);
	if (!WIFEXITED(ws) || WEXITSTATUS(ws) != 0)
		FAIL("mprotect(vvar, PROT_WRITE) is not EACCES (%d)", WIFEXITED(ws) ? WEXITSTATUS(ws) : -1);
}

static void ptrace_case(volatile uint8_t *b, uintptr_t vvar)
{
	pid_t c = fork();
	if (c == 0) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		_exit(0);
	}
	int ws; waitpid(c, &ws, 0);
	if (!WIFSTOPPED(ws)) { FAIL("ptrace: child not stopped"); return; }

	/* vDSO: the tracee's own copy changes, nobody else's */
	uintptr_t w = (uintptr_t)b & ~(uintptr_t)7, sh = ((uintptr_t)b - w) * 8;
	errno = 0;
	long old = ptrace(PTRACE_PEEKDATA, c, (void *)w, 0);
	if (errno) FAIL("ptrace: PEEKDATA vDSO errno %d", errno);
	long nw = (long)(((unsigned long)old & ~(0xFFUL << sh)) | (0x5AUL << sh));
	if (ptrace(PTRACE_POKEDATA, c, (void *)w, (void *)nw) != 0)
		FAIL("ptrace: POKEDATA into the vDSO refused (errno %d), a private copy expected", errno);
	else {
		errno = 0;
		long back = ptrace(PTRACE_PEEKDATA, c, (void *)w, 0);
		if (errno || back != nw) FAIL("ptrace: the tracee does not see its own vDSO write");
		if (*b != 0) {
			FAIL("ptrace: POKEDATA into one tracee changed the vDSO of another (0x%02x)", *b);
			ptrace(PTRACE_POKEDATA, c, (void *)w, (void *)old);
		}
	}

	/* vvar: the kernel's. The last word of the page holds no clock data, and is
	 * zero, so nothing changes if the write goes through. */
	uintptr_t vw = vvar + PG - 8;
	errno = 0;
	ptrace(PTRACE_PEEKDATA, c, (void *)vw, 0);
	if (errno != EIO) FAIL("ptrace: PEEKDATA of the vvar page: errno %d, want EIO", errno);
	errno = 0;
	if (ptrace(PTRACE_POKEDATA, c, (void *)vw, 0) == 0 || errno != EIO)
		FAIL("ptrace: POKEDATA into the vvar page: errno %d, want EIO", errno);

	kill(c, SIGKILL);
	waitpid(c, &ws, 0);
}

int main(void)
{
	uintptr_t base = getauxval(AT_SYSINFO_EHDR);
	if (!base) { printf("FAIL no AT_SYSINFO_EHDR\n"); return 0; }
	uintptr_t vvar = base - PG;
	volatile uint8_t *b = probe_byte(base);
	if (!b) { printf("FAIL no free byte in the vDSO's last page\n"); return 0; }
	setvbuf(stdout, NULL, _IONBF, 0);

	store_case("store", b, 0);
	store_case("mprotect+store", b, 1);
	vvar_mprotect_case(vvar);
	ptrace_case(b, vvar);

	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) FAIL("clock_gettime after the checks");
	printf(fails ? "FAIL\n" : "OK\n");
	return 0;
}
