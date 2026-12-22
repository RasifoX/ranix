/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One open file, many who read, write or list it: each call has the position for
 * itself. Four processes read a file of 32-bit numbers by the one descriptor they
 * inherited: every number comes once. Four write numbered records by one descriptor,
 * without O_APPEND: none is over another. Four threads list one directory: each name
 * comes once. The same by processes and by threads. First failure or OK; on Linux as well. */
#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define WHO 4
#define N   40000
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static uint8_t *seen;      /* shared: how often each number came */
static int fd, vec;
static char dir[64];

static void count(uint32_t v) { if (v < N) __atomic_fetch_add(&seen[v], 1, __ATOMIC_RELAXED); }

static void *reader(void *a)
{
	(void)a;
	uint32_t b[4];
	struct iovec v[2] = { { b, 8 }, { b + 2, 8 } };
	ssize_t n;
	while ((n = vec ? readv(fd, v, 2) : read(fd, b, sizeof(b))) > 0)
		for (ssize_t i = 0; i < n / 4; i++) count(b[i]);
	return NULL;
}

static void *writer(void *a)
{
	uint32_t b[4], from = (uint32_t)(uintptr_t)a * (N / WHO);
	struct iovec v[2] = { { b, 4 }, { b + 1, 12 } };
	for (uint32_t i = 0; i < N / WHO; i += 4) {
		for (uint32_t k = 0; k < 4; k++) b[k] = from + i + k;
		CHECK((vec ? writev(fd, v, 2) : write(fd, b, sizeof(b))) == sizeof(b));
	}
	return NULL;
}

static void *lister(void *a)
{
	(void)a;
	char b[512] __attribute__((aligned(8)));
	long n;
	while ((n = syscall(SYS_getdents64, fd, b, sizeof(b))) > 0)
		for (long o = 0; o < n; ) {
			struct dirent64 *d = (struct dirent64 *)(b + o);
			if (d->d_name[0] == 'f') count((uint32_t)atoi(d->d_name + 1));
			o += d->d_reclen;
		}
	return NULL;
}

static void run(void *(*f)(void *), int threads)
{
	pthread_t t[WHO];
	for (uintptr_t i = 0; i < WHO; i++) {
		if (threads) { CHECK(!pthread_create(&t[i], NULL, f, (void *)i)); continue; }
		pid_t p = fork();
		CHECK(p >= 0);
		if (!p) { f((void *)i); _exit(0); }
	}
	for (int i = 0; i < WHO; i++) {
		int st = 0;
		if (threads) pthread_join(t[i], NULL);
		else CHECK(wait(&st) > 0 && st == 0);
	}
}

static void once(const char *what, int threads, int n)
{
	int lost = 0, more = 0;
	for (int i = 0; i < n; i++) { lost += !seen[i]; more += seen[i] > 1; }
	if (lost || more) {
		printf("FAIL %s, %s: of %d, %d never came and %d more than once\n", what, threads ? "threads" : "processes", n, lost, more);
		exit(1);
	}
	memset(seen, 0, N);
}

int main(void)
{
	alarm(100);
	seen = mmap(NULL, N, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	CHECK(seen != MAP_FAILED);
	snprintf(dir, sizeof(dir), "/tmp/sharedpos.%d", (int)getpid());
	CHECK(!mkdir(dir, 0700) && !chdir(dir));
	for (int threads = 0; threads < 2; threads++)
		for (vec = 0; vec < 2; vec++) {
			CHECK((fd = open("numbers", O_RDWR | O_CREAT | O_TRUNC, 0600)) >= 0);
			run(writer, threads);
			CHECK(lseek(fd, 0, SEEK_CUR) == N * 4L);
			CHECK(lseek(fd, 0, SEEK_SET) == 0);
			int all = fd;
			CHECK((fd = open("numbers", O_RDONLY)) >= 0);   /* by one: what the writers left */
			reader(NULL);
			once(vec ? "writev" : "write", threads, N);
			close(fd);
			fd = all;
			run(reader, threads);
			once(vec ? "readv" : "read", threads, N);
			close(fd);
		}
	unlink("numbers");
	char n[16];
	for (int i = 0; i < 1000; i++) { snprintf(n, sizeof(n), "f%d", i); CHECK((fd = open(n, O_CREAT | O_WRONLY, 0600)) >= 0); close(fd); }
	for (int threads = 0; threads < 2; threads++) {
		CHECK((fd = open(".", O_RDONLY | O_DIRECTORY)) >= 0);
		run(lister, threads);
		once("getdents64", threads, 1000);
		close(fd);
	}
	for (int i = 0; i < 1000; i++) { snprintf(n, sizeof(n), "f%d", i); unlink(n); }
	CHECK(!chdir("/") && !rmdir(dir));
	puts("OK");
	return 0;
}
