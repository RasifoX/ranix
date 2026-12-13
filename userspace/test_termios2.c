/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * termios2 (TCGETS2/TCSETS2/TCSETSW2/TCSETSF2) on a pty and on a console VT,
 * as Linux: the flags as TCGETS gives them, c_ispeed/c_ospeed the baud of
 * CBAUD (38400 by default); a BOTHER speed is kept on a pty, while a VT,
 * which has no line speed, stays B38400 (both as Linux 5.15 measured).
 * glibc 2.42 (Arch) does tcgetattr through TCGETS2: without it systemd could
 * not set up a getty's terminal ("Failed at step STDIN ... ENOTTY").
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <asm/termbits.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef TCGETS2   /* older headers: the numbers from the struct, as asm/ioctls.h */
#define TCGETS2  _IOR('T', 0x2A, struct termios2)
#define TCSETS2  _IOW('T', 0x2B, struct termios2)
#define TCSETSW2 _IOW('T', 0x2C, struct termios2)
#define TCSETSF2 _IOW('T', 0x2D, struct termios2)
#endif
static int bad;
static void check(int fd, const char *what, int keeps_speed)
{
	struct termios2 t;
	struct termios o;
	memset(&t, 0, sizeof t);
	if (ioctl(fd, TCGETS2, &t)) { printf("FAIL %s TCGETS2: %s\n", what, strerror(errno)); bad = 1; return; }
	if (ioctl(fd, TCGETS, &o) || o.c_cflag != t.c_cflag || o.c_lflag != t.c_lflag) { printf("FAIL %s flags differ from TCGETS\n", what); bad = 1; }
	if ((t.c_cflag & CBAUD) == B38400 && (t.c_ispeed != 38400 || t.c_ospeed != 38400)) {
		printf("FAIL %s speeds %u/%u for B38400\n", what, t.c_ispeed, t.c_ospeed); bad = 1;
	}
	struct termios2 s = t;
	s.c_cflag = (s.c_cflag & ~CBAUD) | BOTHER;
	s.c_ispeed = s.c_ospeed = 115200;
	if (ioctl(fd, TCSETS2, &s)) { printf("FAIL %s TCSETS2: %s\n", what, strerror(errno)); bad = 1; return; }
	struct termios2 g;
	memset(&g, 0, sizeof g);
	int kept = !ioctl(fd, TCGETS2, &g) && (g.c_cflag & CBAUD) == BOTHER && g.c_ospeed == 115200 && g.c_ispeed == 115200;
	int stayed = (g.c_cflag & CBAUD) == B38400 && g.c_ospeed == 38400 && g.c_ispeed == 38400;
	if (keeps_speed ? !kept : !stayed) {   /* a pty keeps a speed; a VT has none and stays B38400 */
		printf("FAIL %s after BOTHER 115200: cflag %o speeds %u/%u\n", what, g.c_cflag & CBAUD, g.c_ispeed, g.c_ospeed); bad = 1;
	}
	if (ioctl(fd, TCSETSW2, &t) || ioctl(fd, TCSETSF2, &t)) { printf("FAIL %s TCSETSW2/F2: %s\n", what, strerror(errno)); bad = 1; }
}

int main(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL openpt\nFAIL\n"); return 1; }
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (s < 0) { printf("FAIL open slave\nFAIL\n"); return 1; }
	check(s, "pty slave", 1);
	int vt = open("/dev/tty2", O_RDWR | O_NOCTTY);   /* a VT, where there are any (root) */
	if (vt >= 0) { check(vt, "tty2", 0); close(vt); }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
