// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* The old struct termio ioctls on a pty, as Linux: TCGETA gives the low 16
 * bits of the termios flags, c_line and the first eight control characters;
 * TCSETA changes just those (the high flag bits stay); a NULL or bad address
 * is EFAULT and a regular file ENOTTY. Ranix answered ENOTTY on the pty (LTP
 * ioctl01). The line discipline: TIOCGETD N_TTY, TIOCSETD N_TTY taken and one
 * out of range EINVAL (ENOTTY broke LTP pty05). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

struct termio_ { unsigned short c_iflag, c_oflag, c_cflag, c_lflag; unsigned char c_line, c_cc[8]; };

int main(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) FAIL("posix_openpt: %s", strerror(errno));
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (s < 0) FAIL("open slave: %s", strerror(errno));
	struct termios t;
	struct termio_ o;
	if (tcgetattr(s, &t)) FAIL("tcgetattr");
	if (ioctl(s, TCGETA, &o)) FAIL("TCGETA: %s", strerror(errno));
	if (o.c_iflag != (unsigned short)t.c_iflag || o.c_oflag != (unsigned short)t.c_oflag ||
	    o.c_cflag != (unsigned short)t.c_cflag || o.c_lflag != (unsigned short)t.c_lflag)
		FAIL("TCGETA flags %#x/%#x/%#x/%#x, termios %#x/%#x/%#x/%#x", o.c_iflag, o.c_oflag, o.c_cflag, o.c_lflag,
		     t.c_iflag, t.c_oflag, t.c_cflag, t.c_lflag);
	if (o.c_cc[VINTR] != t.c_cc[VINTR] || o.c_cc[VMIN] != t.c_cc[VMIN]) FAIL("TCGETA c_cc differs from termios");

	o.c_lflag &= ~ECHO;
	o.c_cc[VINTR] = 5;
	if (ioctl(s, TCSETA, &o)) FAIL("TCSETA: %s", strerror(errno));
	struct termios t2;
	tcgetattr(s, &t2);
	if ((t2.c_lflag & ECHO) || t2.c_cc[VINTR] != 5) FAIL("TCSETA did not take: lflag %#x VINTR %d", t2.c_lflag, t2.c_cc[VINTR]);
	if ((t2.c_cflag & 0xffff0000u) != (t.c_cflag & 0xffff0000u)) FAIL("TCSETA changed the high cflag bits");
	if (t2.c_cc[VEOL2] != t.c_cc[VEOL2]) FAIL("TCSETA changed a control character past the eighth");

	errno = 0;
	if (ioctl(s, TCGETA, NULL) != -1 || errno != EFAULT) FAIL("TCGETA NULL: %s, Linux EFAULT", errno ? strerror(errno) : "taken");
	errno = 0;
	if (ioctl(s, TCSETA, NULL) != -1 || errno != EFAULT) FAIL("TCSETA NULL: %s, Linux EFAULT", errno ? strerror(errno) : "taken");
	int ld = -1;
	if (ioctl(s, TIOCGETD, &ld) || ld != 0) FAIL("TIOCGETD: %d (%s), Linux N_TTY", ld, strerror(errno));
	ld = 0;
	if (ioctl(m, TIOCSETD, &ld)) FAIL("TIOCSETD N_TTY: %s", strerror(errno));
	ld = 99;
	errno = 0;
	if (ioctl(m, TIOCSETD, &ld) != -1 || errno != EINVAL) FAIL("TIOCSETD 99: %s, Linux EINVAL", errno ? strerror(errno) : "taken");
	char path[] = "/tmp/termioXXXXXX";
	int r = mkstemp(path);
	if (r < 0) FAIL("mkstemp");
	unlink(path);
	errno = 0;
	if (ioctl(r, TCGETA, &o) != -1 || errno != ENOTTY) FAIL("TCGETA on a file: %s, Linux ENOTTY", errno ? strerror(errno) : "taken");
	puts("OK");
	return 0;
}
