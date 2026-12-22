/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/PID/stat, fields 7 and 8: the controlling terminal's device number and
 * its foreground process group. ps finds the processes of its own terminal and
 * fills the TTY column by the first, marks the foreground ones with + by the
 * second; pgrep -t, pkill -t, w and top read them too. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { bad = 1; printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

static void want(const char *what, int pid, long tty, long group)
{
	char path[64], b[1024], *p;
	long nr = -7, fg = -7;
	snprintf(path, sizeof path, "/proc/%d/stat", pid);
	int fd = open(path, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
	if (fd >= 0) close(fd);
	if (n <= 0) { FAIL("%s: %s: %s", what, path, strerror(errno)); return; }
	b[n] = 0;
	p = strrchr(b, ')');
	if (!p || sscanf(p + 2, "%*c %*d %*d %*d %ld %ld", &nr, &fg) != 2) { FAIL("%s: cannot read %s", what, b); return; }
	if (nr != tty || fg != group) FAIL("%s: terminal %ld, group %ld; want %ld and %ld", what, nr, fg, tty, group);
}

/* a device number as the file holds it: the minor's low byte, the major, the minor's rest */
static long as_shown(dev_t d) { return (long)((minor(d) & 0xff) | major(d) << 8 | (minor(d) & ~0xffU) << 12); }

static void in_session(int master, const char *slave)
{
	int go[2], done[2];
	char c;
	struct stat st;
	signal(SIGHUP, SIG_IGN);
	signal(SIGTTOU, SIG_IGN);
	if (setsid() < 0) FAIL("setsid: %s", strerror(errno));
	want("a session without a terminal", getpid(), 0, -1);
	int fd = open(slave, O_RDWR);
	if (fd < 0 || fstat(fd, &st)) { FAIL("%s: %s", slave, strerror(errno)); return; }
	long tty = as_shown(st.st_rdev);
	want("its leader on a terminal", getpid(), tty, getpid());

	/* a job of its own, first in the background, then in front */
	if (pipe(go) || pipe(done)) FAIL("pipe");
	pid_t job = fork();
	if (!job) {
		close(master);
		setpgid(0, 0);
		(void)!write(done[1], "", 1);
		(void)!read(go[0], &c, 1);
		_exit(0);
	}
	(void)!read(done[0], &c, 1);
	want("a job in the background", job, tty, getpid());
	if (tcsetpgrp(fd, job)) FAIL("tcsetpgrp: %s", strerror(errno));
	want("in the foreground", job, tty, job);
	want("the leader behind it", getpid(), tty, job);
	if (tcsetpgrp(fd, getpgrp())) FAIL("tcsetpgrp back: %s", strerror(errno));

	/* the terminal goes away */
	close(master);
	for (int i = 0; i < 100 && write(fd, "", 1) == 1; i++) usleep(10000);
	want("after the hangup", getpid(), 0, -1);
	want("its job after the hangup", job, 0, -1);
	(void)!write(go[1], "", 1);
	waitpid(job, NULL, 0);
}

static void given_up(const char *slave)
{
	struct stat st;
	setsid();
	int fd = open(slave, O_RDWR);
	if (fd < 0 || fstat(fd, &st)) { FAIL("%s: %s", slave, strerror(errno)); return; }
	want("before TIOCNOTTY", getpid(), as_shown(st.st_rdev), getpid());
	signal(SIGHUP, SIG_IGN);
	if (ioctl(fd, TIOCNOTTY)) FAIL("TIOCNOTTY: %s", strerror(errno));
	want("after TIOCNOTTY", getpid(), 0, -1);
}

int main(void)
{
	for (int k = 0; k < 2; k++) {
		int m = posix_openpt(O_RDWR | O_NOCTTY), status;
		if (m < 0 || grantpt(m) || unlockpt(m)) { FAIL("no terminal: %s", strerror(errno)); break; }
		char slave[64];
		snprintf(slave, sizeof slave, "%s", ptsname(m));
		fflush(stdout);
		pid_t p = fork();
		if (!p) { if (k) given_up(slave); else in_session(m, slave); fflush(stdout); _exit(bad); }
		if (!k) close(m);                       /* the child's is the last one then */
		if (waitpid(p, &status, 0) != p || status) FAIL("part %d: status %x", k, status);
		if (k) close(m);
	}
	puts(bad ? "FAIL" : "OK");
	return bad;
}
