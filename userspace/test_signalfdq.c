/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* signalfd gives every queued signal with who sent it and its value, several to one read,
 * the lowest number first; and what it gave is no longer pending. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/signalfd.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); putchar('\n'); bad = 1; } } while (0)

int main(void)
{
	struct signalfd_siginfo in[8];
	sigset_t s, pend;
	sigemptyset(&s);
	sigaddset(&s, SIGUSR1); sigaddset(&s, SIGRTMIN); sigaddset(&s, SIGRTMIN + 1);
	sigprocmask(SIG_BLOCK, &s, 0);
	int fd = signalfd(-1, &s, SFD_NONBLOCK), me = getpid();
	CHECK(read(fd, in, sizeof in) == -1 && errno == EAGAIN, "a read with nothing there");
	for (int i = 1; i <= 3; i++) sigqueue(me, SIGRTMIN + 1, (union sigval){ .sival_int = 100 + i });
	sigqueue(me, SIGRTMIN, (union sigval){ .sival_int = 7 });
	kill(me, SIGUSR1); kill(me, SIGUSR1);   /* not queued twice */
	memset(in, 0xee, sizeof in);
	ssize_t n = read(fd, in, 3 * sizeof *in + 5);   /* room for three */
	CHECK(n == 3 * (ssize_t)sizeof *in, "three records: %zd bytes", n);
	CHECK(in[0].ssi_signo == SIGUSR1 && in[0].ssi_code == SI_USER, "first %u code %d", in[0].ssi_signo, in[0].ssi_code);
	CHECK((int)in[0].ssi_pid == me && in[0].ssi_uid == getuid(), "sender %u uid %u", in[0].ssi_pid, in[0].ssi_uid);
	CHECK((int)in[1].ssi_signo == SIGRTMIN && in[1].ssi_int == 7 && in[1].ssi_code == SI_QUEUE, "second %u value %d code %d", in[1].ssi_signo, in[1].ssi_int, in[1].ssi_code);
	CHECK((int)in[2].ssi_signo == SIGRTMIN + 1 && in[2].ssi_int == 101, "third %u value %d", in[2].ssi_signo, in[2].ssi_int);
	struct pollfd p = { fd, POLLIN, 0 };
	CHECK(poll(&p, 1, 0) == 1, "two are left: not readable");
	n = read(fd, in, sizeof in);
	CHECK(n == 2 * (ssize_t)sizeof *in, "the other two: %zd bytes", n);
	CHECK(in[0].ssi_int == 102 && in[1].ssi_int == 103, "in the order they were sent: %d %d", in[0].ssi_int, in[1].ssi_int);
	CHECK((int)in[1].ssi_pid == me, "sender %u", in[1].ssi_pid);
	CHECK(poll(&p, 1, 0) == 0, "nothing left: readable");
	sigpending(&pend);
	CHECK(!sigismember(&pend, SIGUSR1) && !sigismember(&pend, SIGRTMIN) && !sigismember(&pend, SIGRTMIN + 1), "still pending");
	CHECK(read(fd, in, sizeof *in - 1) == -1 && errno == EINVAL, "a buffer too small");
	puts(bad ? "FAIL" : "OK");
	return bad;
}
