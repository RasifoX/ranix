/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_unixpollhup: a unix stream or seqpacket socket whose peer is gone, or
 * that never had one, polls POLLHUP, as on Linux (unix_poll). plymouth --wait
 * watches its connection for it to learn that plymouthd quit; without it the
 * boot waited in plymouth-quit-wait.service forever. A listening socket and a
 * connected one with a live peer are not hung up; a datagram socket never is.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

static short revents(int fd)
{
	struct pollfd p = { fd, POLLIN | POLLOUT | POLLRDHUP, 0 };
	return poll(&p, 1, 0) == 1 ? p.revents : 0;
}

int main(void)
{
	int sv[2];
	check("stream pair", socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
	check("live peer: no POLLHUP", !(revents(sv[0]) & POLLHUP));
	int ep = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN | EPOLLHUP | EPOLLRDHUP, .data.fd = sv[0] };
	check("epoll add", epoll_ctl(ep, EPOLL_CTL_ADD, sv[0], &ev) == 0);
	close(sv[1]);
	short r = revents(sv[0]);
	check("peer closed: POLLHUP", r & POLLHUP);
	check("peer closed: POLLIN and POLLRDHUP", (r & POLLIN) && (r & POLLRDHUP));
	struct epoll_event out;
	check("epoll says EPOLLHUP", epoll_wait(ep, &out, 1, 1000) == 1 && (out.events & EPOLLHUP));
	close(sv[0]);
	close(ep);

	check("seqpacket pair", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0);
	close(sv[1]);
	check("seqpacket peer closed: POLLHUP", revents(sv[0]) & POLLHUP);
	close(sv[0]);

	int u = socket(AF_UNIX, SOCK_STREAM, 0);
	check("never connected stream: POLLHUP", revents(u) & POLLHUP);
	struct sockaddr_un a;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	strcpy(a.sun_path + 1, "unixpollhup");
	socklen_t al = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen("unixpollhup"));
	check("bind", bind(u, (struct sockaddr *)&a, al) == 0);
	check("listen", listen(u, 4) == 0);
	check("listening: no POLLHUP", !(revents(u) & POLLHUP));
	close(u);

	check("dgram pair", socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0);
	close(sv[1]);
	check("dgram: no POLLHUP", !(revents(sv[0]) & POLLHUP));
	close(sv[0]);

	if (fails) return 1;
	printf("OK\n");
	return 0;
}
