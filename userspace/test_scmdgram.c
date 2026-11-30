// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A file descriptor passes (SCM_RIGHTS) in a datagram sent by name, as Linux:
 * sendmsg to a bound AF_UNIX datagram socket with rights delivers both, and
 * the receiver gets a working descriptor. Ranix passed files only to a peer:
 * EPIPE (LTP sendmsg01 "rights passing"). recv with nothing to give: MSG_OOB
 * on a TCP stream is EINVAL (no urgent data), MSG_ERRQUEUE on it EAGAIN (an
 * empty error queue); both read the data before (LTP recv01, recvmsg01).
 * Usage: test_scmdgram DIR. OK. */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	char file[256];
	snprintf(a.sun_path, sizeof a.sun_path, "%s/scm-dgram.sock", dir);
	snprintf(file, sizeof file, "%s/scm-dgram.txt", dir);
	unlink(a.sun_path);
	int f = open(file, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (f < 0 || write(f, "passed", 6) != 6) { puts("FAIL file"); return 1; }
	int srv = socket(AF_UNIX, SOCK_DGRAM, 0), cli = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (bind(srv, (void *)&a, sizeof a)) { puts("FAIL bind"); return 1; }

	char cb[CMSG_SPACE(sizeof(int))];
	memset(cb, 0, sizeof cb);
	struct iovec v = { "x", 1 };
	struct msghdr m = { .msg_name = &a, .msg_namelen = sizeof a, .msg_iov = &v, .msg_iovlen = 1,
	                    .msg_control = cb, .msg_controllen = sizeof cb };
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &f, sizeof f);
	if (sendmsg(cli, &m, 0) != 1) { printf("FAIL sendmsg rights by name: errno %d\n", errno); return 1; }

	char rb[4], rcb[CMSG_SPACE(sizeof(int))];
	struct iovec rv = { rb, sizeof rb };
	struct msghdr rm = { .msg_iov = &rv, .msg_iovlen = 1, .msg_control = rcb, .msg_controllen = sizeof rcb };
	if (recvmsg(srv, &rm, 0) != 1) { puts("FAIL recvmsg"); return 1; }
	struct cmsghdr *rc = CMSG_FIRSTHDR(&rm);
	if (!rc || rc->cmsg_type != SCM_RIGHTS) { puts("FAIL no rights received"); return 1; }
	int g;
	memcpy(&g, CMSG_DATA(rc), sizeof g);
	char got[8] = { 0 };
	if (pread(g, got, 6, 0) != 6 || strcmp(got, "passed")) { puts("FAIL the passed descriptor does not read the file"); return 1; }
	close(g); close(f); close(srv); close(cli);
	unlink(a.sun_path); unlink(file);

	int l = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in in = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t il = sizeof in;
	if (bind(l, (void *)&in, sizeof in) || listen(l, 1) || getsockname(l, (void *)&in, &il)) { puts("FAIL listen"); return 1; }
	int t = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(t, (void *)&in, sizeof in)) { puts("FAIL connect"); return 1; }
	int s = accept(l, NULL, NULL);
	if (send(t, "data", 4, 0) != 4) { puts("FAIL send"); return 1; }
	usleep(100000);
	char d[8];
	if (recv(s, d, sizeof d, MSG_OOB) != -1 || errno != EINVAL) { printf("FAIL recv MSG_OOB: errno %d, want EINVAL\n", errno); return 1; }
	if (recv(s, d, sizeof d, MSG_ERRQUEUE) != -1 || errno != EAGAIN) { printf("FAIL recv MSG_ERRQUEUE: errno %d, want EAGAIN\n", errno); return 1; }
	if (recv(s, d, sizeof d, 0) != 4) { puts("FAIL the data is not left for a plain recv"); return 1; }
	close(s); close(t); close(l);
	puts("OK");
	return 0;
}
