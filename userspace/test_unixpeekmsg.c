/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * On a unix stream socket, recvfrom(MSG_PEEK) leaves the bytes queued and the
 * recvmsg() after it reads them, as on Linux, also with a large peek buffer
 * and SCM ancillary room. systemd 262's PID 1 peeks each varlink request
 * first; the request was gone by the time it read, so it never answered and
 * Arch's early tmpfiles waited for good. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void)
{
	int bad = 0, sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv)) { printf("FAIL socketpair\nFAIL\n"); return 1; }
	const char msg[] = "{\"method\":\"io.systemd.UserDatabase.GetGroupRecord\"}";
	if (send(sv[1], msg, sizeof msg, MSG_DONTWAIT | MSG_NOSIGNAL) != (ssize_t)sizeof msg) { printf("FAIL send\nFAIL\n"); return 1; }
	static char big[131080];
	ssize_t p = recvfrom(sv[0], big, sizeof big, MSG_PEEK | MSG_DONTWAIT, NULL, NULL);
	if (p != (ssize_t)sizeof msg || memcmp(big, msg, sizeof msg)) { printf("FAIL peek %zd\n", p); bad = 1; }
	ssize_t p2 = recvfrom(sv[0], big, sizeof big, MSG_PEEK | MSG_DONTWAIT, NULL, NULL);
	if (p2 != p) { printf("FAIL second peek %zd\n", p2); bad = 1; }
	union { struct cmsghdr h; char c[CMSG_SPACE(sizeof(int) * 16)]; } u;
	struct iovec v = { big, sizeof big };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = &u, .msg_controllen = sizeof u };
	ssize_t r = recvmsg(sv[0], &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (r != (ssize_t)sizeof msg || memcmp(big, msg, sizeof msg)) { printf("FAIL recvmsg after peek: %zd %s\n", r, r < 0 ? strerror(errno) : ""); bad = 1; }
	errno = 0;
	if (recv(sv[0], big, 16, MSG_DONTWAIT) != -1 || errno != EAGAIN) { printf("FAIL data left after the read\n"); bad = 1; }
	/* a datagram: peeked whole by recvmsg, then read */
	int dv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, dv)) { printf("FAIL dgram pair\n"); bad = 1; }
	else {
		send(dv[1], "abc", 3, 0);
		char b3[8];
		struct iovec v2 = { b3, sizeof b3 };
		struct msghdr m2 = { .msg_iov = &v2, .msg_iovlen = 1 };
		if (recvmsg(dv[0], &m2, MSG_PEEK | MSG_DONTWAIT) != 3 || memcmp(b3, "abc", 3)) { printf("FAIL dgram recvmsg peek\n"); bad = 1; }
		if (recv(dv[0], b3, sizeof b3, MSG_DONTWAIT) != 3) { printf("FAIL dgram gone after peek\n"); bad = 1; }
		errno = 0;
		if (recv(dv[0], b3, sizeof b3, MSG_DONTWAIT) != -1 || errno != EAGAIN) { printf("FAIL dgram read twice\n"); bad = 1; }
	}
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
