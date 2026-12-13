/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Receive timestamps, as Linux: SO_TIMESTAMP, SO_TIMESTAMPNS and their _NEW
 * forms are set and read back on AF_UNIX and inet sockets, and recvmsg then
 * carries SCM_TIMESTAMP / SCM_TIMESTAMPNS (or the _NEW layouts) with the
 * CLOCK_REALTIME the message arrived at: on AF_UNIX datagrams (before
 * SCM_CREDENTIALS), UDP, UDPv6 and TCP, not on an AF_UNIX stream. A control
 * buffer too short for it gets MSG_CTRUNC. systemd-journald sets
 * SO_TIMESTAMP on its sockets and exits when that fails. Prints FAIL lines,
 * then OK or FAIL. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#define TS_OLD     29   /* SO_TIMESTAMP_OLD, SCM_TIMESTAMP_OLD */
#define TSNS_OLD   35
#define TS_NEW     63
#define TSNS_NEW   64

static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

static int gopt(int fd, int o)
{
	int v = -5;
	socklen_t l = sizeof v;
	return getsockopt(fd, SOL_SOCKET, o, &v, &l) < 0 ? -errno : v;
}

static void want_opts(const char *tag, int fd, int a, int b, int c, int d)
{
	int g[4] = { gopt(fd, TS_OLD), gopt(fd, TSNS_OLD), gopt(fd, TS_NEW), gopt(fd, TSNS_NEW) };
	if (g[0] != a || g[1] != b || g[2] != c || g[3] != d)
		FAIL("%s: getsockopt 29/35/63/64 = %d %d %d %d, want %d %d %d %d",
		     tag, g[0], g[1], g[2], g[3], a, b, c, d);
}

