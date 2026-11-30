// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* socket() takes only a protocol the type carries, as Linux, and says so before
 * any permission check: TCP as a datagram, UDP or ICMP as a stream, protocol 99
 * on either, and a raw socket with protocol 0 are EPROTONOSUPPORT, even for an
 * unprivileged caller; a raw socket with a real protocol is EPERM for one.
 * Ranix made such sockets of the type's own protocol (LTP socket01). Run as
 * root: a child drops to nobody. OK. */
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static const struct { const char *n; int d, t, p, err; } tc[] = {
	{ "raw, protocol 0",  AF_INET,  SOCK_RAW,    0,  EPROTONOSUPPORT },
	{ "raw, ICMP",        AF_INET,  SOCK_RAW,    1,  EPERM },
	{ "UDP stream",       AF_INET,  SOCK_STREAM, 17, EPROTONOSUPPORT },
	{ "TCP datagram",     AF_INET,  SOCK_DGRAM,  6,  EPROTONOSUPPORT },
	{ "ICMP stream",      AF_INET,  SOCK_STREAM, 1,  EPROTONOSUPPORT },
	{ "TCPv6 datagram",   AF_INET6, SOCK_DGRAM,  6,  EPROTONOSUPPORT },
	{ "UDPv6 stream",     AF_INET6, SOCK_STREAM, 17, EPROTONOSUPPORT },
	{ "stream, proto 99", AF_INET,  SOCK_STREAM, 99, EPROTONOSUPPORT },
	{ "dgram, proto 99",  AF_INET,  SOCK_DGRAM,  99, EPROTONOSUPPORT },
	{ "TCP",              AF_INET,  SOCK_STREAM, 6,  0 },
	{ "UDP",              AF_INET,  SOCK_DGRAM,  17, 0 },
	{ "TCPv6",            AF_INET6, SOCK_STREAM, 0,  0 },
};

int main(void)
{
	pid_t p = fork();
	if (p == 0) {
		if (getuid() == 0 && setuid(65534)) _exit(100);
		for (unsigned i = 0; i < sizeof tc / sizeof tc[0]; i++) {
			int s = socket(tc[i].d, tc[i].t, tc[i].p);
			int e = s >= 0 ? 0 : errno;
			if (s >= 0) close(s);
			if (e != tc[i].err) { printf("FAIL %s: errno %d, want %d\n", tc[i].n, e, tc[i].err); _exit(1); }
		}
		_exit(0);
	}
	int w;
	waitpid(p, &w, 0);
	if (!WIFEXITED(w) || WEXITSTATUS(w)) return 1;
	puts("OK");
	return 0;
}
