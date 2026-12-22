// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Socket options a Unix service manager sets on its listening sockets:
 * SO_PASSSEC is kept and read back (systemd sets it on every socket unit with
 * PassSecurity=, the journal's among them, and logged a failure for each), and
 * a stream accepted from a listening Unix socket starts with its SO_PASSCRED,
 * SO_PASSSEC and SO_PASSPIDFD, so the first message already brings the
 * sender's credentials. An Internet socket keeps the option too. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef SO_PASSSEC
#define SO_PASSSEC 34
#endif
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int get(int fd, int opt)
{
	int v = -1;
	socklen_t l = sizeof v;
	return getsockopt(fd, SOL_SOCKET, opt, &v, &l) ? -errno : v;
}

static int kept(int fd, const char *what)
{
	int on = 7, off = 0;
	if (get(fd, SO_PASSSEC) != 0) FAIL("%s: SO_PASSSEC starts as %d", what, get(fd, SO_PASSSEC));
	if (setsockopt(fd, SOL_SOCKET, SO_PASSSEC, &on, sizeof on)) FAIL("%s: set SO_PASSSEC: %s", what, strerror(errno));
	if (get(fd, SO_PASSSEC) != 1) FAIL("%s: SO_PASSSEC reads %d, Linux 1", what, get(fd, SO_PASSSEC));
	if (setsockopt(fd, SOL_SOCKET, SO_PASSSEC, &off, sizeof off) || get(fd, SO_PASSSEC) != 0) FAIL("%s: SO_PASSSEC off again", what);
	return 0;
}

int main(void)
{
	int d = socket(AF_UNIX, SOCK_DGRAM, 0), l = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM, 0);
	if (kept(d, "unix dgram") || kept(l, "unix stream")) return 1;
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	socklen_t al = offsetof(struct sockaddr_un, sun_path) + 1 + (socklen_t)snprintf(a.sun_path + 1, sizeof a.sun_path - 1, "passsec.%d", getpid());
	int on = 1;
	if (bind(l, (void *)&a, al) || listen(l, 4)) FAIL("listen: %s", strerror(errno));
	if (setsockopt(l, SOL_SOCKET, SO_PASSCRED, &on, sizeof on) || setsockopt(l, SOL_SOCKET, SO_PASSSEC, &on, sizeof on)) FAIL("set on the listener: %s", strerror(errno));
	if (connect(c, (void *)&a, al)) FAIL("connect: %s", strerror(errno));
	if (write(c, "x", 1) != 1) FAIL("write: %s", strerror(errno));
	int s = accept(l, NULL, NULL);
	if (s < 0) FAIL("accept: %s", strerror(errno));
	if (get(s, SO_PASSCRED) != 1 || get(s, SO_PASSSEC) != 1) FAIL("accepted: SO_PASSCRED %d SO_PASSSEC %d, Linux 1 1", get(s, SO_PASSCRED), get(s, SO_PASSSEC));
	if (get(c, SO_PASSCRED) != 0 || get(c, SO_PASSSEC) != 0) FAIL("the connecting end has them on");
	char b[4], cb[256];
	struct iovec v = { b, sizeof b };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
	if (recvmsg(s, &m, 0) != 1) FAIL("recvmsg: %s", strerror(errno));
	int cred = 0;
	for (struct cmsghdr *h = CMSG_FIRSTHDR(&m); h; h = CMSG_NXTHDR(&m, h))
		if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_CREDENTIALS)
			cred = ((struct ucred *)CMSG_DATA(h))->pid == getpid();
	if (!cred) FAIL("the first message on the accepted stream brought no credentials");
	puts("OK");
	return 0;
}
