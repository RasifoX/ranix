/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * pty packet mode (TIOCPKT), as Linux: TIOCGPKT reads it back, a master read
 * returns TIOCPKT_DATA (0) and then what the slave wrote, the slave flushing
 * its input is a lone TIOCPKT_FLUSHREAD status byte for the master (Linux
 * 5.15 measured), and off
 * again the bytes come bare. VTE (XFCE's and GNOME's terminals) turns it on
 * before it starts the shell. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static ssize_t rd(int m, char *b, size_t n)
{
	struct pollfd p = { .fd = m, .events = POLLIN | POLLPRI };
	if (poll(&p, 1, 1000) != 1) return -2;
	return read(m, b, n);
}

int main(void)
{
	int bad = 0, on = 1, got = -1;
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL openpt\nFAIL\n"); return 1; }
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (s < 0) { printf("FAIL open slave\nFAIL\n"); return 1; }
	struct termios t; tcgetattr(s, &t); cfmakeraw(&t); tcsetattr(s, TCSANOW, &t);
	if (ioctl(m, TIOCPKT, &on)) { printf("FAIL TIOCPKT: %s\n", strerror(errno)); bad = 1; }
	if (ioctl(m, TIOCGPKT, &got) || got != 1) { printf("FAIL TIOCGPKT %d\n", got); bad = 1; }
	char b[32];
	if (write(s, "ab", 2) != 2) bad = 1;
	ssize_t n = rd(m, b, sizeof b);
	if (n != 3 || b[0] != 0 || b[1] != 'a' || b[2] != 'b') { printf("FAIL packet data read %zd [%d]\n", n, n > 0 ? b[0] : -1); bad = 1; }
	if (write(m, "xy", 2) != 2) bad = 1;
	usleep(50000);
	tcflush(s, TCIFLUSH);
	n = rd(m, b, sizeof b);
	if (n != 1 || !(b[0] & TIOCPKT_FLUSHREAD)) { printf("FAIL flush status read %zd [0x%x]\n", n, n > 0 ? (unsigned char)b[0] : 0); bad = 1; }
	on = 0;
	ioctl(m, TIOCPKT, &on);
	if (write(s, "c", 1) != 1) bad = 1;
	n = rd(m, b, sizeof b);
	if (n != 1 || b[0] != 'c') { printf("FAIL bare read after off %zd\n", n); bad = 1; }
	close(s); close(m);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
