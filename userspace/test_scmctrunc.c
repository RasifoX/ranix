/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* SCM_RIGHTS as Linux's scm_detach_fds: a received descriptor is installed
 * only when its number reaches the caller. With a control buffer the kernel
 * cannot write (read-only memory) the data still arrives, MSG_CTRUNC is set
 * and no new descriptor appears in the receiver's table; with room for one of
 * three, one is installed and MSG_CTRUNC set; with room for all, all three.
 * Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static int open_fds(void)
{
	int n = 0;
	for (int fd = 0; fd < 1024; fd++)
		if (fcntl(fd, F_GETFD) >= 0) n++;
	return n;
}

static void send3(int s, int a, int b, int c)
{
	char ctl[CMSG_SPACE(3 * sizeof(int))];
	memset(ctl, 0, sizeof ctl);
	struct iovec iv = { "x", 1 };
	struct msghdr m = { .msg_iov = &iv, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = sizeof ctl };
	struct cmsghdr *c0 = CMSG_FIRSTHDR(&m);
	c0->cmsg_level = SOL_SOCKET; c0->cmsg_type = SCM_RIGHTS; c0->cmsg_len = CMSG_LEN(3 * sizeof(int));
	int fds[3] = { a, b, c };
	memcpy(CMSG_DATA(c0), fds, sizeof fds);
	if (sendmsg(s, &m, 0) != 1) FAIL("sendmsg: %s", strerror(errno));
}

/* receive into ctl of len bytes; the new descriptors it says it gave (closed again) */
static int recv_into(int s, void *ctl, size_t len, int *flags, int *before, int *after)
{
	char d;
	struct iovec iv = { &d, 1 };
	struct msghdr m = { .msg_iov = &iv, .msg_iovlen = 1, .msg_control = ctl, .msg_controllen = len };
	*before = open_fds();
	ssize_t r = recvmsg(s, &m, 0);
	*after = open_fds();
	*flags = m.msg_flags;
	if (r != 1) { FAIL("recvmsg: %zd %s", r, strerror(errno)); return -1; }
	int got = 0;
	for (struct cmsghdr *c = m.msg_controllen ? CMSG_FIRSTHDR(&m) : NULL; c; c = CMSG_NXTHDR(&m, c))
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
			int n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
			for (int i = 0; i < n; i++) close(((int *)CMSG_DATA(c))[i]);
			got += n;
		}
	return got;
}

int main(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) { puts("FAIL socketpair"); return 1; }
	int a = open("/", O_RDONLY), b = dup(a), c = dup(a);
	char *ro = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	int fl, before, after;

	send3(sv[0], a, b, c);
	recv_into(sv[1], ro, 256, &fl, &before, &after);
	if (after != before) FAIL("unwritable control buffer: %d descriptors appeared that the caller never got", after - before);
	if (!(fl & MSG_CTRUNC)) FAIL("unwritable control buffer: no MSG_CTRUNC");

	char small[CMSG_LEN(sizeof(int))];   /* room for one int, not the aligned two */
	send3(sv[0], a, b, c);
	int got = recv_into(sv[1], small, sizeof small, &fl, &before, &after);
	if (got != 1) FAIL("room for one: got %d", got);
	if (!(fl & MSG_CTRUNC)) FAIL("room for one: no MSG_CTRUNC");

	char big[CMSG_SPACE(3 * sizeof(int))];
	send3(sv[0], a, b, c);
	got = recv_into(sv[1], big, sizeof big, &fl, &before, &after);
	if (got != 3) FAIL("room for three: got %d", got);
	if (fl & MSG_CTRUNC) FAIL("room for three: MSG_CTRUNC");
	if (fails) return 1;
	puts("OK");
	return 0;
}
