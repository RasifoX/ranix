/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* splice(2) gives back what there is: a socket or a terminal with five bytes in
 * it answers a request for 64 KB with five, at once. It waits for a
 * pipe only while nothing has moved, and with SPLICE_F_NONBLOCK not even then.
 * cat and socket relays read with splice this way. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

static int bad;
static const char *now;

static void late(int s)
{
	(void)s;
	printf("FAIL %s: still waiting after 5 s\n", now);
	fflush(stdout);
	_exit(1);
}

static void want(long r, long lo, long hi)
{
	alarm(0);
	if (r < lo || r > hi) { printf("FAIL %s: %ld (%s), want %ld..%ld\n", now, r, r < 0 ? strerror(errno) : "-", lo, hi); bad = 1; }
}

static void fails(long r, int err)
{
	alarm(0);
	if (r >= 0 || errno != err) { printf("FAIL %s: %ld (%s), want %s\n", now, r, r < 0 ? strerror(errno) : "-", strerror(err)); bad = 1; }
}

int main(void)
{
	static char buf[65536];
	int s[2], p[2];
	signal(SIGALRM, late);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) || pipe(p)) { perror("FAIL setup"); return 1; }

	now = "socket to pipe";
	alarm(5);
	if (write(s[1], "hello", 5) != 5) bad = 1;
	want(splice(s[0], NULL, p[1], NULL, 65536, 0), 5, 5);
	want(read(p[0], buf, sizeof buf), 5, 5);
	if (memcmp(buf, "hello", 5)) { printf("FAIL %s: other bytes\n", now); bad = 1; }

	now = "terminal to pipe";
	int m = posix_openpt(O_RDWR | O_NOCTTY), t;
	if (m < 0 || grantpt(m) || unlockpt(m) || (t = open(ptsname(m), O_RDWR | O_NOCTTY)) < 0) { perror("FAIL pty"); return 1; }
	struct termios tio;
	tcgetattr(t, &tio);
	cfmakeraw(&tio);
	tcsetattr(t, TCSANOW, &tio);
	alarm(5);
	if (write(m, "world", 5) != 5) bad = 1;
	want(splice(t, NULL, p[1], NULL, 65536, 0), 5, 5);
	want(read(p[0], buf, sizeof buf), 5, 5);

	now = "a full pipe";
	fcntl(p[1], F_SETFL, O_NONBLOCK);
	while (write(p[1], buf, 4096) > 0) { }
	fcntl(p[1], F_SETFL, 0);
	if (write(s[1], buf, 16384) != 16384) bad = 1;
	alarm(5);
	fails(splice(s[0], NULL, p[1], NULL, 65536, SPLICE_F_NONBLOCK), EAGAIN);

	now = "room for one page";
	want(read(p[0], buf, 4096), 4096, 4096);
	alarm(5);
	want(splice(s[0], NULL, p[1], NULL, 65536, 0), 1, 4096);

	now = "pipe to file, more asked than there is";
	int null = open("/dev/null", O_WRONLY);
	fcntl(p[0], F_SETFL, O_NONBLOCK);
	while (read(p[0], buf, sizeof buf) > 0) { }
	fcntl(p[0], F_SETFL, 0);
	if (write(p[1], "again", 5) != 5) bad = 1;
	alarm(5);
	want(splice(p[0], NULL, null, NULL, 65536, 0), 5, 5);

	now = "an empty pipe";
	alarm(5);
	fails(splice(p[0], NULL, null, NULL, 65536, SPLICE_F_NONBLOCK), EAGAIN);
	want(splice(p[0], NULL, null, NULL, 0, SPLICE_F_NONBLOCK), 0, 0);

	now = "the end";
	close(p[0]); close(p[1]);
	if (pipe(p)) return 1;
	close(s[1]);
	alarm(5);
	long r, all = 0;
	while ((r = splice(s[0], NULL, p[1], NULL, 4096, 0)) > 0) {
		all += r;
		if (read(p[0], buf, r) != r) { printf("FAIL %s: short read\n", now); bad = 1; break; }
	}
	want(r, 0, 0);
	want(all, 1, 16384);

	now = "an empty pipe nobody writes";
	close(p[1]);
	alarm(5);
	want(splice(p[0], NULL, null, NULL, 65536, SPLICE_F_NONBLOCK), 0, 0);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
