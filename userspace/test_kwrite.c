/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A load or store from user mode to a kernel address is a SIGSEGV: a child
 * touches the direct map, kernel text and the first address above user
 * space, and must die by SIGSEGV each time.
 * x86_64. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static int dies(uintptr_t a, int write)
{
	pid_t c = fork();
	if (c == 0) {
		volatile uint64_t *p = (volatile uint64_t *)a;
		if (write) *p = 0x4141414141414141ULL; else (void)*p;
		_exit(0);   /* survived: the kernel let it through */
	}
	int st = 0;
	waitpid(c, &st, 0);
	return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV;
}

int main(void)
{
	int fails = 0;
	struct { uintptr_t a; const char *what; } t[] = {
		{ 0xFFFF800000001000UL, "the direct map" },
		{ 0xFFFF800000100000UL, "the direct map at 1 MB" },
		{ 0xFFFFFFFF80100000UL, "kernel text" },
		{ 0x0000800000000000UL, "the first address above user space" },
	};
	for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
		if (!dies(t[i].a, 1)) { printf("FAIL a user store to %s (%#lx) did not SIGSEGV\n", t[i].what, (unsigned long)t[i].a); fails++; }
		if (!dies(t[i].a, 0)) { printf("FAIL a user load from %s (%#lx) did not SIGSEGV\n", t[i].what, (unsigned long)t[i].a); fails++; }
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
