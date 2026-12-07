// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Threads storing into one shared mapping of a fresh file, each its own part
 * of every page, all starting at once (as a linker writes its output): every
 * byte must reach the file. On ext2 with 4 KiB blocks a thread faulting a hole
 * mapped the new block's page before the allocating thread zeroed it, and the
 * zeroing wiped that thread's part (ranix.elf built on Casper with .multiboot2
 * zeroed). Read back with read() after the writer exits without unmapping,
 * after munmap, and after msync. argv[1]: a directory on the filesystem to
 * test; argv[2]: rounds (default 20). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PAGES 64
#define NT 8

static unsigned char *map;
static long pg;
static pthread_barrier_t bar;

static unsigned char val(long page, long t) { return (unsigned char)(1 + (page * NT + t) % 250); }

static void *writer(void *a)
{
	long t = (long)a;
	pthread_barrier_wait(&bar);
	for (long p = 0; p < PAGES; p++) memset(map + p * pg + t * (pg / NT), val(p, t), pg / NT);
	return NULL;
}

/* one round: a child maps, its threads store, it ends per how; the parts that
 * did not reach the file */
static int round_lost(const char *path, int how)
{
	pid_t c = fork();
	if (c == 0) {
		int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
		if (fd < 0 || ftruncate(fd, PAGES * pg)) _exit(2);
		map = mmap(NULL, PAGES * pg, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (map == MAP_FAILED) _exit(3);
		pthread_t th[NT];
		pthread_barrier_init(&bar, NULL, NT);
		for (long t = 0; t < NT; t++) pthread_create(&th[t], NULL, writer, (void *)t);
		for (int t = 0; t < NT; t++) pthread_join(th[t], NULL);
		if (how == 1) munmap(map, PAGES * pg);
		if (how == 2) msync(map, PAGES * pg, MS_SYNC);
		_exit(0);
	}
	int ws = 0;
	waitpid(c, &ws, 0);
	if (!WIFEXITED(ws) || WEXITSTATUS(ws)) return -1;
	unsigned char *b = malloc(PAGES * pg);
	int fd = open(path, O_RDONLY);
	long n = pread(fd, b, PAGES * pg, 0);
	close(fd);
	int lost = 0;
	for (long p = 0; p < PAGES; p++)
		for (long t = 0; t < NT; t++) {
			const unsigned char *q = b + p * pg + t * (pg / NT);
			for (long i = 0; i < pg / NT; i++)
				if (n < PAGES * pg || q[i] != val(p, t)) { lost++; break; }
		}
	free(b);
	unlink(path);
	return lost;
}

int main(int argc, char **argv)
{
	pg = sysconf(_SC_PAGESIZE);
	int rounds = argc > 2 ? atoi(argv[2]) : 20, fails = 0;
	char path[256];
	snprintf(path, sizeof path, "%s/mmapthreads.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	for (int how = 0; how < 3 && !fails; how++)
		for (int r = 0; r < rounds; r++) {
			int lost = round_lost(path, how);
			if (lost) {
				printf("FAIL round %d (%s): %d of %d parts did not reach the file\n", r,
				       how == 0 ? "exit" : how == 1 ? "munmap" : "msync", lost, PAGES * NT);
				fails++;
				break;
			}
		}
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
