// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* splice() from an empty pipe to a descriptor it cannot write to fails at
 * once, as Linux's do_splice: no splice_write (epoll, eventfd, signalfd,
 * timerfd) is EINVAL, a target not open for writing (an inotify descriptor, a
 * directory) is EBADF; the other way, such a file as the source of a pipe is
 * EINVAL. Ranix waited on the empty pipe for ever (LTP splice07 hung). A pipe
 * to /dev/null still waits (and is interrupted). A unix socket never
 * connected has no stream: read and splice from a stream one are EINVAL,
 * from seqpacket ENOTCONN, and a write is ENOTCONN with no SIGPIPE (Ranix read
 * 0, so splice "succeeded", and a write killed the writer). shutdown of an
 * inet socket never connected is ENOTCONN (LTP shutdown02); a connect()ed UDP
 * one and a unix one take it. Prints OK last. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/timerfd.h>
#include <unistd.h>

static int fails;

static void h(int s) { (void)s; }

static void one(const char *name, int fd, int to_pipe, int want)
{
	int p[2];
	if (pipe(p)) { printf("FAIL pipe\n"); fails++; return; }
	alarm(2);
	long r = to_pipe ? splice(fd, NULL, p[1], NULL, 1, SPLICE_F_NONBLOCK) : splice(p[0], NULL, fd, NULL, 1, 0);
	int e = errno;
	alarm(0);
	if (r != -1 || e != want) {
		printf("FAIL %s %s: %ld %s, want %s\n", to_pipe ? "from" : "to", name, r, r < 0 ? strerror(e) : "", strerror(want));
		fails++;
	}
	close(p[0]);
	close(p[1]);
}

static void unconnected(const char *name, int type, int rd_err)
{
	int s = socket(AF_UNIX, type | SOCK_NONBLOCK, 0), p[2];
	char b[4];
	if (s < 0 || pipe(p)) { printf("FAIL %s socket\n", name); fails++; return; }
	long r = read(s, b, 1);
	if (rd_err && (r != -1 || errno != rd_err)) { printf("FAIL %s read: %ld %s\n", name, r, strerror(errno)); fails++; }
	if (rd_err && type == SOCK_STREAM) {
		r = splice(s, NULL, p[1], NULL, 1, SPLICE_F_NONBLOCK);
		if (r != -1 || errno != rd_err) { printf("FAIL %s splice: %ld %s\n", name, r, strerror(errno)); fails++; }
	}
	r = write(s, "x", 1);
	if (r != -1 || errno != ENOTCONN) { printf("FAIL %s write: %ld %s, want ENOTCONN\n", name, r, strerror(errno)); fails++; }
	close(s); close(p[0]); close(p[1]);
}

int main(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = h;
	sigaction(SIGALRM, &sa, NULL);
	sigset_t m;
	sigemptyset(&m);
	sigaddset(&m, SIGUSR1);
	int fds[] = { epoll_create1(0), eventfd(0, 0), signalfd(-1, &m, 0), timerfd_create(CLOCK_MONOTONIC, 0) };
	const char *names[] = { "epoll", "eventfd", "signalfd", "timerfd" };
	for (int i = 0; i < 4; i++) {
		one(names[i], fds[i], 0, EINVAL);
		one(names[i], fds[i], 1, EINVAL);
	}
	one("inotify", inotify_init1(0), 0, EBADF);
	one("a directory", open("/", O_RDONLY | O_DIRECTORY), 0, EBADF);
	one("/dev/null", open("/dev/null", O_WRONLY), 0, EINTR);   /* a real target: it waits */
	signal(SIGPIPE, SIG_IGN);   /* a SIGPIPE is a failure here, not the end */
	unconnected("unix stream", SOCK_STREAM, EINVAL);
	unconnected("unix seqpacket", SOCK_SEQPACKET, ENOTCONN);
	unconnected("unix dgram", SOCK_DGRAM, 0);
	int tcp = socket(AF_INET, SOCK_STREAM, 0), udp = socket(AF_INET, SOCK_DGRAM, 0), ux = socket(AF_UNIX, SOCK_STREAM, 0);
	if (shutdown(tcp, SHUT_RDWR) != -1 || errno != ENOTCONN) { printf("FAIL shutdown of an unconnected TCP socket: %s\n", strerror(errno)); fails++; }
	if (shutdown(udp, SHUT_RDWR) != -1 || errno != ENOTCONN) { printf("FAIL shutdown of an unconnected UDP socket: %s\n", strerror(errno)); fails++; }
	if (shutdown(ux, SHUT_RDWR) != 0) { printf("FAIL shutdown of a unix socket: %s\n", strerror(errno)); fails++; }
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(9), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	if (connect(udp, (struct sockaddr *)&a, sizeof a) || shutdown(udp, SHUT_WR)) { printf("FAIL shutdown of a connected UDP socket: %s\n", strerror(errno)); fails++; }
	close(tcp); close(udp); close(ux);
	if (!fails) puts("OK");
	return fails != 0;
}
