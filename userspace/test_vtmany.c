/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The last virtual terminal, tty63 (console(4), ioctl_vt(2)): opened, brought in
 * front, written to, and the one before it back in front. VT_GETSTATE has room for
 * VTs 1 to 15 only and must not say anything of it. "in front" or FAIL. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VT_GETSTATE   0x5603
#define VT_ACTIVATE   0x5606
#define VT_WAITACTIVE 0x5607
struct vt_stat { unsigned short active, signal, state; };

int main(void)
{
	struct vt_stat was, now, with;
	char back[8] = "";
	int a = open("/dev/tty0", O_RDWR | O_NOCTTY);
	if (a < 0 || ioctl(a, VT_GETSTATE, &was)) { puts("FAIL tty0"); return 1; }
	int t = open("/dev/tty63", O_RDWR | O_NOCTTY);
	if (t < 0) { puts("FAIL open tty63"); return 1; }
	int bad = ioctl(t, VT_GETSTATE, &with) || with.state != was.state;
	if (bad) printf("FAIL state 0x%x, before 0x%x\n", with.state, was.state);
	if (ioctl(t, VT_ACTIVATE, 63) || ioctl(t, VT_WAITACTIVE, 63) || ioctl(t, VT_GETSTATE, &now) || now.active != 63) { puts("FAIL activate"); bad = 1; }
	if (write(t, "tty63\r\n", 7) != 7) { puts("FAIL write"); bad = 1; }
	int f = open("/sys/class/tty/tty0/active", O_RDONLY);
	if (f < 0 || read(f, back, 7) != 6 || memcmp(back, "tty63\n", 6)) { printf("FAIL active: %s\n", back); bad = 1; }
	if (ioctl(t, VT_ACTIVATE, was.active) || ioctl(t, VT_WAITACTIVE, was.active)) { puts("FAIL back"); bad = 1; }
	puts(bad ? "FAIL" : "in front");
	return bad;
}
