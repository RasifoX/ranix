// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A poller on a fresh pipe wakes when data comes. Pipes now notify poll and
 * epoll waiters only once something has polled them (pipe_notify): a pipe
 * nobody polls skips the walk over every poller in the system. The race is the
 * first look: a writer that wrote just as the first poll arrived must still
 * wake it. 300 rounds, each a new pipe: a child writes after 0-2 ms while the
 * parent sleeps in poll(POLLIN) or epoll_wait; every wait ends with the data,
 * none by its 3 s timeout. Also a blocking read woken by a write. OK. */
#define _GNU_SOURCE
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static long long now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000LL + t.tv_nsec / 1000000; }

static pid_t writer_after(int fd, int us)
{
	pid_t c = fork();
	if (c == 0) { if (us) usleep(us); if (write(fd, "x", 1) != 1) _exit(1); _exit(0); }
	return c;
}

int main(void)
{
	for (int i = 0; i < 300; i++) {
		int p[2];
		if (pipe(p)) FAIL("pipe");
		int how = i % 3;   /* poll, epoll, blocking read */
		pid_t c = writer_after(p[1], (i * 7) % 2000);
		long long t0 = now_ms();
		if (how == 0) {
			struct pollfd q = { .fd = p[0], .events = POLLIN };
			if (poll(&q, 1, 3000) != 1 || !(q.revents & POLLIN)) FAIL("round %d: poll did not see the write", i);
		} else if (how == 1) {
			int e = epoll_create1(0);
			struct epoll_event ev = { .events = EPOLLIN }, out;
			if (e < 0 || epoll_ctl(e, EPOLL_CTL_ADD, p[0], &ev)) FAIL("epoll setup");
			if (epoll_wait(e, &out, 1, 3000) != 1) FAIL("round %d: epoll_wait did not see the write", i);
			close(e);
		} else {
			char b;
			if (read(p[0], &b, 1) != 1) FAIL("round %d: read", i);
		}
		if (now_ms() - t0 > 1000) FAIL("round %d (%s): woke after %lld ms", i, how == 0 ? "poll" : how == 1 ? "epoll" : "read", now_ms() - t0);
		waitpid(c, NULL, 0);
		close(p[0]);
		close(p[1]);
	}
	puts("OK");
	return 0;
}
