/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* listen()'s backlog bounds the queue of connections nobody accepted, as Linux:
 * backlog + 1 of them, for TCP and for AF_UNIX streams alike.
 *  - TCP over loopback, listen(fd, 1), 300 nonblocking connects: a few are
 *    queued, not 300; the rest are not refused but wait (their SYNs dropped),
 *    and once the queue is drained a waiting one gets in. listen(fd, 0) still
 *    takes one connection.
 *  - AF_UNIX, listen(fd, 2): three connects, then EAGAIN without blocking; a
 *    blocking connect waits until accept() makes room; closing the listener
 *    ends a waiting connect with ECONNREFUSED.
 *  - net.core.somaxconn reads as the cap (Linux's 4096). */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

static int drain(int l)
{
	int n = 0, c;
	while ((c = accept(l, NULL, NULL)) >= 0) { n++; close(c); }
	return n;
}

/* how many wait to be accepted: what TCP_INFO calls unacked on a listener */
static int queued(int l)
{
	struct tcp_info t;
	socklen_t n = sizeof t;
	memset(&t, 0, sizeof t);
	if (getsockopt(l, IPPROTO_TCP, TCP_INFO, &t, &n)) FAIL("tcp info: %s", strerror(errno));
	return (int)t.tcpi_unacked;
}

static int tcp_listener(int port, int backlog)
{
	int l = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port) };
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	int one = 1;
	setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	if (l < 0 || bind(l, (void *)&a, sizeof a) || listen(l, backlog)) { FAIL("tcp listen: %s", strerror(errno)); return -1; }
	return l;
}

static void part_tcp(void)
{
	enum { N = 300, PORT = 47021 };
	static int fds[N];
	int l = tcp_listener(PORT, 1);
	if (l < 0) return;
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(PORT) };
	a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	for (int i = 0; i < N; i++) {
		fds[i] = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
		if (fds[i] < 0) { FAIL("socket %d: %s", i, strerror(errno)); return; }
		connect(fds[i], (void *)&a, sizeof a);
	}
	sleep(3);
	/* Asked before the drain: each accept makes room, and a SYN sent again at that
	 * moment takes it. */
	int acc = queued(l), got = drain(l);
	if (acc != 2) FAIL("tcp listen(1): %d queued, want 2", acc);
	if (got < acc) FAIL("tcp listen(1): %d queued, %d accepted", acc, got);
	/* the others were held off, not refused: one retries its way in */
	int refused = 0;
	for (int i = 0; i < N; i++) {
		int e = 0; socklen_t el = sizeof e;
		getsockopt(fds[i], SOL_SOCKET, SO_ERROR, &e, &el);
		if (e == ECONNREFUSED) refused++;
	}
	if (refused) FAIL("tcp: %d connects refused, a busy listener drops SYNs", refused);
	int more = got > acc;
	for (int t = 0; t < 100 && !more; t++) { usleep(100000); more = drain(l); }
	if (!more) FAIL("tcp: no waiting connect got in after the queue drained");
	for (int i = 0; i < N; i++) close(fds[i]);
	close(l);

	/* listen(fd, 0) takes one connection */
	l = tcp_listener(PORT + 1, 0);
	if (l < 0) return;
	a.sin_port = htons(PORT + 1);
	int c = socket(AF_INET, SOCK_STREAM, 0);
	if (connect(c, (void *)&a, sizeof a)) FAIL("tcp listen(0) connect: %s", strerror(errno));
	usleep(200000);
	if (drain(l) != 1) FAIL("tcp listen(0): not one connection");
	close(c);
	close(l);
}

static void unix_addr(struct sockaddr_un *u, const char *name)
{
	memset(u, 0, sizeof *u);
	u->sun_family = AF_UNIX;
	strcpy(u->sun_path + 1, name);   /* abstract */
}

static int unix_connect(struct sockaddr_un *u, int nonblock)
{
	int c = socket(AF_UNIX, SOCK_STREAM | (nonblock ? SOCK_NONBLOCK : 0), 0);
	socklen_t ul = (socklen_t)(sizeof(sa_family_t) + 1 + strlen(u->sun_path + 1));
	if (connect(c, (void *)u, ul) == 0) return c;
	int e = errno;
	close(c);
	errno = e;
	return -1;
}

static void part_unix(void)
{
	struct sockaddr_un u;
	unix_addr(&u, "listenqueue-test");
	socklen_t ul = (socklen_t)(sizeof(sa_family_t) + 1 + strlen(u.sun_path + 1));
	int l = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
	if (bind(l, (void *)&u, ul) || listen(l, 2)) { FAIL("unix listen: %s", strerror(errno)); return; }
	int c[8], n = 0;
	for (; n < 3; n++)
		if ((c[n] = unix_connect(&u, 1)) < 0) { FAIL("unix connect %d: %s", n, strerror(errno)); return; }
	if ((c[n] = unix_connect(&u, 1)) >= 0) FAIL("unix: a fourth connect queued past listen(2)");
	else if (errno != EAGAIN) FAIL("unix full queue: %s, want EAGAIN", strerror(errno));
	int a = accept(l, NULL, NULL);
	if (a < 0) FAIL("unix accept: %s", strerror(errno));
	if ((c[n] = unix_connect(&u, 1)) < 0) FAIL("unix: no room after an accept: %s", strerror(errno));
	else n++;
	close(a);

	/* a blocking connect waits for room */
	pid_t w = fork();
	if (w == 0) { close(l); int x = unix_connect(&u, 0); _exit(x >= 0 ? 0 : 1); }
	usleep(300000);
	int st = 0;
	if (waitpid(w, &st, WNOHANG) != 0) FAIL("unix: a blocking connect did not wait for room");
	a = accept(l, NULL, NULL);
	waitpid(w, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("unix: the waiting connect failed, status %x", st);
	if (a >= 0) close(a);

	/* closing the listener ends a waiting connect */
	w = fork();
	if (w == 0) { close(l); alarm(20); int x = unix_connect(&u, 0); _exit(x >= 0 ? 0 : errno == ECONNREFUSED ? 2 : 3); }
	usleep(300000);
	close(l);
	waitpid(w, &st, 0);   /* the child's own alarm ends a wait that never ends */
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 2) FAIL("unix: waiting connect after the listener closed, status %x", st);
	for (int i = 0; i < n; i++) close(c[i]);
}

static void part_somaxconn(void)
{
	char b[32] = {0};
	int fd = open("/proc/sys/net/core/somaxconn", O_RDONLY);
	if (fd < 0 || read(fd, b, sizeof b - 1) <= 0) { FAIL("somaxconn unreadable"); if (fd >= 0) close(fd); return; }
	close(fd);
	if (atoi(b) < 128) FAIL("somaxconn %s", b);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	struct rlimit r = { 4096, 4096 };
	setrlimit(RLIMIT_NOFILE, &r);
	signal(SIGPIPE, SIG_IGN);
	part_somaxconn();
	part_unix();
	part_tcp();
	if (fails) return 1;
	printf("OK\n");
	return 0;
}
