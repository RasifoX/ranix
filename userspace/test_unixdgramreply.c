// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A datagram server answers an AF_UNIX client by name, as Linux: recvfrom
 * gives the sender's bound name (an unbound sender: none, length 0) and a
 * sendto to it reaches the client. A datagram socket with no peer and nothing
 * queued has no end: a non-blocking read is EAGAIN, not 0. Ranix read 0 at
 * once and gave no name (LTP bind05). Usage: test_unixdgramreply DIR. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	struct sockaddr_un sa = { .sun_family = AF_UNIX }, ca = { .sun_family = AF_UNIX }, from;
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s/dgram-srv.sock", dir);
	snprintf(ca.sun_path, sizeof ca.sun_path, "%s/dgram-cli.sock", dir);
	unlink(sa.sun_path); unlink(ca.sun_path);
	int srv = socket(AF_UNIX, SOCK_DGRAM, 0), cli = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (bind(srv, (void *)&sa, sizeof sa) || bind(cli, (void *)&ca, sizeof ca) || connect(cli, (void *)&sa, sizeof sa)) { puts("FAIL setup"); return 1; }

	fcntl(cli, F_SETFL, O_NONBLOCK);
	char b[32];
	ssize_t n = read(cli, b, sizeof b);
	if (n != -1 || errno != EAGAIN) { printf("FAIL empty datagram read: %zd errno %d, want EAGAIN\n", n, errno); return 1; }

	if (write(cli, "ping", 4) != 4) { puts("FAIL write"); return 1; }
	socklen_t fl = sizeof from;
	memset(&from, 0, sizeof from);
	n = recvfrom(srv, b, sizeof b, 0, (void *)&from, &fl);
	if (n != 4 || from.sun_family != AF_UNIX || strcmp(from.sun_path, ca.sun_path)) { printf("FAIL recvfrom name [%s] len %u, want [%s]\n", from.sun_path, fl, ca.sun_path); return 1; }
	if (sendto(srv, "pong", 4, 0, (void *)&from, fl) != 4) { printf("FAIL sendto the sender: errno %d\n", errno); return 1; }
	fcntl(cli, F_SETFL, 0);
	memset(b, 0, sizeof b);
	if (read(cli, b, sizeof b) != 4 || strcmp(b, "pong")) { puts("FAIL the client did not get the reply"); return 1; }

	int anon = socket(AF_UNIX, SOCK_DGRAM, 0);   /* unbound: no name */
	if (sendto(anon, "x", 1, 0, (void *)&sa, sizeof sa) != 1) { puts("FAIL unbound sendto"); return 1; }
	fl = sizeof from;
	if (recvfrom(srv, b, sizeof b, 0, (void *)&from, &fl) != 1 || fl != 0) { printf("FAIL unbound sender's name length %u, want 0\n", fl); return 1; }
	close(anon); close(srv); close(cli);
	unlink(sa.sun_path); unlink(ca.sun_path);
	puts("OK");
	return 0;
}
