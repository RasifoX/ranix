/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* adjtimex and clock_adjtime read and write the caller's own struct timex and
 * not a byte past it (on a 32-bit arch it is 128 bytes; the 64-bit form is 208,
 * and musl tries clock_adjtime64 first). A read-only call is TIME_OK for any
 * user and reports tick 10000 (100 Hz, as Linux); clocks that cannot be steered
 * are EOPNOTSUPP, a clock that does not exist EINVAL. Prints FAIL lines, then
 * OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/timex.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

struct guarded { struct timex t; unsigned char guard[96]; };

static int guard_ok(const struct guarded *g)
{
	for (size_t i = 0; i < sizeof g->guard; i++) if (g->guard[i] != 0xA5) return 0;
	return 1;
}

static void prep(struct guarded *g)
{
	memset(g, 0, sizeof *g);
	memset(g->guard, 0xA5, sizeof g->guard);
}

int main(void)
{
	struct guarded g;

	prep(&g);
	int r = adjtimex(&g.t);
	/* the clock state: TIME_OK or, not synchronized (STA_UNSYNC), TIME_ERROR */
	CHECK(r >= TIME_OK && r <= TIME_ERROR, "adjtimex read: %d (%s)", r, strerror(errno));
	CHECK(guard_ok(&g), "adjtimex wrote past struct timex (%zu bytes)", sizeof g.t);
	CHECK(g.t.tick == 10000, "tick %ld, want 10000", (long)g.t.tick);

	prep(&g);
	r = clock_adjtime(CLOCK_REALTIME, &g.t);
	CHECK(r >= TIME_OK && r <= TIME_ERROR, "clock_adjtime(REALTIME) read: %d (%s)", r, strerror(errno));
	CHECK(guard_ok(&g), "clock_adjtime wrote past struct timex");

#ifdef SYS_adjtimex
	prep(&g);
	r = (int)syscall(SYS_adjtimex, &g.t);
	CHECK(r >= TIME_OK && r <= TIME_ERROR, "raw adjtimex: %d (%s)", r, strerror(errno));
	CHECK(guard_ok(&g), "raw adjtimex wrote past struct timex");
#endif

	prep(&g);
	errno = 0;
	r = clock_adjtime(CLOCK_MONOTONIC, &g.t);
	CHECK(r == -1 && errno == EOPNOTSUPP, "clock_adjtime(MONOTONIC): %d errno %d, want EOPNOTSUPP", r, errno);
	errno = 0;
	r = clock_adjtime(99, &g.t);
	CHECK(r == -1 && errno == EINVAL, "clock_adjtime(99): %d errno %d, want EINVAL", r, errno);

	/* an unprivileged user may read, not set */
	if (getuid() == 0 && fork() == 0) {
		if (setuid(1000) != 0) _exit(2);
		struct timex t = { .modes = ADJ_FREQUENCY, .freq = 0 };
		errno = 0;
		_exit(adjtimex(&t) == -1 && errno == EPERM ? 0 : 1);
	}
	int st = 0;
	if (getuid() == 0) { wait(&st); CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "a user set the frequency"); }

	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
