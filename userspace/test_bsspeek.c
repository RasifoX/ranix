/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A debugger reads and writes memory its program has not touched yet: a variable in
 * the bss, a fresh private mapping, the stack a little below the stack pointer. Linux
 * gives zeros and lets it write. By ptrace, /proc/PID/mem and process_vm_readv.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096UL
static char bss[64 * 4096];   /* nobody touches it before the debugger does */
static int fails;

static void ok(int good, const char *where, const char *what)
{
	if (good) return;
	printf("FAIL %s: %s: %s\n", where, what, strerror(errno));
	fails++;
}

static void look(pid_t kid, const char *where, uintptr_t at)
{
	long w, val = 0x1122334455667788L;
	errno = 0;
	w = ptrace(PTRACE_PEEKDATA, kid, at, 0);
	ok(!errno && w == 0, where, "PEEKDATA reads 0");
	char path[64];
	snprintf(path, sizeof path, "/proc/%d/mem", (int)kid);
	int fd = open(path, O_RDWR);
	w = -1;
	errno = 0;
	ok(fd >= 0 && pread(fd, &w, sizeof w, (off_t)(at + PG)) == sizeof w && w == 0, where, "/proc/PID/mem reads 0");
	struct iovec l = { &w, sizeof w }, r = { (void *)(at + 2 * PG), sizeof w };
	w = -1;
	errno = 0;
	ok(process_vm_readv(kid, &l, 1, &r, 1, 0) == sizeof w && w == 0, where, "process_vm_readv reads 0");
	errno = 0;
	ok(!ptrace(PTRACE_POKEDATA, kid, at + 3 * PG, val) && ptrace(PTRACE_PEEKDATA, kid, at + 3 * PG, 0) == val, where,
	   "POKEDATA writes");
	if (fd >= 0) close(fd);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	char *map = mmap(NULL, 16 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uintptr_t b = ((uintptr_t)bss + 8 * PG) & ~(PG - 1);
	int st = 0;
	pid_t kid = fork();
	if (!kid) {
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		_exit(*(volatile long *)(b + 3 * PG) == 0x1122334455667788L ? 0 : 1);
	}
	waitpid(kid, &st, 0);
	look(kid, "bss", b);
	look(kid, "mapping", (uintptr_t)map);
	ptrace(PTRACE_CONT, kid, 0, 0);
	waitpid(kid, &st, 0);
	ok(WIFEXITED(st) && !WEXITSTATUS(st), "bss", "the program sees what was written");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
