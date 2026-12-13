/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A unix stream connection whose server end is closed only by its process
 * exiting (the fd still open at _exit, as a varlink worker that gives up)
 * reads end of file at the client, and epoll reports EPOLLIN|EPOLLRDHUP|
 * EPOLLHUP, as on Linux; the same after a request the server never read.
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

int main(void)
{
	int bad = 0;
	const char *path = "/tmp/unixexiteof.sock";
	unlink(path);
	int l = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, path);
	if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4)) { printf("FAIL listen: %s\nFAIL\n", strerror(errno)); return 1; }
	int c = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (connect(c, (struct sockaddr *)&a, sizeof a)) { printf("FAIL connect: %s\nFAIL\n", strerror(errno)); return 1; }
	if (write(c, "{\"method\":\"x\"}", 14) != 14) { printf("FAIL write\n"); bad = 1; }
	pid_t w = fork();
	if (w == 0) {   /* the worker: takes the connection, reads nothing, exits with it open */
		int s = accept4(l, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
		_exit(s < 0);
	}
	int st = 0;
	waitpid(w, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL the worker did not accept\n"); bad = 1; }
	int ep = epoll_create1(EPOLL_CLOEXEC);
	struct epoll_event ev = { .events = EPOLLIN | EPOLLRDHUP };
	epoll_ctl(ep, EPOLL_CTL_ADD, c, &ev);
	if (epoll_wait(ep, &ev, 1, 1000) != 1) { printf("FAIL no event after the worker exited\n"); bad = 1; }
	else if (!(ev.events & (EPOLLRDHUP | EPOLLHUP))) { printf("FAIL no hangup in events 0x%x\n", ev.events); bad = 1; }
	char b[8];
	ssize_t r = read(c, b, sizeof b);
	if (r != 0 && !(r < 0 && errno == ECONNRESET)) { printf("FAIL read after the worker exited: %zd %s\n", r, r < 0 ? strerror(errno) : ""); bad = 1; }
	unlink(path);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
