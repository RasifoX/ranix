/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Level-triggered epoll reports data that was already there: a socket added
 * with no events and then EPOLL_CTL_MOD to EPOLLIN is ready at once when bytes
 * were queued before either call, as on Linux. systemd's varlink servers add
 * a connection so (sd-event); a request that came first was never seen.
 * FAIL lines, then OK or FAIL. */
#include <stdio.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void)
{
	int bad = 0, sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, sv)) { printf("FAIL socketpair\nFAIL\n"); return 1; }
	if (write(sv[1], "req", 3) != 3) { printf("FAIL write\nFAIL\n"); return 1; }
	int ep = epoll_create1(0);
	struct epoll_event ev = { .events = 0, .data.u32 = 7 };
	if (epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev)) { printf("FAIL add\n"); bad = 1; }
	if (epoll_wait(ep, &ev, 1, 0) != 0) { printf("FAIL ready with no events asked\n"); bad = 1; }
	ev.events = EPOLLIN;
	if (epoll_ctl(ep, EPOLL_CTL_MOD, sv[0], &ev)) { printf("FAIL mod\n"); bad = 1; }
	struct epoll_event out;
	if (epoll_wait(ep, &out, 1, 100) != 1 || !(out.events & EPOLLIN) || out.data.u32 != 7) { printf("FAIL queued data not reported after MOD\n"); bad = 1; }
	/* the same through a fresh ADD with EPOLLIN */
	int ep2 = epoll_create1(0);
	struct epoll_event e2 = { .events = EPOLLIN };
	epoll_ctl(ep2, EPOLL_CTL_ADD, sv[0], &e2);
	if (epoll_wait(ep2, &out, 1, 100) != 1) { printf("FAIL queued data not reported after ADD\n"); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
