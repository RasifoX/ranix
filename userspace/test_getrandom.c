/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* getrandom() statistical sanity (not a crypto proof, but catches the old
 * splitmix-from-ticks regression): two reads differ, bytes are roughly uniform,
 * and reads from /dev/urandom also vary. Then what both give of a request: all of
 * it at any length, what fits where the memory ends, and whole pages when a signal
 * comes in the middle of a long one. */
#define _GNU_SOURCE
#include <signal.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/time.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/random.h>

static int filled(unsigned char *b, size_t n)
{
	ssize_t got = 0;
	while ((size_t)got < n) {
		ssize_t r = getrandom(b + got, n - got, 0);
		if (r < 0) return -1;
		got += r;
	}
	return 0;
}

static int urandom;
static ssize_t ask(int file, void *b, size_t n) { return file ? read(urandom, b, n) : getrandom(b, n, 0); }

/* every byte asked for is written, and none beside them: a byte that stays 0xa5 in
 * eight tries was not */
static int lengths(int file)
{
	static unsigned char b[9000];
	for (size_t n = 1; n < 8400; n += n < 200 ? 1 : 397) {
		size_t at = 1 + n % 64, still = n;
		unsigned char *seen = calloc(1, n);
		for (int t = 0; t < 8 && still; t++) {
			memset(b, 0xa5, sizeof(b));
			if (ask(file, b + at, n) != (ssize_t)n) return printf("fail %zu bytes, way %d\n", n, file), 1;
			if (b[at - 1] != 0xa5 || b[at + n] != 0xa5) return printf("fail beside %zu bytes, way %d\n", n, file), 1;
			for (size_t i = 0; i < n; i++) if (!seen[i] && b[at + i] != 0xa5) { seen[i] = 1; still--; }
		}
		free(seen);
		if (still) return printf("fail %zu of %zu bytes left out, way %d\n", still, n, file), 1;
	}
	return 0;
}

static int hole(int file)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *p = mmap(NULL, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED || munmap(p + 2 * pg, pg)) return printf("fail mmap\n"), 1;
	static const int before[] = { 1, 10, 31, 32, 33, 300, 4096, 5000 };
	for (unsigned i = 0; i < sizeof(before) / sizeof(before[0]); i++) {
		ssize_t r = ask(file, p + 2 * pg - before[i], (size_t)before[i] + 22);
		if (r != before[i]) return printf("fail %zd bytes, %d before the hole, way %d\n", r, before[i], file), 1;
	}
	errno = 0;
	if (ask(file, p + 2 * pg, 100) != -1 || errno != EFAULT) return printf("fail in the hole, way %d: %d\n", file, errno), 1;
	munmap(p, 2 * pg);
	return 0;
}

static volatile sig_atomic_t rang;
static void ring(int s) { (void)s; rang = 1; }

static int interrupted(int file)
{
	size_t n = (size_t)1 << 30;
	char *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	if (p == MAP_FAILED) return printf("fail mmap 1 GB\n"), 1;
	struct sigaction sa = { .sa_handler = ring, .sa_flags = SA_RESTART };
	struct itimerval t = { .it_value = { 0, 20000 } };
	sigaction(SIGALRM, &sa, NULL);
	rang = 0;
	setitimer(ITIMER_REAL, &t, NULL);
	ssize_t r = ask(file, p, n);
	munmap(p, n);
	if (r <= 0 || r == (ssize_t)n || r % sysconf(_SC_PAGESIZE) || !rang)
		return printf("fail a signal 20 ms into 1 GB gave %zd bytes, way %d\n", r, file), 1;
	return 0;
}

int main(void)
{
	unsigned char a[256], b[256];
	if (filled(a, sizeof(a)) || filled(b, sizeof(b))) { printf("fail getrandom\n"); return 0; }

	if (memcmp(a, b, sizeof(a)) == 0) { printf("fail identical\n"); return 0; }

	/* not all-zero / not constant */
	int allzero = 1, allsame = 1;
	for (size_t i = 0; i < sizeof(a); i++) {
		if (a[i]) allzero = 0;
		if (a[i] != a[0]) allsame = 0;
	}
	if (allzero || allsame) { printf("fail trivial\n"); return 0; }

	/* crude byte-value spread over 4096 samples: each of the 8 high-nibble-ish
	 * buckets should get a non-trivial share (splitmix-from-ticks clustered). */
	unsigned counts[8]; memset(counts, 0, sizeof(counts));
	unsigned char big[4096];
	if (filled(big, sizeof(big))) { printf("fail getrandom2\n"); return 0; }
	for (size_t i = 0; i < sizeof(big); i++) counts[big[i] >> 5]++;
	for (int i = 0; i < 8; i++)
		if (counts[i] < 256) { printf("fail bias bucket=%d n=%u\n", i, counts[i]); return 0; }

	/* GRND_NONBLOCK must not block and must succeed */
	unsigned char c[16];
	if (getrandom(c, sizeof(c), GRND_NONBLOCK) != (ssize_t)sizeof(c)) { printf("fail nonblock\n"); return 0; }

	/* /dev/urandom path varies too */
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		unsigned char u1[64], u2[64];
		if (read(fd, u1, sizeof(u1)) == (ssize_t)sizeof(u1) &&
		    read(fd, u2, sizeof(u2)) == (ssize_t)sizeof(u2) &&
		    memcmp(u1, u2, sizeof(u1)) == 0) { printf("fail urandom-same\n"); close(fd); return 0; }
		urandom = fd;
	}
	for (int file = 0; file <= (fd >= 0); file++)
		if (lengths(file) || hole(file) || interrupted(file)) return 0;

	printf("OK\n");
	return 0;
}
