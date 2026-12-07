// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* connect() on a TCP socket that is not closed, as Linux's
 * __inet_stream_connect: a connected one (its peer gone or not) says EISCONN at
 * once, a listening one EISCONN, and a nonblocking connect goes EINPROGRESS,
 * then EALREADY while it handshakes or 0 the first time once through, then
 * EISCONN; an address of another family is EAFNOSUPPORT. Ranix took the new address over the connected peer and waited for
 * ever (LTP connect01). A SIGALRM bounds every call. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)
static void on_alarm(int s) { (void)s; }

static int con(int fd, struct sockaddr_in *a) { alarm(5); int r = connect(fd, (void *)a, sizeof *a) ? -errno : 0; alarm(0); return r; }

int main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_alarm;
	sigaction(SIGALRM, &sa, NULL);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	socklen_t al = sizeof a;
	int l = socket(AF_INET, SOCK_STREAM, 0);
	if (bind(l, (void *)&a, sizeof a) || listen(l, 8) || getsockname(l, (void *)&a, &al)) { puts("FAIL setup"); return 1; }

	int c = socket(AF_INET, SOCK_STREAM, 0);
	CHECK(con(c, &a) == 0, "first connect");
	int s = accept(l, NULL, NULL);
	close(s);   /* the peer goes away */
	usleep(100000);
	int r = con(c, &a);
	CHECK(r == -EISCONN, "connect on a connected socket whose peer closed: %d, want -EISCONN", r);
	r = con(l, &a);
	CHECK(r == -EISCONN, "connect on a listening socket: %d, want -EISCONN", r);

	int n = socket(AF_INET, SOCK_STREAM, 0);
	fcntl(n, F_SETFL, O_NONBLOCK);
	r = con(n, &a);
	CHECK(r == -EINPROGRESS || r == 0, "nonblocking connect: %d", r);
	int seen0 = r == 0;
	for (int i = 0; i < 50 && !seen0; i++) {
		r = con(n, &a);
		if (r == 0) seen0 = 1;
		else if (r == -EISCONN) break;
		else CHECK(r == -EALREADY, "connect while handshaking: %d, want -EALREADY", r);
		if (r == -EALREADY) usleep(10000);
	}
	r = con(n, &a);
	CHECK(r == -EISCONN, "connect after the nonblocking one went through: %d, want -EISCONN", r);
	int u = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in odd = a;
	odd.sin_family = 47;
	r = con(u, &odd);
	CHECK(r == -EAFNOSUPPORT, "connect to an address of family 47: %d, want -EAFNOSUPPORT", r);
	close(u);
	close(n); close(c); close(l);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
