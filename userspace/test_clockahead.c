/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A clock read again and again by many threads never goes back, and never jumps:
 * each reading lies between the ones before and after it. The kernel gives user space
 * a new base for its clocks many times a second; a counter read just before that is
 * older than the base. Some of the readers map and unmap memory meanwhile, so that the
 * page with the base has to be looked up anew. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static const clockid_t clocks[] = { CLOCK_MONOTONIC, CLOCK_REALTIME, CLOCK_BOOTTIME };
static double secs = 2;
static long back, far_off, reads;
static int64_t worst;

static int64_t now(clockid_t c)
{
	struct timespec t;
	clock_gettime(c, &t);
	return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static void *reader(void *a)
{
	clockid_t c = clocks[(long)a % 3];
	int64_t begin = now(CLOCK_MONOTONIC), last = now(c), t;
	long n = 0, b = 0, f = 0;
	int64_t w = 0;
	do {
		for (int i = 0; i < 1000; i++, n++) {
			if ((long)a & 1 && !(i & 63)) {
				char *m = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				if (m != MAP_FAILED) { m[0] = 1; munmap(m, 65536); }
			}
			t = now(c);
			if (t < last) b++;
			if (llabs(t - last) > 10000000000LL) f++;   /* ten seconds: no wait for a CPU */
			if (llabs(t - last) > w) w = llabs(t - last);
			last = t;
		}
		t = now(CLOCK_MONOTONIC);
	} while (t - begin < secs * 1e9 && !f);
	__atomic_add_fetch(&back, b, __ATOMIC_RELAXED);
	__atomic_add_fetch(&far_off, f, __ATOMIC_RELAXED);
	__atomic_add_fetch(&reads, n, __ATOMIC_RELAXED);
	for (int64_t old = __atomic_load_n(&worst, __ATOMIC_RELAXED); w > old && !__atomic_compare_exchange_n(&worst, &old, w, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED); ) ;
	return NULL;
}

int main(int argc, char **argv)
{
	pthread_t t[64];
	int n = (int)sysconf(_SC_NPROCESSORS_ONLN) * 2;
	if (argc > 1 && atof(argv[1]) > 0) secs = atof(argv[1]);
	if (n > 64) n = 64;
	for (long i = 0; i < n; i++) if (pthread_create(&t[i], NULL, reader, (void *)i)) { puts("FAIL: no thread"); return 1; }
	for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
	printf("%ld readings by %d threads, %ld went back, %ld were seconds off, the widest step %lld ns\n", reads, n, back, far_off, (long long)worst);
	puts(back || far_off ? "FAIL" : "OK");
	return back || far_off ? 1 : 0;
}
