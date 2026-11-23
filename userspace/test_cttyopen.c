/* SPDX-License-Identifier: EUPL-1.2 */
/* Opening a terminal makes it the controlling terminal of a session leader
 * that has none (Linux tty_open_proc_set_tty), unless O_NOCTTY: a shell started
 * on the screen with setsid had no terminal and took no input. Checked on a
 * pty: after setsid, an O_NOCTTY open leaves the session without a terminal
 * (TIOCGPGRP ENOTTY through /dev/tty), a plain open gives it one with the
 * caller's group in the foreground. Prints OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

static int child(const char *name)
{
	if (setsid() < 0) return 10;
	int a = open(name, O_RDWR | O_NOCTTY);
	if (a < 0) return 11;
	if (open("/dev/tty", O_RDWR) >= 0) return 12;       /* no terminal yet */
	int b = open(name, O_RDWR);
	if (b < 0) return 13;
	int t = open("/dev/tty", O_RDWR);
	if (t < 0) return 14;                               /* it took this one */
	pid_t fg = -1;
	if (ioctl(b, TIOCGPGRP, &fg) || fg != getpgrp()) return 15;
	if (tcgetsid(b) != getpid()) return 16;
	return 0;
}

int main(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL: openpt\n"); return 1; }
	const char *name = ptsname(m);
	pid_t p = fork();
	if (p == 0) _exit(child(name));
	int st = 0;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) {
		static const char *what[] = { [10] = "setsid", [11] = "open O_NOCTTY",
			[12] = "O_NOCTTY open gave the session a terminal", [13] = "open",
			[14] = "plain open by a session leader did not make it the controlling terminal",
			[15] = "foreground group is not the caller's", [16] = "tcgetsid" };
		int c = WIFEXITED(st) ? WEXITSTATUS(st) : 0;
		printf("FAIL: %s\n", c >= 10 && c <= 16 ? what[c] : "child died");
		return 1;
	}
	printf("OK\n");
	return 0;
}
