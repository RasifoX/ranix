/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A core dump reads the dying task's memory while a sibling thread may still
 * unmap and map it again. The dump must read pages through the kernel's own
 * view, as Linux's get_dump_page, and walk a copy of the mapping list, as its
 * dump_vma_snapshot: the task then dies by its signal with a core every round
 * and the machine stays up, however the sibling changes the space. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>

#define NPG    512
#define ROUNDS 150

static char *base;
static volatile int go;

/* half the pages gone, then back, over and over: each page of the region
 * leaves and comes back while the dump walks it */
static void *churn(void *arg)
{
	(void)arg;
	go = 1;
	for (;;) {
		for (int i = 0; i < NPG; i += 2) munmap(base + (size_t)i * 4096, 4096);
		for (int i = 0; i < NPG; i += 2) {
			char *p = mmap(base + (size_t)i * 4096, 4096, PROT_READ | PROT_WRITE,
			               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
			if (p != MAP_FAILED) p[0] = 0x5a;
		}
	}
	return NULL;
}

static void child(void)
{
	struct rlimit rl = { RLIM_INFINITY, RLIM_INFINITY };
	setrlimit(RLIMIT_CORE, &rl);
	if (chdir("/tmp") != 0) _exit(40);
	base = mmap(NULL, (size_t)NPG * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED) _exit(41);
	memset(base, 0xa5, (size_t)NPG * 4096);
	pthread_t t;
	if (pthread_create(&t, NULL, churn, NULL)) _exit(42);
	while (!go) ;
	usleep(2000);
	raise(SIGSEGV);
	_exit(43);
}

int main(void)
{
	int fails = 0, cores = 0;
	for (int r = 0; r < ROUNDS; r++) {
		pid_t pid = fork();
		if (pid < 0) { printf("FAIL fork\n"); fails++; break; }
		if (pid == 0) child();
		int st;
		if (waitpid(pid, &st, 0) != pid) { printf("FAIL waitpid round %d\n", r); fails++; break; }
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGSEGV) {
			printf("FAIL round %d status 0x%x\n", r, st); fails++; break;
		}
		if (WCOREDUMP(st)) cores++;
	}
	unlink("/tmp/core");
	if (!fails && cores != ROUNDS) { printf("FAIL cores %d of %d\n", cores, ROUNDS); fails++; }
	printf(fails ? "FAIL\n" : "OK\n");
	return 0;
}
