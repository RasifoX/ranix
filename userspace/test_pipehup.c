// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A pipe whose writers are gone: poll gives POLLHUP and POLLIN only while
 * data is left, as Linux's pipe_poll (Ranix gave POLLIN with every POLLHUP:
 * LTP poll03). The reader still finds its end: poll reports POLLHUP unasked,
 * epoll EPOLLHUP, select calls it readable, read returns 0. OK. */
#include <poll.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/select.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	int p[2];
	if (pipe(p)) FAIL("pipe");
	if (write(p[1], "ab", 2) != 2) FAIL("write");
	close(p[1]);
	struct pollfd q = { .fd = p[0], .events = POLLIN };
	if (poll(&q, 1, 0) != 1 || q.revents != (POLLIN | POLLHUP)) FAIL("with data left: revents %#x, want POLLIN|POLLHUP", q.revents);
	char b[4];
	if (read(p[0], b, sizeof b) != 2) FAIL("read the data");
	if (poll(&q, 1, 0) != 1 || q.revents != POLLHUP) FAIL("drained: revents %#x, want POLLHUP alone", q.revents);
	q.events = 0;
	if (poll(&q, 1, 0) != 1 || q.revents != POLLHUP) FAIL("events 0: revents %#x, want POLLHUP unasked", q.revents);
	int e = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN }, out;
	if (e < 0 || epoll_ctl(e, EPOLL_CTL_ADD, p[0], &ev)) FAIL("epoll setup");
	if (epoll_wait(e, &out, 1, 0) != 1 || out.events != EPOLLHUP) FAIL("epoll: %#x, want EPOLLHUP", out.events);
	fd_set r;
	FD_ZERO(&r);
	FD_SET(p[0], &r);
	struct timeval tv = { 0, 0 };
	if (select(p[0] + 1, &r, NULL, NULL, &tv) != 1 || !FD_ISSET(p[0], &r)) FAIL("select: not readable at the end");
	if (read(p[0], b, sizeof b) != 0) FAIL("read at the end is not 0");
	puts("OK");
	return 0;
}
