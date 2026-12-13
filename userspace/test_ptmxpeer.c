/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * TIOCGPTPEER opens a pty master's slave and returns its descriptor, as Linux
 * 4.13+: the flags it takes are kept (O_CLOEXEC), the slave is the master's
 * own (ttyname of it is ptsname of the master), what is written on it reads
 * back on the master. VTE (XFCE's and GNOME's terminals) gives its
 * shell the terminal this way. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifndef TIOCGPTPEER
#define TIOCGPTPEER 0x5441
#endif

int main(void)
{
	int bad = 0;
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL posix_openpt\nFAIL\n"); return 1; }
	int s = ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
	if (s < 0) { printf("FAIL TIOCGPTPEER: %s\n", strerror(errno)); bad = 1; }
	else {
		if (!(fcntl(s, F_GETFD) & FD_CLOEXEC)) { printf("FAIL O_CLOEXEC not kept\n"); bad = 1; }
		char *tn = ttyname(s), *pn = ptsname(m);
		if (!tn || !pn || strcmp(tn, pn)) { printf("FAIL ttyname %s, ptsname %s\n", tn ? tn : "-", pn ? pn : "-"); bad = 1; }
		if (write(s, "hi\n", 3) != 3) { printf("FAIL write slave\n"); bad = 1; }
		struct pollfd p = { .fd = m, .events = POLLIN };
		char b[16] = {0};
		if (poll(&p, 1, 1000) != 1 || read(m, b, sizeof b - 1) <= 0 || strncmp(b, "hi", 2)) { printf("FAIL master read '%s'\n", b); bad = 1; }
		close(s);
	}
	close(m);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
