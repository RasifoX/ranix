/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A file of huge pages read by one thread while others move its position and
 * its size: nothing is ever written to it, so every byte read is 0, and the
 * pool has all its pages again at the end. Root. Prints FAIL lines, then OK;
 * SKIP when the pool gives no pages. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HUGE (2UL << 20)
static int fd;
static volatile int stop;

static void *seeker(void *a) { (void)a; while (!stop) { lseek(fd, 0, SEEK_SET); lseek(fd, (off_t)(3 * HUGE - 4096), SEEK_SET); } return NULL; }
static void *sizer(void *a) { (void)a; while (!stop) { if (ftruncate(fd, 0) || ftruncate(fd, (off_t)(3 * HUGE))) usleep(100); } return NULL; }

static long pool(const char *name)
{
	char l[128];
	long v = -1;
	FILE *f = fopen("/proc/meminfo", "r");
	while (f && fgets(l, sizeof(l), f)) if (!strncmp(l, name, strlen(name))) v = atol(l + strlen(name));
	if (f) fclose(f);
	return v;
}

int main(void)
{
	FILE *f = fopen("/proc/sys/vm/nr_hugepages", "w");
	if (f) { fputs("4\n", f); fclose(f); }
	if (pool("HugePages_Free:") < 4 || (fd = memfd_create("hugeread", MFD_HUGETLB)) < 0) { puts("SKIP no huge pages"); return 0; }
	pid_t dirt = fork();                 /* other memory, so that freed pages do not stay 0 */
	if (dirt == 0) for (;;) {
		char *m = mmap(NULL, 4 * HUGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m != MAP_FAILED) { memset(m, 0xA7, 4 * HUGE); munmap(m, 4 * HUGE); }
	}
	pthread_t a, b;
	pthread_create(&a, NULL, seeker, NULL);
	pthread_create(&b, NULL, sizer, NULL);
	static unsigned char buf[65536], zero[65536];
	long reads = 0, bad = 0;
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	do {
		ssize_t n = read(fd, buf, sizeof(buf));
		reads++;
		if (n > 0 && memcmp(buf, zero, (size_t)n)) bad++;
		clock_gettime(CLOCK_MONOTONIC, &t);
	} while (t.tv_sec - t0.tv_sec < 6);
	stop = 1;
	pthread_join(a, NULL);
	pthread_join(b, NULL);
	kill(dirt, 9);
	waitpid(dirt, NULL, 0);
	close(fd);
	long left = pool("HugePages_Free:");
	f = fopen("/proc/sys/vm/nr_hugepages", "w");
	if (f) { fputs("0\n", f); fclose(f); }
	if (bad) printf("FAIL %ld of %ld reads had bytes nobody wrote\n", bad, reads);
	if (left != 4) printf("FAIL %ld of 4 pages back in the pool\n", left);
	if (!bad && left == 4) puts("OK");
	return bad || left != 4;
}
