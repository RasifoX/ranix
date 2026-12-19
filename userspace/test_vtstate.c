/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * VT_GETSTATE, VT_ACTIVATE, VT_WAITACTIVE, KDGKBMODE and KDSKBMODE as
 * Linux's vt_ioctl answers them:
 *  - VT_GETSTATE writes v_active and v_state (bit 0 tty0, bit n VT n open)
 *    and leaves v_signal, between them, as it was.
 *  - VT_ACTIVATE and VT_WAITACTIVE say ENXIO for 0 and above 63; waiting for
 *    the VT in front returns at once, waiting for another is cut short by a
 *    signal with EINTR (a SA_RESTART handler too).
 *  - The ones that change something (VT_ACTIVATE, VT_WAITACTIVE, KDSKBMODE)
 *    need the caller's controlling terminal to be that very VT, or
 *    CAP_SYS_TTY_CONFIG: a controlling terminal on another VT is EPERM.
 *    KDGKBMODE and VT_GETSTATE need nothing.
 *  - KDSKBMODE takes K_RAW, K_XLATE, K_MEDIUMRAW, K_UNICODE, K_OFF, else
 *    EINVAL, and drops the input not read yet; KDGKBMODE gives it back.
 *  - VT_ACTIVATE away from a VT in KD_GRAPHICS with VT_AUTO switches
 *    nothing and still returns 0 (set_console's answer is not passed on).
 *
 * Usage: test_vtstate [A B [noswitch]]: A becomes the controlling terminal
 * of a new session, B is another VT (5 and 6). Without noswitch A is
 * brought in front for the switching checks and the VT that was in front
 * gets the screen back. Root. FAIL lines, then OK.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

#define KDSETMODE     0x4B3A
#define KD_TEXT       0
#define KD_GRAPHICS   1
#define KDGKBMODE     0x4B44
#define KDSKBMODE     0x4B45
#define K_RAW         0
#define K_XLATE       1
#define K_OFF         4
#define VT_GETSTATE   0x5603
#define VT_ACTIVATE   0x5606
#define VT_WAITACTIVE 0x5607
struct vt_stat { unsigned short active, signal, state; };

static int bad;

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); bad = 1; } } while (0)

/* -errno of an ioctl, 0 on success */
static int io(int fd, unsigned long cmd, unsigned long arg)
{
	return ioctl(fd, cmd, arg) ? -errno : 0;
}

static int front(int fd)
{
	struct vt_stat s = { 0, 0, 0 };
	ioctl(fd, VT_GETSTATE, &s);
	return s.active;
}

static void on_alarm(int sig) { (void)sig; }

static void checks_any(int fa, int fb, int a, int b)
{
	struct vt_stat s = { 0xaaaa, 0x5a5a, 0xaaaa };
	CHECK(!io(fb, VT_GETSTATE, (unsigned long)&s), "VT_GETSTATE");
	CHECK(s.signal == 0x5a5a, "VT_GETSTATE wrote v_signal (%#x)", s.signal);
	CHECK(s.active >= 1 && s.active < 64, "VT_GETSTATE v_active %d", s.active);
	CHECK((s.state & 1) && (s.state & (1u << a)) && (s.state & (1u << b)),
	      "VT_GETSTATE v_state %#x lacks tty0, tty%d or tty%d", s.state, a, b);

	CHECK(io(fa, VT_ACTIVATE, 0) == -ENXIO, "VT_ACTIVATE 0: %d", io(fa, VT_ACTIVATE, 0));
	CHECK(io(fa, VT_ACTIVATE, 64) == -ENXIO, "VT_ACTIVATE 64");
	CHECK(io(fa, VT_WAITACTIVE, 0) == -ENXIO, "VT_WAITACTIVE 0");
	CHECK(io(fa, VT_WAITACTIVE, 64) == -ENXIO, "VT_WAITACTIVE 64");
	CHECK(io(fa, VT_WAITACTIVE, s.active) == 0, "VT_WAITACTIVE for the VT in front");

	/* waiting for B, which nobody brings in front: a signal ends it */
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_alarm;
	sa.sa_flags = SA_RESTART;
	sigaction(SIGALRM, &sa, 0);
	alarm(1);
	int r = io(fa, VT_WAITACTIVE, b);
	alarm(0);
	CHECK(r == -EINTR, "VT_WAITACTIVE %d under a SA_RESTART alarm: %d, want -EINTR", b, r);

	/* keyboard mode of B: set, read back, bad value, input dropped */
	int m0 = -1, m = -1;
	CHECK(!io(fb, KDGKBMODE, (unsigned long)&m0) && m0 >= 0 && m0 <= K_OFF, "KDGKBMODE %d", m0);
	CHECK(!io(fb, KDSKBMODE, K_RAW), "KDSKBMODE K_RAW");
	CHECK(!io(fb, KDGKBMODE, (unsigned long)&m) && m == K_RAW, "KDGKBMODE after K_RAW: %d", m);
	CHECK(io(fb, KDSKBMODE, 5) == -EINVAL, "KDSKBMODE 5");
	CHECK(io(fb, KDSKBMODE, 99) == -EINVAL, "KDSKBMODE 99");
	CHECK(!io(fb, KDSKBMODE, m0), "KDSKBMODE back to %d", m0);

	/* non-canonical, so FIONREAD counts bytes and not whole lines */
	struct termios t0, t;
	tcgetattr(fa, &t0);
	t = t0;
	t.c_lflag &= ~(ICANON | ECHO);
	tcsetattr(fa, TCSANOW, &t);
	char c = 'x';
	int n = -1;
	ioctl(fa, TIOCSTI, &c); ioctl(fa, TIOCSTI, &c);
	ioctl(fa, FIONREAD, &n);
	CHECK(n == 2, "TIOCSTI gave %d bytes, want 2", n);
	int ma = -1;
	ioctl(fa, KDGKBMODE, &ma);
	CHECK(!io(fa, KDSKBMODE, ma), "KDSKBMODE %d on tty%d", ma, a);
	n = -1;
	ioctl(fa, FIONREAD, &n);
	CHECK(n == 0, "KDSKBMODE left %d bytes of input, want 0", n);
	tcsetattr(fa, TCSANOW, &t0);
}

