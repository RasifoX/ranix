/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * An epoll fd is readable only while one of its watches has an event to
 * report, as Linux's ep_eventpoll_poll: empty, or with an edge-triggered
 * watch already reported, poll() says not ready; a new edge makes it ready,
 * and peeking with poll() does not use the edge up. sd-event over libmount's
 * epoll (systemd's PID 1) relies on it. FAIL lines, then OK or FAIL. */
#include <poll.h>
#include <stdio.h>
#include <sys/epoll.h>
#include <unistd.h>

static int ready(int fd)
{
	struct pollfd p = { .fd = fd, .events = POLLIN };
	return poll(&p, 1, 0) == 1 && (p.revents & POLLIN);
}

int main(void)
{
	int bad = 0, pv[2];
	if (pipe(pv)) { printf("FAIL pipe\nFAIL\n"); return 1; }
	int ep = epoll_create1(0);
	if (ready(ep)) { printf("FAIL an empty epoll fd polls readable\n"); bad = 1; }
	struct epoll_event ev = { .events = EPOLLIN | EPOLLET };
	epoll_ctl(ep, EPOLL_CTL_ADD, pv[0], &ev);
	if (ready(ep)) { printf("FAIL readable with nothing to report\n"); bad = 1; }
	if (write(pv[1], "a", 1) != 1) { printf("FAIL write\n"); bad = 1; }
	if (!ready(ep)) { printf("FAIL not readable after data arrived\n"); bad = 1; }
	if (!ready(ep)) { printf("FAIL a poll used the edge up\n"); bad = 1; }
	struct epoll_event out;
	if (epoll_wait(ep, &out, 1, 0) != 1) { printf("FAIL epoll_wait missed the edge\n"); bad = 1; }
	if (ready(ep)) { printf("FAIL still readable after the edge was reported\n"); bad = 1; }
	int outer = epoll_create1(0);
	struct epoll_event ov = { .events = EPOLLIN };
	epoll_ctl(outer, EPOLL_CTL_ADD, ep, &ov);
	if (epoll_wait(outer, &out, 1, 0) != 0) { printf("FAIL a nested epoll fd reports with nothing new\n"); bad = 1; }
	if (write(pv[1], "b", 1) != 1) { printf("FAIL write\n"); bad = 1; }
	if (epoll_wait(outer, &out, 1, 0) != 1) { printf("FAIL a nested epoll fd misses a new edge\n"); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
