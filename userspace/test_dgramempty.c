/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * recvmsg with no iovec on an empty unix datagram socket, MSG_DONTWAIT:
 * EAGAIN, as on Linux, not 0. systemd up to v252 keeps a service's network
 * namespace in such a socketpair and peeks it this way; a 0 read as "a
 * message without the descriptor" and failed PrivateNetwork= units with EIO.
 * A descriptor sent with no data comes back the same way.
 * FAIL lines, then OK or FAIL. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

int main(void)
{
	int bad = 0, sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, sv)) { printf("FAIL socketpair\nFAIL\n"); return 1; }
	union { struct cmsghdr h; char b[CMSG_SPACE(sizeof(int))]; } u;
	struct msghdr m = { .msg_control = &u, .msg_controllen = sizeof u };
	ssize_t r = recvmsg(sv[0], &m, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	if (r != -1 || errno != EAGAIN) { printf("FAIL empty recvmsg: %zd %s\n", r, r < 0 ? strerror(errno) : ""); bad = 1; }
	/* send_one_fd: the descriptor alone, no bytes */
	int fd = open("/", O_RDONLY | O_CLOEXEC);
	memset(&u, 0, sizeof u);
	struct msghdr s = { .msg_control = &u, .msg_controllen = CMSG_SPACE(sizeof(int)) };
	struct cmsghdr *c = CMSG_FIRSTHDR(&s);
	c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(c), &fd, sizeof fd);
	if (sendmsg(sv[1], &s, MSG_DONTWAIT | MSG_NOSIGNAL) != 0) { printf("FAIL send fd: %s\n", strerror(errno)); bad = 1; }
	memset(&u, 0, sizeof u);
	struct msghdr m2 = { .msg_control = &u, .msg_controllen = sizeof u };
	r = recvmsg(sv[0], &m2, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
	struct cmsghdr *g = CMSG_FIRSTHDR(&m2);
	if (r != 0 || !g || g->cmsg_type != SCM_RIGHTS) { printf("FAIL fd back: %zd cmsg=%d\n", r, g ? g->cmsg_type : -1); bad = 1; }
	r = recvmsg(sv[0], &m, MSG_DONTWAIT);
	if (r != -1 || errno != EAGAIN) { printf("FAIL empty again: %zd\n", r); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