static int64_t now_ns(void)
{
	struct timespec t;
	clock_gettime(CLOCK_REALTIME, &t);
	return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void tx(int fd)
{
	if (write(fd, "a", 1) != 1) FAIL("write: %s", strerror(errno));
}

struct got { int r, flags; size_t clen; char c[256]; };

/* one recvmsg of a 1-byte message with cl bytes of control (-1: none) */
static struct got rx(int fd, int cl)
{
	struct got g;
	char d[16];
	struct iovec io = { d, sizeof d };
	struct msghdr m;
	memset(&m, 0, sizeof m);
	memset(g.c, 0xee, sizeof g.c);
	m.msg_iov = &io; m.msg_iovlen = 1;
	m.msg_control = cl >= 0 ? g.c : NULL;
	m.msg_controllen = cl >= 0 ? (size_t)cl : 0;
	g.r = (int)recvmsg(fd, &m, 0);
	g.flags = m.msg_flags;
	g.clen = m.msg_controllen;
	return g;
}

/* the first control message must be a timestamp of this type, inside [t0, t1] */
static size_t want_ts(const char *tag, const struct got *g, int type, int64_t t0, int64_t t1)
{
	struct cmsghdr *h = (struct cmsghdr *)g->c;
	int ns = type == TSNS_OLD || type == TSNS_NEW, nw = type >= TS_NEW;
	size_t dl = nw ? 16 : 2 * sizeof(long);
	if (g->r != 1 || g->flags != 0) { FAIL("%s: r=%d flags=%#x", tag, g->r, g->flags); return 0; }
	if (g->clen < CMSG_SPACE(dl) || h->cmsg_level != SOL_SOCKET || h->cmsg_type != type ||
	    h->cmsg_len != CMSG_LEN(dl)) {
		FAIL("%s: control len %zu, cmsg len %zu level %d type %d, want type %d len %zu",
		     tag, g->clen, g->clen >= sizeof *h ? (size_t)h->cmsg_len : 0,
		     g->clen >= sizeof *h ? h->cmsg_level : -1, g->clen >= sizeof *h ? h->cmsg_type : -1,
		     type, (size_t)CMSG_LEN(dl));
		return 0;
	}
	int64_t sec, frac;
	if (nw) { int64_t v[2]; memcpy(v, CMSG_DATA(h), sizeof v); sec = v[0]; frac = v[1]; }
	else    { long v[2];    memcpy(v, CMSG_DATA(h), sizeof v); sec = v[0]; frac = v[1]; }
	int64_t t = sec * 1000000000 + (ns ? frac : frac * 1000);
	int64_t lo = ns ? t0 : t0 / 1000 * 1000;   /* a timeval drops the nanoseconds */
	if (frac < 0 || frac >= (ns ? 1000000000 : 1000000) || t < lo || t > t1)
		FAIL("%s: stamp %lld.%09lld (frac %lld) outside [%lld, %lld]", tag,
		     (long long)(t / 1000000000), (long long)(t % 1000000000), (long long)frac,
		     (long long)t0, (long long)t1);
	return CMSG_SPACE(dl);
}

static void unix_dgram(void)
{
	int p[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, p) < 0) { FAIL("socketpair dgram"); return; }
	want_opts("unix dgram default", p[1], 0, 0, 0, 0);
	if (setsockopt(p[1], SOL_SOCKET, TS_OLD, &(int){1}, 2) == 0 || errno != EINVAL)
		FAIL("SO_TIMESTAMP with a 2-byte value: want EINVAL");
	if (setsockopt(p[1], SOL_SOCKET, SO_TIMESTAMP, &(int){1}, sizeof(int)) < 0)
		FAIL("setsockopt SO_TIMESTAMP on AF_UNIX dgram: %s", strerror(errno));
	want_opts("after SO_TIMESTAMP", p[1], SO_TIMESTAMP == TS_OLD, 0, SO_TIMESTAMP == TS_NEW, 0);

	int64_t t0 = now_ns(); tx(p[0]);
	struct got g = rx(p[1], 256); int64_t t1 = now_ns();
	want_ts("unix dgram SCM_TIMESTAMP", &g, SO_TIMESTAMP, t0, t1);

	tx(p[0]); g = rx(p[1], -1);
	if (g.r != 1 || g.flags != MSG_CTRUNC || g.clen != 0)
		FAIL("no control buffer: r=%d flags=%#x clen=%zu, want MSG_CTRUNC", g.r, g.flags, g.clen);
	tx(p[0]); g = rx(p[1], (int)sizeof(struct cmsghdr) - 1);
	if (g.r != 1 || g.flags != MSG_CTRUNC || g.clen != 0)
		FAIL("control shorter than a header: flags=%#x clen=%zu, want MSG_CTRUNC 0", g.flags, g.clen);
	tx(p[0]); g = rx(p[1], (int)sizeof(struct cmsghdr) + 4);
	if (g.r != 1 || g.flags != MSG_CTRUNC || g.clen != sizeof(struct cmsghdr) + 4 ||
	    ((struct cmsghdr *)g.c)->cmsg_len != sizeof(struct cmsghdr) + 4)
		FAIL("short control: flags=%#x clen=%zu cmsg_len=%zu, want MSG_CTRUNC and a cut message",
		     g.flags, g.clen, (size_t)((struct cmsghdr *)g.c)->cmsg_len);

	/* with SO_PASSCRED: the timestamp first, then SCM_CREDENTIALS */
	setsockopt(p[1], SOL_SOCKET, SO_PASSCRED, &(int){1}, sizeof(int));
	t0 = now_ns(); tx(p[0]); g = rx(p[1], 256); t1 = now_ns();
	size_t off = want_ts("timestamp before credentials", &g, SO_TIMESTAMP, t0, t1);
	if (off) {
		struct cmsghdr *h = (struct cmsghdr *)(g.c + off);
		struct ucred uc;
		memcpy(&uc, CMSG_DATA(h), sizeof uc);
		if (g.clen != off + CMSG_SPACE(sizeof uc) || h->cmsg_type != SCM_CREDENTIALS ||
		    h->cmsg_len != CMSG_LEN(sizeof uc) || uc.pid != getpid())
			FAIL("credentials after the timestamp: clen %zu type %d pid %d", g.clen, h->cmsg_type, (int)uc.pid);
	}
	tx(p[0]); g = rx(p[1], (int)(CMSG_SPACE(2 * sizeof(long)) + 8));
	if (g.r != 1 || g.flags != MSG_CTRUNC || g.clen != CMSG_SPACE(2 * sizeof(long)))
		FAIL("room for the timestamp only: flags=%#x clen=%zu, want MSG_CTRUNC %zu",
		     g.flags, g.clen, (size_t)CMSG_SPACE(2 * sizeof(long)));
	setsockopt(p[1], SOL_SOCKET, SO_PASSCRED, &(int){0}, sizeof(int));

	setsockopt(p[1], SOL_SOCKET, TSNS_OLD, &(int){1}, sizeof(int));
	want_opts("after SO_TIMESTAMPNS_OLD", p[1], 0, 1, 0, 0);
	t0 = now_ns(); tx(p[0]); g = rx(p[1], 256); t1 = now_ns();
	want_ts("SCM_TIMESTAMPNS_OLD", &g, TSNS_OLD, t0, t1);

	setsockopt(p[1], SOL_SOCKET, TS_NEW, &(int){1}, sizeof(int));
	want_opts("after SO_TIMESTAMP_NEW", p[1], 0, 0, 1, 0);
	t0 = now_ns(); tx(p[0]); g = rx(p[1], 256); t1 = now_ns();
	want_ts("SCM_TIMESTAMP_NEW", &g, TS_NEW, t0, t1);

	setsockopt(p[1], SOL_SOCKET, TSNS_NEW, &(int){1}, sizeof(int));
	want_opts("after SO_TIMESTAMPNS_NEW", p[1], 0, 0, 1, 1);
	t0 = now_ns(); tx(p[0]); g = rx(p[1], 256); t1 = now_ns();
	want_ts("SCM_TIMESTAMPNS_NEW", &g, TSNS_NEW, t0, t1);

	setsockopt(p[1], SOL_SOCKET, TSNS_NEW, &(int){0}, sizeof(int));
	want_opts("after turning it off", p[1], 0, 0, 0, 0);
	tx(p[0]); g = rx(p[1], 256);
	if (g.r != 1 || g.flags != 0 || g.clen != 0) FAIL("off: flags=%#x clen=%zu", g.flags, g.clen);
	close(p[0]); close(p[1]);
}

