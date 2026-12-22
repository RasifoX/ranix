// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Line disciplines on a pty, as Linux, with the one that is always there
 * (N_NULL, 27): TIOCSETD takes it on either end and TIOCGETD and
 * /proc/tty/ldiscs tell; read and write say EOPNOTSUPP, termios ioctls EINVAL,
 * the window size still works and the other end can write; unread input goes
 * with the change; the slave keeps its discipline when its last file closes;
 * once the master is closed both ioctls say EIO. An unknown number is EINVAL and
 * changes nothing. Changing it under a writer and a reader breaks neither. OK. */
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
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); exit(1); } while (0)
#define NULLD 27

static int setd(int fd, int n) { errno = 0; return ioctl(fd, TIOCSETD, &n) ? errno : 0; }
static int getd(int fd) { int n = -1; errno = 0; return ioctl(fd, TIOCGETD, &n) ? -errno : n; }

static int open_pair(int *s)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) FAIL("posix_openpt: %s", strerror(errno));
	*s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (*s < 0) FAIL("open slave: %s", strerror(errno));
	return m;
}

static void listed(void)
{
	char line[80];
	int tty = 0, nul = 0;
	FILE *f = fopen("/proc/tty/ldiscs", "r");
	if (!f) FAIL("/proc/tty/ldiscs: %s", strerror(errno));
	while (fgets(line, sizeof line, f)) {
		tty |= !strcmp(line, "n_tty       0\n");
		nul |= !strcmp(line, "n_null     27\n");
	}
	fclose(f);
	if (!tty || !nul) FAIL("/proc/tty/ldiscs: n_tty %d, n_null %d, both expected in Linux's columns", tty, nul);
}

/* the other end writes and reads for as long as the discipline goes back and forth */
static void churn(void)
{
	int s, m = open_pair(&s);
	struct termios t;
	tcgetattr(s, &t);
	cfmakeraw(&t);
	tcsetattr(s, TCSANOW, &t);
	pid_t p[2];
	for (int i = 0; i < 2; i++) {
		p[i] = fork();
		if (p[i]) continue;
		char b[300];
		memset(b, 'a', sizeof b);
		fcntl(m, F_SETFL, O_NONBLOCK);
		fcntl(s, F_SETFL, O_NONBLOCK);
		for (;;) {
			if (i == 0) { write(m, b, sizeof b); read(m, b, sizeof b); }
			else        { read(s, b, sizeof b); write(s, b, sizeof b); }
		}
	}
	struct timespec a, b;
	clock_gettime(CLOCK_MONOTONIC, &a);
	int n = 0;
	do {
		int r = setd(s, n & 1 ? 0 : NULLD), q = setd(m, n & 2 ? 0 : NULLD);
		if (r || q) FAIL("change %d while both ends are busy: %s, %s", n, strerror(r), strerror(q));
		n++;
		clock_gettime(CLOCK_MONOTONIC, &b);
	} while ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 < 500);
	for (int i = 0; i < 2; i++) { kill(p[i], SIGKILL); waitpid(p[i], NULL, 0); }
	setd(m, 0);
	setd(s, 0);
	close(m);
	close(s);
	if (n < 20) FAIL("only %d changes in half a second", n);
}

int main(void)
{
	alarm(25);
	listed();
	int s, m = open_pair(&s), r;
	char b[32];
	struct termios t;
	struct winsize w;
	if (getd(m) || getd(s)) FAIL("a new pty has %d and %d, Linux N_TTY", getd(m), getd(s));

	struct pollfd pf = { .fd = s, .events = POLLIN };
	if (write(m, "left\n", 5) != 5 || poll(&pf, 1, 1000) != 1) FAIL("write to the master");
	if ((r = setd(s, NULLD))) FAIL("TIOCSETD N_NULL: %s", strerror(r));
	if (getd(s) != NULLD || getd(m) != 0) FAIL("slave has %d, master %d; Linux 27 and 0", getd(s), getd(m));
	for (int i = 0; i < 3; i++) {
		static const int bad[3] = { 31, 99, -1 };
		if ((r = setd(s, bad[i])) != EINVAL || getd(s) != NULLD) FAIL("TIOCSETD %d: %s, now %d", bad[i], strerror(r), getd(s));
	}
	errno = 0;
	if (read(s, b, sizeof b) != -1 || errno != EOPNOTSUPP) FAIL("read: %s, Linux EOPNOTSUPP", strerror(errno));
	errno = 0;
	if (write(s, "x", 1) != -1 || errno != EOPNOTSUPP) FAIL("write: %s, Linux EOPNOTSUPP", strerror(errno));
	errno = 0;
	if (tcgetattr(s, &t) != -1 || errno != EINVAL) FAIL("TCGETS: %s, Linux EINVAL", strerror(errno));
	errno = 0;
	if (ioctl(s, FIONREAD, &r) != -1 || errno != EINVAL) FAIL("FIONREAD: %s, Linux EINVAL", strerror(errno));
	if (ioctl(s, TIOCGWINSZ, &w)) FAIL("TIOCGWINSZ: %s", strerror(errno));
	if (poll(&pf, 1, 20) != 0) FAIL("the slave polls %#x, Linux nothing", pf.revents);

	if ((r = setd(s, 0)) || getd(s) != 0) FAIL("back to N_TTY: %s, now %d", strerror(r), getd(s));
	if (poll(&pf, 1, 20) != 0) FAIL("input from before the change is still there: %#x", pf.revents);
	if (write(m, "new\n", 4) != 4 || read(s, b, sizeof b) != 4 || memcmp(b, "new\n", 4)) FAIL("N_TTY does not work after the change");

	if (setd(s, NULLD) || write(m, "x\n", 2) != 2) FAIL("write towards the slave's discipline: %s", strerror(errno));
	if (setd(s, 0) || tcflush(s, TCIFLUSH)) FAIL("N_TTY again: %s", strerror(errno));   /* Linux held the bytes for it */

	if ((r = setd(m, NULLD)) || getd(m) != NULLD || getd(s) != 0) FAIL("on the master: %s", strerror(r));
	if (write(s, "x", 1) != 1) FAIL("write towards the master's discipline: %s", strerror(errno));
	if ((r = setd(m, 0))) FAIL("the master back: %s", strerror(r));

	if (setd(s, NULLD)) FAIL("TIOCSETD again");
	char name[64];
	snprintf(name, sizeof name, "%s", ptsname(m));
	close(s);
	s = open(name, O_RDWR | O_NOCTTY);
	if (s < 0 || getd(s) != NULLD) FAIL("opened again: %d, Linux keeps 27", s < 0 ? -errno : getd(s));
	close(m);
	if ((r = setd(s, 0)) != EIO || getd(s) != -EIO) FAIL("without a master: %s and %d, Linux EIO", strerror(r), getd(s));
	close(s);
	churn();
	puts("OK");
	return 0;
}
