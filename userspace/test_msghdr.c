/* SPDX-License-Identifier: EUPL-1.2 */
/* struct msghdr / iovec / cmsghdr are read and written in the user's own
 * layout (28 bytes on o32, 56 on 64-bit): a two-piece recvmsg fills both
 * pieces, SCM_RIGHTS arrives with msg_controllen = CMSG_SPACE(int), and
 * nothing past the caller's struct msghdr is written. A netlink link dump
 * read with recvmsg returns the loopback device. Prints OK. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>

static int fail(const char *what) { printf("FAIL: %s\n", what); return 1; }

int main(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) < 0) return fail("socketpair");

	/* send "hello world" with an fd attached */
	char cbuf_out[CMSG_SPACE(sizeof(int))];
	memset(cbuf_out, 0, sizeof cbuf_out);
	struct iovec out = { "hello world", 11 };
	struct msghdr mo = { .msg_iov = &out, .msg_iovlen = 1,
	                     .msg_control = cbuf_out, .msg_controllen = sizeof cbuf_out };
	struct cmsghdr *c = CMSG_FIRSTHDR(&mo);
	c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof(int));
	int fd0 = 0;
	memcpy(CMSG_DATA(c), &fd0, sizeof fd0);
	if (sendmsg(sv[0], &mo, 0) != 11) return fail("sendmsg");

	/* receive into two pieces; a guard word sits right after the msghdr */
	struct { struct msghdr m; unsigned guard[8]; } in;
	memset(&in, 0, sizeof in);
	for (int i = 0; i < 8; i++) in.guard[i] = 0x5a5a5a5a;
	char a[5], b[16], cbuf[64];
	struct iovec iv[2] = { { a, 5 }, { b, sizeof b } };
	in.m.msg_iov = iv; in.m.msg_iovlen = 2;
	in.m.msg_control = cbuf; in.m.msg_controllen = sizeof cbuf;
	ssize_t n = recvmsg(sv[1], &in.m, 0);
	if (n != 11) { printf("FAIL: recvmsg returned %zd\n", n); return 1; }
	if (memcmp(a, "hello", 5) || memcmp(b, " world", 6)) return fail("iovec pieces");
	for (int i = 0; i < 8; i++) if (in.guard[i] != 0x5a5a5a5a) return fail("wrote past struct msghdr");
	if (in.m.msg_controllen != CMSG_SPACE(sizeof(int))) {
		printf("FAIL: msg_controllen %zu, want %zu\n", (size_t)in.m.msg_controllen, (size_t)CMSG_SPACE(sizeof(int)));
		return 1;
	}
	struct cmsghdr *r = CMSG_FIRSTHDR(&in.m);
	if (!r || r->cmsg_type != SCM_RIGHTS || r->cmsg_len != CMSG_LEN(sizeof(int))) return fail("SCM_RIGHTS header");

	/* rtnetlink: RTM_GETLINK dump through recvmsg */
	int nl = socket(AF_NETLINK, SOCK_RAW, NETLINK_ROUTE);
	if (nl < 0) return fail("netlink socket");
	struct { struct nlmsghdr h; struct rtgenmsg g; } req = {
		{ sizeof req, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, 1, 0 }, { AF_UNSPEC } };
	if (send(nl, &req, sizeof req, 0) != (ssize_t)sizeof req) return fail("netlink send");
	static char buf[16384];
	int links = 0, done = 0;
	while (!done) {
		struct sockaddr_nl from;
		struct iovec v = { buf, sizeof buf };
		struct msghdr m = { .msg_name = &from, .msg_namelen = sizeof from, .msg_iov = &v, .msg_iovlen = 1 };
		ssize_t k = recvmsg(nl, &m, 0);
		if (k <= 0) { printf("FAIL: netlink recvmsg returned %zd\n", k); return 1; }
		for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (size_t)k); h = NLMSG_NEXT(h, k)) {
			if (h->nlmsg_type == NLMSG_DONE) { done = 1; break; }
			if (h->nlmsg_type == RTM_NEWLINK) links++;
		}
	}
	if (links < 1) return fail("no links in the dump");
	printf("OK\n");
	return 0;
}
