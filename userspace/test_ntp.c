// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* settimeofday and adjtimex, as Linux. Unprivileged (safe anywhere): a bad time
 * is EINVAL before EPERM, adjtimex rejects a bare ADJ_ADJTIME and a tick out of
 * range, reads without privilege. With "root" (Ranix only: it sets the clock):
 * settimeofday with only a timezone works (hwclock -s; Ranix said EFAULT), set
 * fields read back, STA_INS returns TIME_INS, and a leap second inserted at the
 * end of a UTC day repeats 23:59:59 (Ranix kept no status: LTP leapsec01 broke
 * after moving the clock and left it ~20 h off on Casper). OK. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <sys/timex.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "new_sysnr.h"

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int as_nobody(void)
{
	pid_t c = fork();
	if (c == 0) {
		if (getuid() == 0 && setuid(65534)) _exit(9);
		struct timeval bad = { 1, 1000000 };
		if (settimeofday(&bad, NULL) != -1 || errno != EINVAL) _exit(2);
		struct timex t = { .modes = ADJ_TICK, .tick = 1000 };
		if (adjtimex(&t) != -1 || errno != EPERM) _exit(3);
		memset(&t, 0, sizeof t);
		if (adjtimex(&t) < 0) _exit(4);                      /* reading needs nothing */
		t.modes = 0x8000;
		if (adjtimex(&t) != -1 || errno != EINVAL) _exit(5);  /* ADJ_ADJTIME without ADJ_OFFSET */
		_exit(0);
	}
	int st;
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 99;
}

static double real_now(void) { struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static double mono_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int as_root(void)
{
	struct timezone tz = { -180, 0 }, got;
	struct timeval tv;
	/* raw calls: musl's wrappers drop the timezone */
	if (syscall(SYS_settimeofday, NULL, &tz)) FAIL("settimeofday with only a timezone: errno %d", errno);
	if (syscall(SYS_gettimeofday, &tv, &got) || got.tz_minuteswest != -180) FAIL("timezone not kept (%d)", got.tz_minuteswest);
	tz.tz_minuteswest = 0;
	syscall(SYS_settimeofday, NULL, &tz);
	struct timex t = { .modes = ADJ_TICK, .tick = 8999 };
	if (adjtimex(&t) != -1 || errno != EINVAL) FAIL("tick 8999 accepted");
	t = (struct timex){ .modes = ADJ_TIMECONST | ADJ_MAXERROR | ADJ_ESTERROR, .constant = 5, .maxerror = 1234, .esterror = 77 };
	adjtimex(&t);
	memset(&t, 0, sizeof t);
	adjtimex(&t);
	if (t.constant != 5 || t.maxerror != 1234 || t.esterror != 77)
		FAIL("fields did not read back: constant %ld maxerror %ld esterror %ld", t.constant, t.maxerror, t.esterror);
	/* a leap second: 2 s before the end of the UTC day, STA_INS */
	double r0 = real_now(), m0 = mono_now();
	struct timespec to = { (time_t)r0 - (time_t)r0 % 86400 + 86400 - 2, 0 };
	if (clock_settime(CLOCK_REALTIME, &to)) FAIL("clock_settime: errno %d", errno);
	t = (struct timex){ .modes = ADJ_STATUS, .status = STA_INS };
	int s = adjtimex(&t);
	int ok = s == TIME_INS && (t.status & STA_INS);
	double r1 = real_now(), m1 = mono_now();
	struct timespec nap = { 3, 500000000 };
	nanosleep(&nap, NULL);
	double gained = (real_now() - r1) - (mono_now() - m1);
	t = (struct timex){ .modes = ADJ_STATUS, .status = 0 };
	memset(&t, 0, sizeof t);
	int after = adjtimex(&t);
	t = (struct timex){ .modes = ADJ_STATUS, .status = 0 };
	adjtimex(&t);
	/* back to the time it would be */
	double back = r0 + (mono_now() - m0);
	struct timespec bt = { (time_t)back, (long)((back - (time_t)back) * 1e9) };
	clock_settime(CLOCK_REALTIME, &bt);
	if (!ok) FAIL("STA_INS: state %d status %#x, want TIME_INS with STA_INS", s, t.status);
	if (gained > -0.9 || gained < -1.1) FAIL("leap second: realtime moved %.3f s against monotonic, want -1", gained);
	if (after != TIME_WAIT) FAIL("after the leap: state %d, want TIME_WAIT", after);
	return 0;
}

int main(int argc, char **argv)
{
	int e = as_nobody();
	if (e) { printf("FAIL unprivileged case %d\n", e); return 1; }
	if (argc > 1 && !strcmp(argv[1], "root") && as_root()) return 1;
	puts("OK");
	return 0;
}
