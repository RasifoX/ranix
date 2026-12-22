/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A SIGCONT left at SIG_DFL (or SIG_IGN) must not cut short a write that waits
 * for room. Linux drops such a SIGCONT when it is sent to a task that is not
 * stopped: it wakes nothing and leaves no signal pending, so a write blocked
 * on a full pty or a full pipe keeps waiting and returns the whole count once
 * the reader drains. systemd stops a service with SIGTERM then SIGCONT; a
 * daemon logging "Shutting down\n" to a busy terminal got a short write.
 * Checked on a pty slave and on a pipe. First failure or OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

static void nap(long ms)
{
	struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
	while (nanosleep(&ts, &ts) < 0 && errno == EINTR) { }
}

/* Fill wfd until it would block (it must be O_NONBLOCK), then make it blocking. */
static int fill(int wfd)
{
	static char big[4096];
	memset(big, 'x', sizeof(big));
	long total = 0;
	for (;;) {
		ssize_t r = write(wfd, big, sizeof(big));
		if (r > 0) { total += r; continue; }
		if (r < 0 && errno == EAGAIN) break;
		return -1;
	}
	for (;;) {
		ssize_t r = write(wfd, big, 1);
		if (r > 0) { total++; continue; }
		if (r < 0 && errno == EAGAIN) break;
		return -1;
	}
	int fl = fcntl(wfd, F_GETFL);
	if (fcntl(wfd, F_SETFL, fl & ~O_NONBLOCK) < 0) return -1;
	return total > 0 ? 0 : -1;
}

/* The child takes a few bytes so the parent's write gets part of its buffer
 * in and waits again, sends SIGCONT while it waits, then drains rfd until the
 * parent, its write done, kills it: no fixed time, which a slow machine
 * outlasts. */
static pid_t helper(int rfd)
{
	pid_t pp = getpid();
	pid_t c = fork();
	if (c != 0) return c;
	char few[5];
	nap(300);
	if (read(rfd, few, sizeof(few)) <= 0) _exit(1);
	nap(300);
	kill(pp, SIGCONT);
	nap(300);
	kill(pp, SIGCONT);
	nap(200);
	int fl = fcntl(rfd, F_GETFL);
	fcntl(rfd, F_SETFL, fl | O_NONBLOCK);
	char buf[4096];
	while (getppid() == pp) {
		while (read(rfd, buf, sizeof(buf)) > 0) { }
		nap(5);
	}
	_exit(0);
}

/* A pty write of a log line; a pipe write larger than PIPE_BUF, which may go
 * in by parts (a smaller one waits for room for all of it). */
static int one(const char *what, int wfd, int rfd, int ign, const char *msg, size_t len)
{
	signal(SIGCONT, ign ? SIG_IGN : SIG_DFL);
	if (fill(wfd) < 0) { printf("FAIL %s: fill: %s\n", what, strerror(errno)); return 1; }
	pid_t c = helper(rfd);
	if (c < 0) { printf("FAIL %s: fork\n", what); return 1; }
	errno = 0;
	ssize_t r = write(wfd, msg, len);
	int e = errno;
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	signal(SIGCONT, SIG_DFL);
	if (r != (ssize_t)len) {
		printf("FAIL %s%s: write returned %zd (errno %d), want %zu\n",
		       what, ign ? " SIG_IGN" : " SIG_DFL", r, e, len);
		return 1;
	}
	return 0;
}

int main(void)
{
	static char big[8192];
	memset(big, 'y', sizeof(big));
	alarm(20);
	for (int ign = 0; ign < 2; ign++) {
		int m = posix_openpt(O_RDWR | O_NOCTTY);
		if (m < 0 || grantpt(m) < 0 || unlockpt(m) < 0) { printf("FAIL openpt\n"); return 1; }
		int s = open(ptsname(m), O_RDWR | O_NOCTTY | O_NONBLOCK);
		if (s < 0) { printf("FAIL open slave\n"); return 1; }
		if (one("pty", s, m, ign, "Shutting down\n", 14)) return 1;
		close(s); close(m);

		int p[2];
		if (pipe2(p, O_NONBLOCK) < 0) { printf("FAIL pipe\n"); return 1; }
		if (one("pipe", p[1], p[0], ign, big, sizeof(big))) return 1;
		close(p[0]); close(p[1]);
	}
	printf("OK\n");
	return 0;
}
