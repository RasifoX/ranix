/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Threads write the same page of a private file mapping at once: the one that comes second
 * gives its page and its charge back, so the process is no larger afterwards. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define PAGES  256
#define ROUNDS 200
static char *map;
static int fd;
static pthread_barrier_t bar;

static long rss_kb(void)
{
	char s[4096] = {0};
	int f = open("/proc/self/status", O_RDONLY);
	if (f < 0 || read(f, s, sizeof(s) - 1) <= 0) { printf("FAIL: no status\n"); exit(1); }
	close(f);
	char *a = strstr(s, "VmRSS:");
	return a ? atol(a + 6) : -1;
}

static void *writer(void *a)
{
	long id = (long)a;
	for (int r = 0; r < ROUNDS; r++) {
		pthread_barrier_wait(&bar);
		for (int i = 0; i < PAGES; i++) {
			map[i * 4096L + id] = 1;
			if (!(i & 7)) pthread_barrier_wait(&bar);
		}
		pthread_barrier_wait(&bar);
		if (!id) {
			munmap(map, PAGES * 4096L);
			map = mmap(NULL, PAGES * 4096L, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
		}
		pthread_barrier_wait(&bar);
	}
	return NULL;
}

int main(void)
{
	char name[] = "/tmp/filerace.XXXXXX";
	pthread_t t[4];
	fd = mkstemp(name);
	if (fd < 0 || ftruncate(fd, PAGES * 4096L)) { printf("FAIL: file\n"); return 1; }
	unlink(name);
	map = mmap(NULL, PAGES * 4096L, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
	pthread_barrier_init(&bar, NULL, 4);
	long before = rss_kb();
	for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, writer, (void *)i);
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	long after = rss_kb();
	if (after - before > 8192) { printf("FAIL: %ld kB before, %ld kB after\n", before, after); return 1; }
	printf("OK\n");
	return 0;
}
