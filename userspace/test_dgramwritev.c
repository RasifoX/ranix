/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * writev on a datagram socket sends one datagram of all its pieces, as Linux
 * (sock_write_iter -> sendmsg): AF_UNIX SOCK_DGRAM and SOCK_SEQPACKET pairs,
 * and a UDP socket on loopback. systemd's executor reports the user it
 * resolved as writev(uid, gid, unit name) and PID 1 reads it with one recv;
 * split into three, every User= service failed with 217/USER. FAIL lines,
 * then OK or FAIL. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

static int bad;

static void check(const char *what, int rfd, int wfd)
{
	unsigned a = 997, b = 996;
	const char *name = "dbus.service";
	struct iovec v[3] = { { &a, sizeof a }, { &b, sizeof b }, { (void *)name, strlen(name) } };
	ssize_t w = writev(wfd, v, 3);
	char buf[128];
	ssize_t r = recv(rfd, buf, sizeof buf, 0);
	size_t want = sizeof a + sizeof b + strlen(name);
	if (w != (ssize_t)want || r != (ssize_t)want || memcmp(buf, &a, 4) || memcmp(buf + 4, &b, 4) || memcmp(buf + 8, name, strlen(name)))
		{ printf("FAIL %s: writev %zd, recv %zd, want one datagram of %zu\n", what, w, r, want); bad = 1; }
}

int main(void)
{
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0) { check("unix dgram", sv[0], sv[1]); close(sv[0]); close(sv[1]); }
	else { printf("FAIL socketpair dgram\n"); bad = 1; }
	if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv) == 0) { check("unix seqpacket", sv[0], sv[1]); close(sv[0]); close(sv[1]); }
	else { printf("FAIL socketpair seqpacket\n"); bad = 1; }
	int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t l = sizeof a;
	if (r < 0 || s < 0 || bind(r, (struct sockaddr *)&a, sizeof a) || getsockname(r, (struct sockaddr *)&a, &l) ||
	    connect(s, (struct sockaddr *)&a, sizeof a)) { printf("FAIL udp setup\n"); bad = 1; }
	else check("udp", r, s);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