/* As nobody: only the controlling terminal's own VT may be changed */
static void checks_unprivileged(int fa, int fb, int a, int b)
{
	pid_t c = fork();
	if (c == 0) {
		if (setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534)) _exit(9);
		int act = front(fb);
		int m = -1, k = 0;
		struct vt_stat s;
		if (io(fb, KDGKBMODE, (unsigned long)&m)) { printf("FAIL nobody: KDGKBMODE on tty%d\n", b); k = 1; }
		if (io(fb, VT_GETSTATE, (unsigned long)&s)) { printf("FAIL nobody: VT_GETSTATE on tty%d\n", b); k = 1; }
		int r = io(fb, KDSKBMODE, m);
		if (r != -EPERM) { printf("FAIL nobody: KDSKBMODE on tty%d: %d, want -EPERM\n", b, r); k = 1; }
		r = io(fb, VT_ACTIVATE, act);
		if (r != -EPERM) { printf("FAIL nobody: VT_ACTIVATE on tty%d: %d, want -EPERM\n", b, r); k = 1; }
		r = io(fb, VT_WAITACTIVE, act);
		if (r != -EPERM) { printf("FAIL nobody: VT_WAITACTIVE on tty%d: %d, want -EPERM\n", b, r); k = 1; }
		r = io(fa, VT_WAITACTIVE, act);
		if (r) { printf("FAIL nobody: VT_WAITACTIVE on its own tty%d: %d\n", a, r); k = 1; }
		ioctl(fa, KDGKBMODE, &m);
		r = io(fa, KDSKBMODE, m);
		if (r) { printf("FAIL nobody: KDSKBMODE on its own tty%d: %d\n", a, r); k = 1; }
		_exit(k);
	}
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "unprivileged checks (status %#x)", st);
}

/* A in front: switching to B and back, and no switch away from KD_GRAPHICS */
static void checks_switch(int fa, int a, int b)
{
	int was = front(fa);
	CHECK(!io(fa, VT_ACTIVATE, a) && !io(fa, VT_WAITACTIVE, a), "bring tty%d in front", a);
	CHECK(front(fa) == a, "tty%d not in front (%d)", a, front(fa));
	CHECK(!io(fa, VT_ACTIVATE, b) && !io(fa, VT_WAITACTIVE, b), "switch to tty%d", b);
	CHECK(front(fa) == b, "VT_GETSTATE after the switch: %d, want %d", front(fa), b);
	CHECK(!io(fa, VT_ACTIVATE, a) && !io(fa, VT_WAITACTIVE, a), "switch back to tty%d", a);

	CHECK(!io(fa, KDSETMODE, KD_GRAPHICS), "KDSETMODE KD_GRAPHICS");
	int r = io(fa, VT_ACTIVATE, b);
	CHECK(r == 0, "VT_ACTIVATE away from KD_GRAPHICS: %d, want 0", r);
	usleep(200000);
	CHECK(front(fa) == a, "VT_ACTIVATE away from KD_GRAPHICS switched (front %d)", front(fa));
	ioctl(fa, KDSETMODE, KD_TEXT);
	if (was != a) { ioctl(fa, VT_ACTIVATE, was); ioctl(fa, VT_WAITACTIVE, was); }
}

int main(int argc, char **argv)
{
	int a = argc > 2 ? atoi(argv[1]) : 5, b = argc > 2 ? atoi(argv[2]) : 6;
	int noswitch = argc > 3 && !strcmp(argv[3], "noswitch");
	setvbuf(stdout, 0, _IONBF, 0);
	pid_t s = fork();
	if (s == 0) {
		setsid();
		char pa[32], pb[32];
		snprintf(pa, sizeof pa, "/dev/tty%d", a);
		snprintf(pb, sizeof pb, "/dev/tty%d", b);
		int fa = open(pa, O_RDWR), fb = open(pb, O_RDWR | O_NOCTTY);
		if (fa < 0 || fb < 0) { printf("FAIL open %s %s: %s\n", pa, pb, strerror(errno)); _exit(1); }
		if (ioctl(fa, TIOCSCTTY, 0) && errno != EPERM) printf("note: TIOCSCTTY: %s\n", strerror(errno));
		tcflush(fa, TCIFLUSH);
		checks_any(fa, fb, a, b);
		checks_unprivileged(fa, fb, a, b);
		if (!noswitch) checks_switch(fa, a, b);
		tcflush(fa, TCIFLUSH);
		_exit(bad);
	}
	int st = 0;
	waitpid(s, &st, 0);
	printf(WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "OK\n" : "FAIL\n");
	return 0;
}
