/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A child's memory is its parent's at one moment. A thread stores a number to page
 * after page, and after each to a page of its own that it always has at hand (last).
 * The main thread forks all the while. A child that finds n in last must find the
 * first n pages stored: a store seen without the one before it would be a memory
 * that never was. The pages are, in turn: a private file's, new memory read before
 * it is stored to, memory that is out on swap, and memory an older child holds too. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096
#define N 2048
static const char *const name[] = { "a private file", "new memory, read first", "from swap", "shared with an older child" };
static char *mem;
static volatile uint32_t *last;
static volatile int stop;
static int kind, fd;

static volatile uint32_t *at(int i) { return (volatile uint32_t *)(mem + (size_t)i * PG); }

static void *storer(void *arg)
{
	(void)arg;
	while (!stop) {
		*last = 0;
		if (kind == 0) mmap(mem, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED, fd, 0);
		else mmap(mem, N * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
		pid_t old = 0;
		int hold[2] = { -1, -1 };
		if (kind >= 2) for (int i = 0; i < N; i++) *at(i) = 0;
		if (kind == 2) madvise(mem, N * PG, 21 /* PAGEOUT */);
		if (kind == 3 && pipe(hold) == 0 && !(old = fork())) {
			char c;
			close(hold[1]);
			(void)!read(hold[0], &c, 1);
			_exit(0);
		}
		for (int i = 0; i < N; i++) {
			if (kind != 0 && kind != 3) (void)*at(i);
			*at(i) = (uint32_t)i + 1;
			__asm__ volatile("" ::: "memory");
			*last = (uint32_t)i + 1;
		}
		*last = 0;
		if (hold[0] >= 0) { close(hold[0]); close(hold[1]); }
		if (old > 0) waitpid(old, NULL, 0);
	}
	return NULL;
}

/* 0: all there; 1: a store is missing; 2: there was nothing to see */
static int look(void)
{
	uint32_t n = *last;
	for (uint32_t i = 0; i < n; i++) if (*at((int)i) != i + 1) return 1;
	return n ? 0 : 2;
}

static int swap_on(void)
{
	static uint8_t h[PG];
	uint32_t v = 1, end = (64u << 20) / PG - 1;
	char l[256];
	int lines = 0;
	FILE *f = fopen("/proc/swaps", "r");
	while (f && fgets(l, sizeof l, f)) lines++;
	if (f) fclose(f);
	if (lines > 1) return 1;
	int d = open("/sys/block/zram0/disksize", O_WRONLY);
	if (d < 0) return 0;
	(void)!write(d, "64M", 3);
	close(d);
	memcpy(h + 1024, &v, 4);
	memcpy(h + 1028, &end, 4);
	memcpy(h + PG - 10, "SWAPSPACE2", 10);
	d = open("/dev/zram0", O_RDWR);
	if (d < 0) return 0;
	int ok = pwrite(d, h, PG, 0) == PG;
	close(d);
	return ok && syscall(SYS_swapon, "/dev/zram0", 0) == 0 ? 2 : 0;
}

int main(int argc, char **argv)
{
	int secs = argc > 1 && atoi(argv[1]) > 0 ? atoi(argv[1]) : 3, bad = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	fd = memfd_create("forkorder", 0);
	mem = mmap(NULL, N * PG, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	last = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (fd < 0 || ftruncate(fd, N * PG) || mem == MAP_FAILED || last == MAP_FAILED) { puts("FAIL: setup"); return 1; }
	int swap = swap_on();
	for (kind = 0; kind < 4; kind++) {
		if (kind == 2 && !swap) { puts("skip: no swap"); continue; }
		pthread_t t;
		long forks = 0, seen = 0, wrong = 0;
		stop = 0;
		pthread_create(&t, NULL, storer, NULL);
		for (time_t end = time(NULL) + secs; time(NULL) < end; ) {
			pid_t c = fork();
			if (c < 0) continue;
			if (!c) _exit(look());
			int st = 0;
			waitpid(c, &st, 0);
			forks++;
			if (WIFEXITED(st) && WEXITSTATUS(st) == 0) seen++;
			else if (!WIFEXITED(st) || WEXITSTATUS(st) != 2) wrong++;
		}
		stop = 1;
		pthread_join(t, NULL);
		printf("%s: %ld forks, %ld among the stores, %ld wrong\n", name[kind], forks, seen + wrong, wrong);
		if (wrong) bad = 1;
	}
	if (swap == 2) syscall(SYS_swapoff, "/dev/zram0");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
