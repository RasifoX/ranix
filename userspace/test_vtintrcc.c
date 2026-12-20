/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The signal characters come from the terminal's c_cc table, not from the
 * keys: after `stty intr ^X` Ctrl-X sends SIGINT and Ctrl-C is a plain byte,
 * typed on the console keyboard (scancodes through /dev/input/rawkbd, left
 * and right Ctrl) or written to a pty's master; with intr undefined (0)
 * nothing interrupts. Usage: test_vtintrcc [VT, default 1]. Root. FAIL
 * lines, then OK. */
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
#include <time.h>
#include <unistd.h>

#define VT_GETSTATE 0x5603
#define VT_ACTIVATE 0x5606
#define VT_WAITACTIVE 0x5607
struct vt_stat { unsigned short active, signal, state; };

static int bad, fd, master = -1;

static void ms(int n)
{
	struct timespec ts = { n / 1000, (n % 1000) * 1000000L };
	nanosleep(&ts, 0);
}

/* Ctrl (left, or right with E0) around one key: set 1 scancodes */
static int kbd_ctrl(unsigned char sc, int right)
{
	unsigned char b[6];
	int n = 0;
	if (right) b[n++] = 0xe0;
	b[n++] = 0x1d; b[n++] = sc; b[n++] = (unsigned char)(sc | 0x80);
	if (right) b[n++] = 0xe0;
	b[n++] = 0x9d;
	int k = open("/dev/input/rawkbd", O_WRONLY);
	if (k < 0) return -1;
	int r = write(k, b, (size_t)n) == n ? 0 : -1;
	close(k);
	return r;
}

/* scancodes of the letters used here */
static unsigned char sc_of(char c) { return c == 3 ? 0x2e : c == 0x18 ? 0x2d : 0; }

static void set_cc(cc_t intr)
{
	struct termios t;
	tcgetattr(fd, &t);
	t.c_lflag |= ISIG;
	t.c_lflag &= ~(ICANON | ECHO);
	t.c_cc[VINTR] = intr;
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	tcsetattr(fd, TCSANOW, &t);
}

/* A child in its own foreground group reads the terminal; ch goes in by
 * the keyboard (how 1 left Ctrl, 2 right Ctrl) or the pty master (0). want_sig:
 * it must die of SIGINT; else it must read ch as a byte. */
static void one(const char *what, char ch, int how, int want_sig)
{
	tcflush(fd, TCIFLUSH);
	int go[2];
	if (pipe(go)) return;
	pid_t c = fork();
	if (c == 0) {
		setpgid(0, 0);
		signal(SIGINT, SIG_DFL);
		char b[8];
		close(go[1]);
		if (read(go[0], b, 1) != 1) _exit(4);
		if (read(fd, b, 1) == 1) _exit((unsigned char)b[0]);
		_exit(5);
	}
	close(go[0]);
	setpgid(c, c);
	if (tcsetpgrp(fd, c)) { printf("FAIL %s: tcsetpgrp: %s\n", what, strerror(errno)); bad = 1; }
	if (write(go[1], "g", 1) != 1) bad = 1;
	close(go[1]);
	ms(150);
	int r = how ? kbd_ctrl(sc_of(ch), how == 2) : (write(master, &ch, 1) == 1 ? 0 : -1);
	if (r) { printf("FAIL %s: inject: %s\n", what, strerror(errno)); bad = 1; }
	int st = -1;
	for (int i = 0; i < 200; i++) {
		if (waitpid(c, &st, WNOHANG) == c) break;
		st = -1;
		ms(10);
	}
	int ok = want_sig ? st != -1 && WIFSIGNALED(st) && WTERMSIG(st) == SIGINT
	                  : st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == (unsigned char)ch;
	if (!ok) { printf("FAIL %s: child status %#x\n", what, st); bad = 1; }
	if (st == -1) { kill(c, SIGKILL); waitpid(c, &st, 0); }
	tcsetpgrp(fd, getpgrp());
}

static void cases(int how, const char *where)
{
	char n[96];
	set_cc(0x18);
	snprintf(n, sizeof n, "%s: intr ^X, ^X interrupts", where); one(n, 0x18, how, 1);
	snprintf(n, sizeof n, "%s: intr ^X, ^C is a byte", where);  one(n, 3, how, 0);
	set_cc(0);
	snprintf(n, sizeof n, "%s: intr undefined, ^C is a byte", where); one(n, 3, how, 0);
	set_cc(3);
	snprintf(n, sizeof n, "%s: intr ^C again", where); one(n, 3, how, 1);
}

static int session(const char *path, int steal, int (*body)(void))
{
	pid_t s = fork();
	if (s == 0) {
		setsid();
		signal(SIGTTOU, SIG_IGN);
		fd = open(path, O_RDWR | O_NOCTTY);
		if (fd < 0) { printf("FAIL open %s: %s\n", path, strerror(errno)); _exit(1); }
		if (ioctl(fd, TIOCSCTTY, steal)) { printf("FAIL TIOCSCTTY %s: %s\n", path, strerror(errno)); _exit(1); }
		struct termios saved;
		tcgetattr(fd, &saved);
		int r = body();
		tcflush(fd, TCIFLUSH);
		tcsetattr(fd, TCSANOW, &saved);
		_exit(r || bad);
	}
	int st = 0;
	waitpid(s, &st, 0);
	return WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : 1;
}

static int pty_body(void) { cases(0, "pty"); return 0; }

static int vt_body(void)
{
	struct vt_stat vs;
	if (access("/dev/input/rawkbd", W_OK) || ioctl(fd, VT_GETSTATE, &vs)) {
		printf("  (no console keyboard door: keyboard cases skipped)\n");
		return 0;
	}
	int vt = 0;
	sscanf(ttyname(fd) ? ttyname(fd) : "", "/dev/tty%d", &vt);
	ioctl(fd, VT_ACTIVATE, vt);
	ioctl(fd, VT_WAITACTIVE, vt);
	cases(1, "keyboard, left Ctrl");
	cases(2, "keyboard, right Ctrl");
	ioctl(fd, VT_ACTIVATE, vs.active);
	ioctl(fd, VT_WAITACTIVE, vs.active);
	return 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, 0, _IONBF, 0);
	int vt = argc > 1 ? atoi(argv[1]) : 1;
	char path[32];
	snprintf(path, sizeof path, "/dev/tty%d", vt < 1 ? 1 : vt);
	master = posix_openpt(O_RDWR | O_NOCTTY);
	if (master < 0 || grantpt(master) || unlockpt(master)) { printf("FAIL openpt: %s\n", strerror(errno)); return 1; }
	int r = session(ptsname(master), 0, pty_body);
	if (access(path, F_OK) == 0) r |= session(path, argc > 1 ? 0 : 1, vt_body);
	printf(r ? "FAIL\n" : "OK\n");
	return r;
}
