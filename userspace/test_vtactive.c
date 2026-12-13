/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * /sys/class/tty/tty0/active can be watched for VT switches, as Linux's
 * vt.c does sysfs_notify on it: an open that has read it polls with no
 * POLLPRI; after VT_ACTIVATE it polls POLLPRI|POLLERR and reads the new
 * VT; read again (from 0) the mark clears. systemd-logind watches it so
 * to start a getty on the VT brought in front (autovt@ttyN): under X,
 * Ctrl+Alt+F2 showed an empty VT. And a VT is in use (VT_GETSTATE's
 * v_state) while a file has it open, not once opened: logind opens all six
 * at start, and they looked busy for ever (vt_is_busy), so no getty.
 * Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <linux/vt.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int bad;
static int pri(int fd)
{
	struct pollfd p = { fd, POLLPRI, 0 };
	return poll(&p, 1, 200) > 0 && (p.revents & POLLPRI);
}
static void rd(int fd, char *b)
{
	ssize_t n = pread(fd, b, 15, 0);
	b[n > 0 ? n : 0] = 0;
}

int main(void)
{
	int t = open("/dev/tty6", O_RDWR | O_NOCTTY);
	int a = open("/sys/class/tty/tty0/active", O_RDONLY);
	if (t < 0 || a < 0) { printf("FAIL open\nFAIL\n"); return 1; }
	struct vt_stat st;
	ioctl(t, VT_GETSTATE, &st);
	int was = st.v_active, to = was == 6 ? 5 : 6;
	char b[16];
	rd(a, b);
	if (pri(a)) { printf("FAIL POLLPRI before any switch\n"); bad = 1; }
	ioctl(t, VT_ACTIVATE, to);
	ioctl(t, VT_WAITACTIVE, to);
	if (!pri(a)) { printf("FAIL no POLLPRI after the switch\n"); bad = 1; }
	rd(a, b);
	char want[8];
	snprintf(want, sizeof want, "tty%d\n", to);
	if (strcmp(b, want)) { printf("FAIL active says %s want %s", b, want); bad = 1; }
	if (pri(a)) { printf("FAIL POLLPRI after reading the change\n"); bad = 1; }
	int r1 = ioctl(t, VT_ACTIVATE, was), r2 = ioctl(t, VT_WAITACTIVE, was);
	ioctl(t, VT_GETSTATE, &st);
	if (st.v_active != was) { printf("FAIL back to tty%d: %d %d, front %d\n", was, r1, r2, st.v_active); bad = 1; }
	/* tty3: open, in use; closed, not (nobody else keeps it open in a test run) */
	ioctl(t, VT_GETSTATE, &st);
	if (!(st.v_state & (1 << 3))) {
		int t3 = open("/dev/tty3", O_RDWR | O_NOCTTY);
		ioctl(t, VT_GETSTATE, &st);
		if (!(st.v_state & (1 << 3))) { printf("FAIL tty3 open but not in use (%x)\n", st.v_state); bad = 1; }
		close(t3);
		ioctl(t, VT_GETSTATE, &st);
		if (st.v_state & (1 << 3)) { printf("FAIL tty3 closed but still in use (%x)\n", st.v_state); bad = 1; }
	} else printf("note: tty3 already open elsewhere, open count not checked\n");
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
