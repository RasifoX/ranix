// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A line discipline on a machine's own serial port (default /dev/ttyS1, looped
 * back to itself: TIOCM_LOOP), as Linux, with N_NULL (27). TIOCSETD takes it and
 * unread input goes; read and write say EOPNOTSUPP, TCGETS EINVAL, poll nothing,
 * the modem lines still answer, and what comes in wakes no reader. N_TTY works
 * again after it. The last close and a hangup put N_TTY back, and the file open
 * before the hangup says EIO. SKIP when the machine has no such port. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#ifndef TIOCM_LOOP
#define TIOCM_LOOP 0x8000
#endif
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); exit(1); } while (0)
#define NULLD 27

static const char *dev = "/dev/ttyS1";

static int setd(int fd, int n) { errno = 0; return ioctl(fd, TIOCSETD, &n) ? errno : 0; }
static int getd(int fd) { int n = -1; errno = 0; return ioctl(fd, TIOCGETD, &n) ? -errno : n; }

static int readable(int fd, int ms)
{
	struct pollfd p = { .fd = fd, .events = POLLIN | POLLOUT };
	int r = poll(&p, 1, ms);
	return r == 1 ? p.revents : 0;
}

/* the port, looped and raw */
static int port(void)
{
	int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK), m = TIOCM_LOOP;
	struct termios t;
	if (fd < 0 || tcgetattr(fd, &t)) {       /* Linux has nodes for ports that are not there: EIO */
		printf("SKIP no %s: %s\n", dev, strerror(errno));
		exit(0);
	}
	cfmakeraw(&t);
	t.c_cflag |= CLOCAL | CREAD;
	cfsetspeed(&t, B115200);
	if (tcsetattr(fd, TCSAFLUSH, &t) || ioctl(fd, TIOCMBIS, &m)) FAIL("raw and looped: %s", strerror(errno));
	return fd;
}

static void echoes(int fd, const char *when)
{
	char b[16];
	int n = 0;
	if (write(fd, "round", 5) != 5) FAIL("write %s: %s", when, strerror(errno));
	for (int i = 0; i < 100 && n < 5; i++) {
		int r = (int)read(fd, b + n, sizeof b - (size_t)n);
		if (r > 0) n += r;
		usleep(5000);
	}
	if (n != 5 || memcmp(b, "round", 5)) FAIL("%d bytes came back %s", n, when);
}

/* a session on the port hangs it up while the port carries N_NULL */
static void hangup(void)
{
	int fd = port(), go[2], st;
	if (pipe(go)) FAIL("pipe");
	pid_t c = fork();
	if (!c) {
		signal(SIGHUP, SIG_IGN);
		setsid();
		int t = open(dev, O_RDWR | O_NONBLOCK);
		if (t < 0 || tcgetsid(t) != getpid()) _exit(1);
		write(go[1], "x", 1);
		for (int i = 0; i < 200 && getd(t) != NULLD; i++) usleep(5000);
		_exit(vhangup() ? 2 : 0);
	}
	char b;
	if (read(go[0], &b, 1) != 1) FAIL("no session");
	if (setd(fd, NULLD)) FAIL("TIOCSETD: %s", strerror(errno));
	waitpid(c, &st, 0);
	if (st) FAIL("the session: step %d", WEXITSTATUS(st));
	if (getd(fd) != -EIO || setd(fd, 0) != EIO) FAIL("the file from before the hangup: %d, Linux EIO", getd(fd));
	int n = port();
	for (int i = 0; i < 100 && getd(n); i++) usleep(10000);
	if (getd(n)) FAIL("after the hangup the port has %d, Linux N_TTY", getd(n));
	echoes(n, "after the hangup");
	close(fd);
	close(n);
}

int main(int argc, char **argv)
{
	alarm(25);
	if (argc > 1) dev = argv[1];
	char b[16];
	struct termios t;
	int fd = port(), r, m = 0;
	if (getd(fd)) FAIL("a port just opened has %d, Linux N_TTY", getd(fd));
	echoes(fd, "at first");

	if (write(fd, "left", 4) != 4 || tcdrain(fd)) FAIL("write");
	for (int i = 0; i < 100 && !(readable(fd, 0) & POLLIN); i++) usleep(5000);
	if (!(readable(fd, 0) & POLLIN)) FAIL("nothing came back");
	if ((r = setd(fd, NULLD)) || getd(fd) != NULLD) FAIL("TIOCSETD N_NULL: %s, now %d", strerror(r), getd(fd));
	if (setd(fd, 99) != EINVAL || getd(fd) != NULLD) FAIL("TIOCSETD 99 changed something: %d", getd(fd));
	errno = 0;
	if (read(fd, b, sizeof b) != -1 || errno != EOPNOTSUPP) FAIL("read: %s, Linux EOPNOTSUPP", strerror(errno));
	errno = 0;
	if (write(fd, "x", 1) != -1 || errno != EOPNOTSUPP) FAIL("write: %s, Linux EOPNOTSUPP", strerror(errno));
	errno = 0;
	if (tcgetattr(fd, &t) != -1 || errno != EINVAL) FAIL("TCGETS: %s, Linux EINVAL", strerror(errno));
	if (ioctl(fd, TIOCMGET, &m)) FAIL("TIOCMGET: %s", strerror(errno));
	if ((r = readable(fd, 20))) FAIL("polls %#x, Linux nothing", r);

	if ((r = setd(fd, 0)) || getd(fd)) FAIL("back to N_TTY: %s", strerror(r));
	if (readable(fd, 20) & POLLIN) FAIL("input from before the change is still there");
	echoes(fd, "after the change");

	if (setd(fd, NULLD)) FAIL("TIOCSETD again");
	close(fd);
	fd = port();
	if (getd(fd)) FAIL("opened again after the last close: %d, Linux N_TTY", getd(fd));
	echoes(fd, "after the last close");
	close(fd);
	hangup();
	m = TIOCM_LOOP;
	fd = port();
	ioctl(fd, TIOCMBIC, &m);
	close(fd);
	puts("OK");
	return 0;
}
