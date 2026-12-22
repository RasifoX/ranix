// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* AT_CLKTCK is the unit of times() and of /proc/<pid>/stat's CPU times: a C
 * library's sysconf(_SC_CLK_TCK) is this value, and ps and top divide by it.
 * Ranix said 1000 while it counted in 100 a second, so they read CPU times ten
 * times too small (musl does not ask and hid it). OK. */
#include <stdio.h>
#include <sys/auxv.h>
#include <sys/times.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static double mono(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

int main(void)
{
	unsigned long hz = getauxval(AT_CLKTCK);
	if (hz != 100) FAIL("AT_CLKTCK %lu, want 100", hz);
	struct tms m;
	double t0 = mono();
	clock_t c0 = times(&m);
	usleep(1000000);
	clock_t c1 = times(&m);
	double want = (mono() - t0) * (double)hz, got = (double)(c1 - c0);
	if (got < want - 3 || got > want + 3) FAIL("times() moved %.0f ticks, the clock %.1f", got, want);
	puts("OK");
	return 0;
}