/* an AF_UNIX stream takes the option but carries no timestamp (Linux) */
static void unix_stream(void)
{
	int p[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, p) < 0) { FAIL("socketpair stream"); return; }
	if (setsockopt(p[1], SOL_SOCKET, SO_TIMESTAMPNS, &(int){1}, sizeof(int)) < 0)
		FAIL("setsockopt SO_TIMESTAMPNS on AF_UNIX stream: %s", strerror(errno));
	want_opts("unix stream", p[1], 0, SO_TIMESTAMPNS == TSNS_OLD, 0, SO_TIMESTAMPNS == TSNS_NEW);
	tx(p[0]);
	struct got g = rx(p[1], 256);
	if (g.r != 1 || g.flags != 0 || g.clen != 0) FAIL("unix stream: flags=%#x clen=%zu, want none", g.flags, g.clen);
	close(p[0]); close(p[1]);
}

static void inet(int family, int type)
{
	const char *tag = type == SOCK_STREAM ? (family == AF_INET ? "tcp" : "tcp6") : (family == AF_INET ? "udp" : "udp6");
	struct sockaddr_storage ss;
	socklen_t al;
	memset(&ss, 0, sizeof ss);
	if (family == AF_INET) {
		struct sockaddr_in *a = (struct sockaddr_in *)&ss;
		a->sin_family = AF_INET; a->sin_addr.s_addr = htonl(INADDR_LOOPBACK); al = sizeof *a;
	} else {
		struct sockaddr_in6 *a = (struct sockaddr_in6 *)&ss;
		a->sin6_family = AF_INET6; a->sin6_addr = in6addr_loopback; al = sizeof *a;
	}
	int s = socket(family, type, 0), c = socket(family, type, 0);
	if (s < 0 || c < 0 || bind(s, (struct sockaddr *)&ss, al) < 0 ||
	    getsockname(s, (struct sockaddr *)&ss, &al) < 0) {
		FAIL("%s: socket/bind: %s", tag, strerror(errno)); return;
	}
	int r = s;
	if (type == SOCK_STREAM) {
		/* set on the listener: the accepted socket has it too */
		setsockopt(s, SOL_SOCKET, SO_TIMESTAMPNS, &(int){1}, sizeof(int));
		listen(s, 1);
		if (connect(c, (struct sockaddr *)&ss, al) < 0 || (r = accept(s, NULL, NULL)) < 0) {
			FAIL("%s: connect/accept: %s", tag, strerror(errno)); return;
		}
		want_opts("accepted socket", r, 0, SO_TIMESTAMPNS == TSNS_OLD, 0, SO_TIMESTAMPNS == TSNS_NEW);
	} else {
		if (setsockopt(s, SOL_SOCKET, SO_TIMESTAMPNS, &(int){1}, sizeof(int)) < 0)
			FAIL("%s: setsockopt: %s", tag, strerror(errno));
		connect(c, (struct sockaddr *)&ss, al);
	}
	int64_t t0 = now_ns();
	tx(c);
	struct got g = rx(r, 256);
	int64_t t1 = now_ns();
	char what[32];
	snprintf(what, sizeof what, "%s SCM_TIMESTAMPNS", tag);
	want_ts(what, &g, SO_TIMESTAMPNS, t0, t1);
	tx(c);
	g = rx(r, -1);
	if (g.r != 1 || g.flags != MSG_CTRUNC) FAIL("%s without control: flags=%#x, want MSG_CTRUNC", tag, g.flags);
	if (r != s) close(r);
	close(s); close(c);
}

int main(void)
{
	unix_dgram();
	unix_stream();
	inet(AF_INET, SOCK_DGRAM);
	inet(AF_INET6, SOCK_DGRAM);
	inet(AF_INET, SOCK_STREAM);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
