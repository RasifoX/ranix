/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A second is the clock's second where timer interrupts are lost, as they are
 * when a host takes a virtual CPU away. A child keeps CPU 0 without interrupts
 * for nine tenths of the time (/dev/rescue). Meanwhile times() moves with the
 * clock, and a claim of 1 s ends after 1 s and lets in who waits for it. Both
 * were counted in interrupts: that second lasted nine. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/times.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

#define TEST_NOIRQ     0x5205   /* include/uapi/rescue.h; arg: hundredths of a second */
#define CLAIM_TAKE     0xC1A0   /* include/uapi/claim.h */
#define CLAIM_F_DETACH 0x2
#define CLAIM_F_WAIT   0x4
struct claim_req {
	char res[16]; char holder[32]; char purpose[80];
	uint32_t secs, flags; int32_t stop_pid; uint32_t slots; uint64_t id;
	char busy_holder[32]; char busy_purpose[80]; int64_t busy_until; uint64_t busy_id;
};

static double mono(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static int take(int fd, const char *holder, unsigned secs, unsigned flags)
{
	struct claim_req q = { .res = "test.losttick", .secs = secs, .flags = flags };
	strcpy(q.holder, holder);
	return ioctl(fd, CLAIM_TAKE, &q);
}

/* times() between two looks at the clock: whatever comes in between, the truth is within */
struct moment { double before, times, after; };
static struct moment moment(void)
{
	struct moment m;
	struct tms t;
	m.before = mono();
	m.times = (double)times(&t) / (double)sysconf(_SC_CLK_TCK);
	m.after = mono();
	return m;
}

int main(void)
{
	int rescue = open("/dev/rescue", O_RDWR), one = open("/dev/claim", O_RDWR), two = open("/dev/claim", O_RDWR);
	if (rescue < 0 || one < 0 || two < 0) FAIL("open: %s", strerror(errno));
	pid_t thief = fork();
	if (thief == 0) {
		cpu_set_t first;
		CPU_ZERO(&first);
		CPU_SET(0, &first);
		prctl(PR_SET_PDEATHSIG, SIGKILL);
		if (sched_setaffinity(0, sizeof first, &first)) _exit(1);
		while (!ioctl(rescue, TEST_NOIRQ, 9)) usleep(10000);
		_exit(errno == EOPNOTSUPP ? 0 : 1);
	}
	usleep(200000);
	struct moment a = moment();
	int r1 = take(one, "one", 1, CLAIM_F_DETACH), r2 = r1 ? r1 : take(two, "two", 5, CLAIM_F_WAIT), e = errno, st;
	struct moment b = moment();
	kill(thief, SIGKILL);
	waitpid(thief, &st, 0);
	if (WIFEXITED(st)) {
		if (WEXITSTATUS(st)) FAIL("CPU 0 without interrupts: the child ended with %#x", st);
		puts("OK");   /* no clock but the interrupts */
		return 0;
	}
	if (r1 || r2) FAIL("take: %s", strerror(e));
	double least = b.before - a.after, most = b.after - a.before, moved = b.times - a.times;
	if (moved < least - 0.02 || moved > most + 0.02) FAIL("times() moved %.2f s, the clock %.2f", moved, most);
	if (most < 1 || least > 4) FAIL("a claim of 1 s kept another waiting for %.2f s", most);
	puts("OK");
	return 0;
}
