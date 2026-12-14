/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ioctl inside a sealed session is gated by command, default deny, as the
 * syscall gate itself: on a terminal the session keeps (a pty slave here, the
 * host's terminal in real use) the termios, window size and queue ioctls
 * work, and TIOCSTI, TIOCLINUX, KDGETMODE and an unknown command are EPERM;
 * FIONREAD on a pipe and SIOCGIFFLAGS on a socket work. Outside a session
 * nothing changes. Root. FAIL lines, then OK or FAILED n. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <net/if.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include "asess_test.h"

int main(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL ptmx\nFAILED\n"); return 1; }
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	int p[2];
	CHECK(s >= 0 && pipe(p) == 0, "pty slave and pipe");
	int sk = socket(AF_INET, SOCK_DGRAM, 0);
	int out[2];
	CHECK(pipe(out) == 0, "stdout pipe");
	int keep[] = { 0, 1, s, p[0], sk };
	fflush(stdout);
	dup2(out[1], 1);                  /* a kept stdout must be a pipe */
	long sfd = sess_create("/", UID, keep, 5, 0);
	CHECK(sfd >= 0, "create");
	if (sfd < 0) return finish();
	long pid = sess_must_spawn(sfd);
	if (pid == 0) {
		struct termios t;
		struct winsize w;
		int n;
		CHECK(ioctl(s, TCGETS, &t) == 0, "TCGETS on the kept terminal");
		CHECK(ioctl(s, TIOCGWINSZ, &w) == 0, "TIOCGWINSZ");
		CHECK(ioctl(s, TIOCSWINSZ, &w) == 0, "TIOCSWINSZ");
		CHECK(ioctl(p[0], FIONREAD, &n) == 0, "FIONREAD on a pipe");
		struct ifreq ifr;
		memset(&ifr, 0, sizeof ifr);
		strcpy(ifr.ifr_name, "lo");
		CHECK(ioctl(sk, SIOCGIFFLAGS, &ifr) == 0 || errno == ENODEV, "SIOCGIFFLAGS on a socket");
		char c = 'x';
		DENIED(ioctl(s, TIOCSTI, &c), EPERM, "TIOCSTI");
		unsigned char sub = 2;
		DENIED(ioctl(s, TIOCLINUX, &sub), EPERM, "TIOCLINUX");
		DENIED(ioctl(s, 0x4B3B /* KDGETMODE */, &n), EPERM, "KDGETMODE");
		DENIED(ioctl(s, 0x7f00, 0), EPERM, "an unknown command");
		_exit(fails ? 1 : 0);
	}
	sess_reap((pid_t)pid);
	close((int)sfd);
	fflush(stdout);
	dup2(2, 1);                       /* the verdict on stderr; the session's lines came through the pipe */
	close(out[1]);
	char buf[2048];
	ssize_t r = read(out[0], buf, sizeof buf);
	if (r > 0) fwrite(buf, 1, (size_t)r, stdout);
	/* outside: unchanged (KDGETMODE on a pty is ENOTTY or EINVAL there, not EPERM) */
	errno = 0;
	int n;
	CHECK(ioctl(s, TCGETS, &(struct termios){0}) == 0, "TCGETS outside");
	CHECK(ioctl(s, 0x4B3B, &n) == -1 && errno != EPERM, "KDGETMODE outside is not the session's EPERM");
	return finish();
}
