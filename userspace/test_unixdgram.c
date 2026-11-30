// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* AF_UNIX datagram sockets go by name, as Linux: sendto() a bound socket's
 * path or abstract name delivers to it, connect() to one sets where send()
 * goes, send() with neither is ENOTCONN, a name with nobody bound is
 * ECONNREFUSED, a stream socket's path EPROTOTYPE (its abstract name, looked
 * up by type, ECONNREFUSED). An abstract name may
 * take all of sun_path (addrlen = sizeof(struct sockaddr_un)). Ranix took
 * datagrams only between a pair, and refused the full-length abstract name
 * with EINVAL (LTP bind04, bind05). Usage: test_unixdgram DIR. OK. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static int got(int s, const char *want)
{
	char b[64] = { 0 };
	ssize_t n = recv(s, b, sizeof b - 1, MSG_DONTWAIT);
	return n == (ssize_t)strlen(want) && !strcmp(b, want);
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	struct sockaddr_un a = { .sun_family = AF_UNIX }, ab = { .sun_family = AF_UNIX };
	snprintf(a.sun_path, sizeof a.sun_path, "%s/unixdgram.sock", dir);
	unlink(a.sun_path);
	int srv = socket(AF_UNIX, SOCK_DGRAM, 0), cli = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (bind(srv, (void *)&a, sizeof a)) { puts("FAIL bind path"); return 1; }

	if (send(cli, "x", 1, 0) != -1 || errno != ENOTCONN) { printf("FAIL send unconnected: errno %d, want ENOTCONN\n", errno); return 1; }
	if (sendto(cli, "one", 3, 0, (void *)&a, sizeof a) != 3) { printf("FAIL sendto a path: errno %d\n", errno); return 1; }
	if (!got(srv, "one")) { puts("FAIL the bound socket did not get the sendto"); return 1; }
	if (connect(cli, (void *)&a, sizeof a)) { printf("FAIL connect a datagram socket: errno %d\n", errno); return 1; }
	if (send(cli, "two", 3, 0) != 3 || !got(srv, "two")) { puts("FAIL send after connect"); return 1; }

	/* an abstract name the full length of sun_path (LTP bind04/05) */
	strcpy(ab.sun_path + 1, "ranix-unixdgram");
	int as = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (bind(as, (void *)&ab, sizeof ab)) { printf("FAIL full-length abstract bind: errno %d\n", errno); return 1; }
	int ac = socket(AF_UNIX, SOCK_DGRAM, 0);
	if (connect(ac, (void *)&ab, sizeof ab) || send(ac, "abs", 3, 0) != 3 || !got(as, "abs")) { puts("FAIL abstract datagram"); return 1; }

	struct sockaddr_un none = { .sun_family = AF_UNIX };
	strcpy(none.sun_path + 1, "ranix-nobody-here");
	if (sendto(ac, "x", 1, 0, (void *)&none, sizeof none) != -1 || errno != ECONNREFUSED) { printf("FAIL sendto nobody: errno %d, want ECONNREFUSED\n", errno); return 1; }

	int st = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un sa = { .sun_family = AF_UNIX };
	strcpy(sa.sun_path + 1, "ranix-unixdgram-stream");
	if (bind(st, (void *)&sa, sizeof sa) || listen(st, 1)) { puts("FAIL stream setup"); return 1; }
	if (sendto(ac, "x", 1, 0, (void *)&sa, sizeof sa) != -1 || errno != ECONNREFUSED) { printf("FAIL sendto a stream socket's abstract name: errno %d, want ECONNREFUSED\n", errno); return 1; }
	struct sockaddr_un sp_ = { .sun_family = AF_UNIX };
	snprintf(sp_.sun_path, sizeof sp_.sun_path, "%s/unixdgram-stream.sock", dir);
	unlink(sp_.sun_path);
	int st2 = socket(AF_UNIX, SOCK_STREAM, 0);
	if (bind(st2, (void *)&sp_, sizeof sp_) || listen(st2, 1)) { puts("FAIL stream path setup"); return 1; }
	if (sendto(ac, "x", 1, 0, (void *)&sp_, sizeof sp_) != -1 || errno != EPROTOTYPE) { printf("FAIL sendto a stream socket's path: errno %d, want EPROTOTYPE\n", errno); return 1; }
	close(st2);
	unlink(sp_.sun_path);

	int sp[2];   /* a socketpair keeps its peer */
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sp) || send(sp[0], "pair", 4, 0) != 4 || !got(sp[1], "pair")) { puts("FAIL socketpair datagram"); return 1; }
	close(srv); close(cli); close(as); close(ac); close(st); close(sp[0]); close(sp[1]);
	unlink(a.sun_path);
	puts("OK");
	return 0;
}
