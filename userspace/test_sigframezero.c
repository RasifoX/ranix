/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A signal frame holds only what the kernel means to give: the interrupted
 * state, the mask, and siginfo when SA_SIGINFO asks for it. Every other byte
 * of it is zero or the user's own, never bytes the kernel left on its stack.
 * The handler runs on an alternate stack that the test fills with zeros first;
 * after each signal, no 8-byte word of that stack may hold a kernel address
 * (0xffff8... and up: user space never sees one there; the last 64 KB are small
 * negative numbers, such as the -72 glibc keeps in a register to reach errno). A handler without
 * SA_SIGINFO, then one with it, each after a few different system calls that
 * leave their own data on the kernel stack. First failure or OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

#define ALT (64 * 1024)
static uint64_t alt[ALT / 8] __attribute__((aligned(64)));
static volatile int got;

static void h(int s) { (void)s; got++; }
static void hi(int s, siginfo_t *i, void *u) { (void)s; (void)i; (void)u; got++; }

static void prime(int k)
{
	struct stat st; struct utsname u; char b[256];
	int fd;
	switch (k % 4) {
	case 0: stat("/proc/self/status", &st); break;
	case 1: uname(&u); break;
	case 2: fd = open("/proc/self/maps", O_RDONLY); if (fd >= 0) { (void)!read(fd, b, sizeof b); close(fd); } break;
	case 3: waitpid(-1, NULL, WNOHANG); break;
	}
}

static int scan(const char *how, int k)
{
	int bad = 0;
	for (size_t i = 0; i < ALT / 8; i++)
		if (alt[i] >= 0xffff800000000000ull && alt[i] < 0xffffffffffff0000ull) {
			if (bad++ < 4) printf("FAIL %s (round %d): frame word at +%zu holds %#llx, a kernel address\n",
			                      how, k, i * 8, (unsigned long long)alt[i]);
		}
	return bad;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	stack_t ss = { .ss_sp = alt, .ss_size = ALT, .ss_flags = 0 };
	if (sigaltstack(&ss, NULL)) { perror("FAIL sigaltstack"); return 1; }
	int bad = 0;
	for (int mode = 0; mode < 2; mode++) {
		struct sigaction sa;
		memset(&sa, 0, sizeof sa);
		if (mode) { sa.sa_sigaction = hi; sa.sa_flags = SA_ONSTACK | SA_SIGINFO; }
		else      { sa.sa_handler = h;    sa.sa_flags = SA_ONSTACK; }
		sigaction(SIGUSR1, &sa, NULL);
		for (int k = 0; k < 16; k++) {
			memset(alt, 0, sizeof alt);
			got = 0;
			prime(k);
			kill(getpid(), SIGUSR1);
			if (got != 1) { printf("FAIL signal not delivered (round %d)\n", k); return 1; }
			bad += scan(mode ? "SA_SIGINFO handler" : "plain handler", k);
		}
	}
	if (bad) { printf("FAIL %d kernel-address words in delivered signal frames\n", bad); return 1; }
	puts("OK");
	return 0;
}
