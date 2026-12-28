/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Eight threads in the same kernel paths at once, one path after the other and then
 * all of them with a fork beside: how much each gets done. FAIL when one of them is
 * all but shut out, which is what an unfair or a lost lock looks like. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
static volatile int stop, mode; static unsigned long ops[64][8]; static int pfd[2]; static volatile int fut;
static void h(int s) { (void)s; }
static void one(int m)
{
	char c = 1;
	switch (m) {
	case 0: close(open("/tmp/a/b/f", O_RDONLY)); break;
	case 1: if (write(pfd[1], &c, 1) != 1 || read(pfd[0], &c, 1) != 1) abort(); break;
	case 2: { char *p = mmap(0, 65536, 3, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0); for (int i = 0; i < 65536; i += 4096) if (p[i]) abort(); else p[i] = 1; munmap(p, 65536); break; }
	case 3: syscall(SYS_futex, &fut, 129, 1, 0, 0, 0); sched_yield(); break;
	case 4: syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1); break;
	case 5: { struct stat st; stat("/tmp/a/b/f", &st); close(dup(1)); break; }
	}
}
static void *run(void *a) { long id = (long)a; unsigned long n = 0; int m = mode; while (!stop) { one(m == 6 ? (int)(n % 6) : m); n++; } ops[id][0] = n; return 0; }
int main(void)
{
	static const char *nm[] = { "open", "pipe", "mmap", "yield", "signal", "stat_dup", "mixed" };
	int bad = 0;
	mkdir("/tmp/a", 0755); mkdir("/tmp/a/b", 0755); close(open("/tmp/a/b/f", O_CREAT | O_RDWR, 0644));
	struct sigaction sa = { .sa_handler = h, .sa_flags = SA_RESTART }; sigaction(SIGUSR1, &sa, 0); if (pipe(pfd)) return 1;
	for (int m = 0; m < 7; m++) {
		pthread_t t[8]; stop = 0; mode = m;
		for (long i = 0; i < 8; i++) pthread_create(&t[i], 0, run, (void *)i);
		if (m == 6) for (int i = 0; i < 300; i++) { pid_t k = fork(); if (!k) _exit(0); waitpid(k, 0, 0); usleep(5000); } else usleep(1500000);
		stop = 1; unsigned long sum = 0, lo = ~0UL, hi = 0;
		for (int i = 0; i < 8; i++) { pthread_join(t[i], 0); unsigned long v = ops[i][0]; sum += v; if (v < lo) lo = v; if (v > hi) hi = v; }
		printf("%-9s %9lu low %8lu high %8lu\n", nm[m], sum, lo, hi); fflush(stdout);
		if (lo * 50 < hi || !lo) { puts("FAIL: one thread hardly ran"); bad = 1; }
	}
	puts(bad ? "FAIL" : "OK"); return bad;
}
