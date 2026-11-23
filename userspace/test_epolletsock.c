/* SPDX-License-Identifier: EUPL-1.2 */
/* Edge-triggered epoll on TCP sockets, as Linux has it (CPython's
 * test_epoll.test_control_and_wait): the first wait reports EPOLLOUT for both
 * ends, a second wait reports nothing even while other descriptors in the
 * system are busy, and data arriving reports EPOLLIN|EPOLLOUT once. Prints OK. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/epoll.h>

static int fail(const char *w) { printf("FAIL: %s\n", w); return 1; }

int main(void)
{
	int l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET };
	inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
	socklen_t al = sizeof a;
	if (l < 0 || bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 1) ||
	    getsockname(l, (struct sockaddr *)&a, &al)) return fail("listen");
	int c = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(c, (struct sockaddr *)&a, sizeof a)) return fail("connect");
	int s = accept(l, NULL, NULL);
	if (s < 0) return fail("accept");

	int ep = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN | EPOLLOUT | EPOLLET };
	ev.data.fd = c; epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev);
	ev.data.fd = s; epoll_ctl(ep, EPOLL_CTL_ADD, s, &ev);

	struct epoll_event out[4];
	int n = epoll_wait(ep, out, 4, 1000);
	if (n != 2) { printf("FAIL: first wait %d events, want 2\n", n); return 1; }
	for (int i = 0; i < n; i++)
		if (out[i].events != EPOLLOUT) { printf("FAIL: first wait events 0x%x\n", out[i].events); return 1; }

	/* other activity in the system must not look like an edge here */
	int p[2];
	if (pipe(p)) return fail("pipe");
	for (int i = 0; i < 20; i++) { char b; if (write(p[1], "x", 1) != 1 || read(p[0], &b, 1) != 1) return fail("pipe io"); }
	n = epoll_wait(ep, out, 4, 100);
	if (n != 0) { printf("FAIL: second wait reported %d events (fd %d events 0x%x)\n", n, out[0].data.fd, out[0].events); return 1; }

	if (send(c, "Hello!", 6, 0) != 6 || send(s, "world!!!", 8, 0) != 8) return fail("send");
	int got = 0, seen_c = 0, seen_s = 0;
	for (int t = 0; t < 20 && got < 2; t++) {
		n = epoll_wait(ep, out, 4, 1000);
		for (int i = 0; i < n; i++) {
			if (out[i].events != (EPOLLIN | EPOLLOUT)) { printf("FAIL: data events 0x%x\n", out[i].events); return 1; }
			if (out[i].data.fd == c) seen_c++; else seen_s++;
			got++;
		}
	}
	if (seen_c != 1 || seen_s != 1) { printf("FAIL: data edges c=%d s=%d\n", seen_c, seen_s); return 1; }
	printf("OK\n");
	return 0;
}
