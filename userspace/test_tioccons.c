/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_tioccons: TIOCCONS on a terminal sends what is written to /dev/console
 * there, as on Linux. plymouthd, which systemd starts with
 * --attach-to-session, redirects the console into its own pty this way and
 * exited 69 (EX_UNAVAILABLE) when the ioctl was missing, failing
 * plymouth-start.service on every boot.
 *
 * Root: TIOCCONS on a pty slave works, a write to /dev/console comes out of
 * the master, a second redirect is EBUSY, TIOCCONS on /dev/console undoes it
 * and then the master hears nothing. Without CAP_SYS_ADMIN it is EPERM.
 * The same through /dev/tty, whose caller then goes away: the terminal that was
 * its own then is the one written to, until that one hangs up.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static void check(const char *what, int ok)
{
	if (!ok) { printf("FAIL %s (errno %d)\n", what, errno); fails++; }
}

static int open_pty(int *slave)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) return -1;
	*slave = open(ptsname(m), O_RDWR | O_NOCTTY);
	return *slave < 0 ? -1 : m;
}

/* what the master can read within ms, NUL-terminated in buf */
static int drain(int m, char *buf, int cap, int ms)
{
	int n = 0;
	struct pollfd p = { m, POLLIN, 0 };
	while (n < cap - 1 && poll(&p, 1, ms) > 0) {
		ssize_t r = read(m, buf + n, (size_t)(cap - 1 - n));
		if (r <= 0) break;
		n += (int)r;
		ms = 50;
	}
	buf[n] = 0;
	return n;
}

/* a session of its own on the slave s asks through /dev/tty; it stays until told on go */
static pid_t by_dev_tty(int m, int s, int go[2], int *said)
{
	int p[2];
	pid_t c = pipe(p) ? -1 : fork();
	if (c) { close(p[1]); *said = p[0]; return c; }
	close(go[1]); close(m);
	int r = setsid() < 0 || ioctl(s, TIOCSCTTY, 0) ? errno : 0, t = open("/dev/tty", O_RDWR);
	if (!r && (t < 0 || ioctl(t, TIOCCONS))) r = errno;
	close(t);
	char deep[8192];                /* what the kernel's stack held is written over */
	for (int i = 0; i < 200; i++) { poll(NULL, 0, 0); readlink("/proc/self/exe", deep, sizeof deep); stat("/dev/pts/0", &(struct stat){0}); }
	write(p[1], &r, sizeof r);
	read(go[0], deep, 1);
	_exit(0);
}

int main(void)
{
	int s1, s2;
	static char out[4096];
	setvbuf(stdout, out, _IOFBF, sizeof out);   /* told at the end: the console is somewhere else in between */
	int m1 = open_pty(&s1), m2 = open_pty(&s2);
	check("ptys", m1 >= 0 && m2 >= 0);
	int con = open("/dev/console", O_WRONLY | O_NOCTTY);
	check("open /dev/console", con >= 0);

	pid_t c = fork();
	if (c == 0) {
		if (setuid(65534)) _exit(2);
		_exit(ioctl(s1, TIOCCONS) == -1 && errno == EPERM ? 0 : 1);
	}
	int st = 0;
	waitpid(c, &st, 0);
	check("not root: EPERM", WIFEXITED(st) && WEXITSTATUS(st) == 0);

	check("TIOCCONS on a pty slave", ioctl(s1, TIOCCONS) == 0);
	errno = 0;
	check("second redirect EBUSY", ioctl(s2, TIOCCONS) == -1 && errno == EBUSY);

	char buf[256];
	check("write to the console", write(con, "tioccons-probe\n", 15) == 15);
	drain(m1, buf, sizeof buf, 1000);
	check("the master reads it", strstr(buf, "tioccons-probe") != NULL);

	check("TIOCCONS on /dev/console undoes it", ioctl(con, TIOCCONS) == 0);
	check("write to the console again", write(con, "after-undo\n", 11) == 11);
	drain(m1, buf, sizeof buf, 300);
	check("the master hears nothing now", strstr(buf, "after-undo") == NULL);
	check("a new redirect is allowed", ioctl(s2, TIOCCONS) == 0);
	check("and undone", ioctl(con, TIOCCONS) == 0);

	int go[2], said, r = -1;
	check("pipe", pipe(go) == 0);
	c = by_dev_tty(m1, s1, go, &said);
	check("TIOCCONS on /dev/tty", read(said, &r, sizeof r) == sizeof r && r == 0);
	drain(m1, buf, sizeof buf, 100);
	for (int i = 0; i < 50; i++) check("write to the console, by /dev/tty", write(con, "by-dev-tty\n", 11) == 11);
	drain(m1, buf, sizeof buf, 1000);
	check("the master of that terminal reads it", strstr(buf, "by-dev-tty") != NULL);
	check("a redirect is there: EBUSY", ioctl(s2, TIOCCONS) == -1 && errno == EBUSY);
	signal(SIGHUP, SIG_IGN);
	close(m1);
	check("its terminal hung up: a new redirect is allowed", ioctl(s2, TIOCCONS) == 0);
	check("and undone again", ioctl(con, TIOCCONS) == 0);
	close(go[1]);
	waitpid(c, &st, 0);

	if (fails) return 1;
	printf("OK\n");
	return 0;
}
