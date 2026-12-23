/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* sendmsg on a UNIX socket with control messages whose length cannot be: shorter
 * than their header, longer than the buffer, or so long that adding it to an
 * address wraps. Each is EINVAL, whatever the message's level, also when a good
 * one stands before it; nothing arrives, and the same socket still takes a right
 * one after. Prints OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/stat.h>

static int bad;

static void want(const char *kind, const char *what, long got, long is)
{
	if (got == is) return;
	printf("FAIL %s, %s: %ld, not %ld\n", kind, what, got, is);
	bad = 1;
}

/* sends one byte with control messages: a right one with fd first (if asked), then
 * one that says len of itself; 0 or -errno */
static long send_len(int s, int fd, int first, int level, size_t len, size_t room)
{
	union { struct cmsghdr h; char b[256]; } u;
	struct iovec v = { "x", 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b };
	size_t at = 0;
	memset(&u, 0, sizeof u);
	if (first) {
		u.h.cmsg_len = CMSG_LEN(sizeof fd);
		u.h.cmsg_level = SOL_SOCKET;
		u.h.cmsg_type = SCM_RIGHTS;
		memcpy(CMSG_DATA(&u.h), &fd, sizeof fd);
		at = CMSG_SPACE(sizeof fd);
	}
	struct cmsghdr *c = (void *)(u.b + at);
	c->cmsg_len = len;
	c->cmsg_level = level;
	c->cmsg_type = SCM_RIGHTS;
	memcpy(CMSG_DATA(c), &fd, sizeof fd);
	m.msg_controllen = at + room;
	return sendmsg(s, &m, 0) < 0 ? -errno : 0;
}

/* takes one message: the descriptor that came with it, -1 without one, -errno if none is there */
static long take(int s)
{
	union { struct cmsghdr h; char b[256]; } u;
	char x;
	int fd = -1;
	struct iovec v = { &x, 1 };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = u.b, .msg_controllen = sizeof u.b };
	if (recvmsg(s, &m, MSG_DONTWAIT) < 0) return -errno;
	struct cmsghdr *c = CMSG_FIRSTHDR(&m);
	if (c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) memcpy(&fd, CMSG_DATA(c), sizeof fd);
	return fd;
}

static void kind(const char *k, int type)
{
	size_t room = CMSG_SPACE(sizeof(int)), lens[] = {
		0, 1, sizeof(struct cmsghdr) - 1, room + 1, 4096, (size_t)-1, (size_t)-16, (size_t)-4096,
		((size_t)1 << 34) + CMSG_LEN(sizeof(int)), (size_t)1 << 63, ((size_t)1 << 63) + CMSG_LEN(sizeof(int)) };
	struct stat a, b;
	int s[2], fd = open("/dev/null", O_RDONLY);
	char what[80];
	if (fd < 0 || socketpair(AF_UNIX, type, 0, s)) { want(k, "a socket pair", errno, 0); return; }
	for (unsigned i = 0; i < sizeof lens / sizeof *lens; i++)
		for (int form = 0; form < 4; form++) {
			snprintf(what, sizeof what, "length %#zx, %s level%s", lens[i],
			         form & 2 ? "another" : "the socket", form & 1 ? ", after a right one" : "");
			want(k, what, send_len(s[0], fd, form & 1, form & 2 ? 41 : SOL_SOCKET, lens[i], room), -EINVAL);
			want(k, what, take(s[1]), -EAGAIN);
		}
	want(k, "a right one after them", send_len(s[0], fd, 0, SOL_SOCKET, CMSG_LEN(sizeof fd), room), 0);
	long got = take(s[1]);
	if (got < 0 || fstat((int)got, &a) || fstat(fd, &b) || a.st_rdev != b.st_rdev || a.st_ino != b.st_ino)
		want(k, "its descriptor", got, 0);
	/* the header alone: a message with no descriptors in it, which is no error */
	want(k, "no descriptor in it", send_len(s[0], fd, 0, SOL_SOCKET, CMSG_LEN(0), room), 0);
	want(k, "nothing with it", take(s[1]), -1);
	if (got >= 0) close((int)got);
	close(fd); close(s[0]); close(s[1]);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	kind("stream", SOCK_STREAM);
	kind("datagram", SOCK_DGRAM);
	kind("packets", SOCK_SEQPACKET);
	if (!bad) printf("OK\n");
	return bad;
}
