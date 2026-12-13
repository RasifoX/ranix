/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Virtual terminals, as on Linux: tty2 and tty3 are separate terminals (one
 * in raw mode leaves the other canonical), VT_ACTIVATE brings one in front,
 * VT_WAITACTIVE returns once it is, VT_GETSTATE and /sys/class/tty/tty0/active
 * name it, and the first comes back. Ranix had one shared line: Alpine's six
 * gettys read the same keys. Root. FAIL lines, then OK or FAIL. */
#include <errno.h>
#include <fcntl.h>
#include <linux/vt.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static int bad;
static int front(int fd)
{
	struct vt_stat st;
	return ioctl(fd, VT_GETSTATE, &st) ? -1 : st.v_active;
}
static void sys_active(const char *want)
{
	char b[16] = "";
	int fd = open("/sys/class/tty/tty0/active", O_RDONLY);
	if (fd >= 0) { ssize_t n = read(fd, b, sizeof b - 1); if (n > 0) b[n] = 0; close(fd); }
	if (strncmp(b, want, strlen(want)) || b[strlen(want)] != '\n') { printf("FAIL sysfs active '%s' want %s\n", b, want); bad = 1; }
}

int main(void)
{
	int t2 = open("/dev/tty2", O_RDWR | O_NOCTTY), t3 = open("/dev/tty3", O_RDWR | O_NOCTTY);
	if (t2 < 0 || t3 < 0) { printf("FAIL open: %s\nFAIL\n", strerror(errno)); return 1; }
	struct termios a, b;
	tcgetattr(t2, &a);
	struct termios raw = a;
	cfmakeraw(&raw);
	tcsetattr(t2, TCSANOW, &raw);
	tcgetattr(t3, &b);
	if (!(b.c_lflag & ICANON)) { printf("FAIL tty3 lost ICANON with tty2\n"); bad = 1; }
	tcsetattr(t2, TCSANOW, &a);

	int was = front(t2);
	if (was < 1) { printf("FAIL VT_GETSTATE: %s\n", strerror(errno)); bad = 1; was = 1; }
	int to = was == 3 ? 2 : 3;
	char name[16];
	if (ioctl(t2, VT_ACTIVATE, to) || ioctl(t2, VT_WAITACTIVE, to)) { printf("FAIL VT_ACTIVATE %d: %s\n", to, strerror(errno)); bad = 1; }
	else {
		if (front(t2) != to) { printf("FAIL front %d want %d\n", front(t2), to); bad = 1; }
		snprintf(name, sizeof name, "tty%d", to);
		sys_active(name);
	}
	if (ioctl(t2, VT_ACTIVATE, was) || ioctl(t2, VT_WAITACTIVE, was)) { printf("FAIL back to %d: %s\n", was, strerror(errno)); bad = 1; }
	if (front(t2) != was) { printf("FAIL not back: %d\n", front(t2)); bad = 1; }
	snprintf(name, sizeof name, "tty%d", was);
	sys_active(name);
	errno = 0;
	if (ioctl(t2, VT_ACTIVATE, 0) == 0 || errno != ENXIO) { printf("FAIL VT_ACTIVATE 0: %s\n", strerror(errno)); bad = 1; }
	close(t2); close(t3);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
