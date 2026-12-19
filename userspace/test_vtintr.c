/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Ctrl-C, Ctrl-\ and Ctrl-Z on a virtual terminal, as Linux's n_tty does
 * them: with ISIG set the line discipline sends SIGINT, SIGQUIT or SIGTSTP
 * to the terminal's foreground process group, whether that group reads the
 * terminal or not, in canonical mode and in a non-canonical mode that keeps
 * ISIG. The signal drops the input not yet read (unless NOFLSH) and, with
 * ECHO and ECHOCTL, echoes "^C". With ISIG clear the byte is plain input.
 * TIOCSTI (root, or the terminal's own session) feeds a byte into that
 * terminal's input exactly as a typed key, so it reaches the same path; on
 * Ranix the keyboard itself is also tried through /dev/input/rawkbd.
 * A shell on tty1 could not interrupt apt or a sleep with Ctrl-C.
 *
 * Usage: test_vtintr [VT number, default 1]. Root. FAIL lines, then OK.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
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

static int bad, fd, vt;

static void ms(int n)
{
	struct timespec ts = { n / 1000, (n % 1000) * 1000000L };
	nanosleep(&ts, 0);
}

static int sti(const char *s)
{
	for (; *s; s++)
		if (ioctl(fd, TIOCSTI, s)) return -1;
	return 0;
}

/* Ctrl down, the key, key up, Ctrl up: set 1 scancodes as an i8042 gives them */
static int kbd_ctrl(unsigned char sc)
{
	unsigned char b[4] = { 0x1d, sc, (unsigned char)(sc | 0x80), 0x9d };
	int k = open("/dev/input/rawkbd", O_WRONLY);
	if (k < 0) return -1;
	int r = write(k, b, 4) == 4 ? 0 : -1;
	close(k);
	return r;
}

/* wait for c to stop or die, up to 3 s; its status or -1 */
static int wait_status(pid_t c)
{
	for (int i = 0; i < 300; i++) {
		int st;
		pid_t r = waitpid(c, &st, WNOHANG | WUNTRACED);
		if (r == c) return st;
		ms(10);
	}
	return -1;
}

static void set_lflag(tcflag_t on, tcflag_t off)
{
	struct termios t;
	tcgetattr(fd, &t);
	t.c_lflag |= on;
	t.c_lflag &= ~off;
	t.c_cc[VMIN] = 1;
	t.c_cc[VTIME] = 0;
	tcsetattr(fd, TCSANOW, &t);
}

static void quit_exit(int sig)
{
	_exit(100 + sig);
}

static volatile int ints;
static void count_int(int sig) { (void)sig; __atomic_add_fetch(&ints, 1, __ATOMIC_SEQ_CST); }
static void *sleeper(void *a) { (void)a; for (;;) pause(); return 0; }

/* how the child waits: pause, nanosleep (sleep(1) and apt's waits), a read
 * of the terminal, or two threads with a SIGINT handler that must run once */
enum { PAUSES, NAPS, READS, THREADS };

/* A child in its own foreground group gets byte ch, through TIOCSTI or the
 * keyboard; it must end by signal sig (stop for SIGTSTP). It starts waiting
 * only once it is the foreground group (else its read is a background one). */
static void one(const char *what, char ch, int sig, int how, int kbd)
{
	tcflush(fd, TCIFLUSH);
	int go[2];
	if (pipe(go)) return;
	pid_t c = fork();
	if (c == 0) {
		setpgid(0, 0);
		/* SIGQUIT's default dumps core, which a host's core handler may take
		 * seconds for: caught, it exits 100 + its number */
		signal(SIGINT, SIG_DFL); signal(SIGQUIT, quit_exit); signal(SIGTSTP, SIG_DFL);
		char b[8];
		close(go[1]);
		if (read(go[0], b, 1) != 1) _exit(4);
		if (how == THREADS) {
			pthread_t th;
			signal(SIGINT, count_int);
			pthread_create(&th, 0, sleeper, 0);
			while (!ints) ms(10);
			ms(300);
			_exit(50 + ints);
		}
		for (;;) {
			if (how == READS) { if (read(fd, b, sizeof b) > 0) _exit(3); }
			else if (how == NAPS) sleep(10);
			else pause();
		}
	}
	close(go[0]);
	setpgid(c, c);
	if (tcsetpgrp(fd, c)) { printf("FAIL %s: tcsetpgrp: %s\n", what, strerror(errno)); bad = 1; }
	if (write(go[1], "g", 1) != 1) bad = 1;
	close(go[1]);
	ms(150);
	int r;
	if (kbd) {
		static const char sc[128] = { [3] = 0x2e, [0x1c] = 0x2b, [0x1a] = 0x2c };
		r = kbd_ctrl((unsigned char)sc[(unsigned char)ch]);
	} else {
		char s[2] = { ch, 0 };
		r = sti(s);
	}
	if (r) { printf("FAIL %s: inject: %s\n", what, strerror(errno)); bad = 1; }
	int st = wait_status(c);
	int ok = how == THREADS ? st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 51
	       : sig == SIGTSTP ? st != -1 && WIFSTOPPED(st) && WSTOPSIG(st) == SIGTSTP
	       : sig == SIGQUIT ? st != -1 && WIFEXITED(st) && WEXITSTATUS(st) == 100 + SIGQUIT
	                        : st != -1 && WIFSIGNALED(st) && WTERMSIG(st) == sig;
	if (!ok) { printf("FAIL %s: child status %#x\n", what, st); bad = 1; }
	kill(c, SIGKILL);
	if (st == -1 || WIFSTOPPED(st)) waitpid(c, &st, 0);
	tcsetpgrp(fd, getpgrp());
}

int main(int argc, char **argv)
{
	vt = argc > 1 ? atoi(argv[1]) : 1;
	if (vt < 1) vt = 1;
	char path[32];
	snprintf(path, sizeof path, "/dev/tty%d", vt);
	setvbuf(stdout, 0, _IONBF, 0);

	pid_t s = fork();
	if (s == 0) {
		setsid();
		signal(SIGTTOU, SIG_IGN);
		fd = open(path, O_RDWR | O_NOCTTY);
		if (fd < 0) { printf("FAIL open %s: %s\n", path, strerror(errno)); _exit(1); }
		/* steal only our own default tty1 (a getty may hold it); a VT given
		 * by argument should be a free one */
		if (ioctl(fd, TIOCSCTTY, argc > 1 ? 0 : 1)) { printf("FAIL TIOCSCTTY: %s\n", strerror(errno)); _exit(1); }
		struct termios saved;
		tcgetattr(fd, &saved);
		set_lflag(ISIG | ICANON | ECHO | ECHOCTL, NOFLSH);

		one("^C canonical, child in pause", 3, SIGINT, PAUSES, 0);
		one("^C canonical, child in sleep", 3, SIGINT, NAPS, 0);
		one("^C canonical, child reading", 3, SIGINT, READS, 0);
		one("^C canonical, two threads, handler runs once", 3, SIGINT, THREADS, 0);
		one("^\\ canonical", 0x1c, SIGQUIT, PAUSES, 0);
		one("^Z canonical", 0x1a, SIGTSTP, NAPS, 0);
		set_lflag(ISIG, ICANON | ECHO);
		one("^C raw-ish (ISIG kept), child reading", 3, SIGINT, READS, 0);
		one("^Z raw-ish (ISIG kept), child in sleep", 0x1a, SIGTSTP, NAPS, 0);

		/* the signal drops input not read yet; NOFLSH keeps it */
		set_lflag(ISIG, ICANON | ECHO | NOFLSH);
		signal(SIGINT, SIG_IGN);
		int n = -1;
		sti("ab"); sti("\003"); ioctl(fd, FIONREAD, &n);
		if (n != 0) { printf("FAIL ^C left %d bytes of input, want 0\n", n); bad = 1; }
		set_lflag(ISIG | NOFLSH, ICANON | ECHO);
		tcflush(fd, TCIFLUSH);
		sti("ab"); sti("\003"); ioctl(fd, FIONREAD, &n);
		if (n != 2) { printf("FAIL ^C with NOFLSH left %d bytes, want 2\n", n); bad = 1; }

		/* no ISIG: ^C is a byte to read */
		set_lflag(0, ISIG | ICANON | ECHO);
		tcflush(fd, TCIFLUSH);
		signal(SIGINT, SIG_DFL);
		char b[4] = { 0 };
		sti("\003");
		int fl = fcntl(fd, F_GETFL);
		fcntl(fd, F_SETFL, fl | O_NONBLOCK);
		if (read(fd, b, sizeof b) != 1 || b[0] != 3) { printf("FAIL no ISIG: ^C not read as a byte\n"); bad = 1; }
		fcntl(fd, F_SETFL, fl);

		/* the keyboard (Ranix's raw scancode door) on the VT in front */
		struct vt_stat vs;
		if (access("/dev/input/rawkbd", W_OK) == 0 && !ioctl(fd, VT_GETSTATE, &vs)) {
			ioctl(fd, VT_ACTIVATE, vt);
			ioctl(fd, VT_WAITACTIVE, vt);
			set_lflag(ISIG | ICANON | ECHO, 0);
			one("keyboard Ctrl-C, child in sleep", 3, SIGINT, NAPS, 1);
			set_lflag(ISIG, ICANON | ECHO);
			one("keyboard Ctrl-C raw-ish, child reading", 3, SIGINT, READS, 1);
			one("keyboard Ctrl-Z, child in sleep", 0x1a, SIGTSTP, NAPS, 1);
			/* give the screen back to the VT that had it */
			ioctl(fd, VT_ACTIVATE, vs.active);
			ioctl(fd, VT_WAITACTIVE, vs.active);
		}
		tcflush(fd, TCIFLUSH);
		tcsetattr(fd, TCSANOW, &saved);
		_exit(bad);
	}
	int st = 0;
	waitpid(s, &st, 0);
	printf(WIFEXITED(st) && WEXITSTATUS(st) == 0 ? "OK\n" : "FAIL\n");
	return 0;
}
