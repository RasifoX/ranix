/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A machine's own serial port as a terminal, on a port nobody uses (default /dev/ttyS1) that
 * its UART loops back to itself (TIOCM_LOOP): what is written comes in again.
 * Raw bytes, speeds and frames, canonical editing and echo, flow control, a
 * signal character, the modem lines, exclusive use, hangup, TIOCGSERIAL, and the
 * port in /sys/class/tty and /proc/tty/drivers. With a second argument also a
 * carrier lost, which takes a cable: an emulated port always reports one. Runs on
 * Linux too. SKIP when the machine has no such port. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/serial.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#ifndef TIOCM_LOOP
#define TIOCM_LOOP 0x8000
#endif
#ifndef TIOCM_OUT2
#define TIOCM_OUT2 0x4000
#endif

static int bad;
static const char *dev = "/dev/ttyS1";
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf(" (errno %s)\n", strerror(errno)); bad = 1; } } while (0)

static void loop(int fd, int on)
{
	int m = TIOCM_LOOP;
	CHECK(ioctl(fd, on ? TIOCMBIS : TIOCMBIC, &m) == 0, "loop %d", on);
}

static void set(int fd, int raw, speed_t sp)
{
	struct termios t;
	tcgetattr(fd, &t);
	if (raw) cfmakeraw(&t);
	else {
		t.c_iflag = ICRNL;
		t.c_oflag = 0;
		t.c_lflag = ISIG | ICANON | ECHOE | ECHOK;
		t.c_cc[VINTR] = 3; t.c_cc[VERASE] = 127; t.c_cc[VEOF] = 4; t.c_cc[VKILL] = 21;
	}
	t.c_cflag |= CLOCAL | CREAD;
	cfsetspeed(&t, sp);
	CHECK(tcsetattr(fd, TCSAFLUSH, &t) == 0, "tcsetattr raw %d", raw);
}

/* up to n bytes, waiting ms for each */
static int get(int fd, char *b, int n, int ms)
{
	int k = 0;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	while (k < n && poll(&p, 1, ms) == 1) {
		int r = (int)read(fd, b + k, (size_t)(n - k));
		if (r <= 0) break;
		k += r;
	}
	return k;
}

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void raw_and_speeds(int fd)
{
	static const struct { speed_t s; int bps; } sp[] = { { B115200, 115200 }, { B9600, 9600 }, { B57600, 57600 } };
	char out[600], in[600];
	for (int i = 0; i < 600; i++) out[i] = (char)(i * 7);
	for (unsigned i = 0; i < 3; i++) {
		set(fd, 1, sp[i].s);
		struct termios t;
		tcgetattr(fd, &t);
		CHECK(cfgetospeed(&t) == sp[i].s, "speed %d not kept", sp[i].bps);
		int n = sp[i].bps == 9600 ? 100 : 600;
		memset(in, 0, sizeof in);
		CHECK(write(fd, out, (size_t)n) == n, "write %d", n);
		int got = get(fd, in, n, 1000);
		CHECK(got == n && memcmp(in, out, (size_t)n) == 0, "%d of %d bytes came back at %d", got, n, sp[i].bps);
		double t0 = now();
		CHECK(tcdrain(fd) == 0 && now() - t0 < 1.0, "tcdrain");
	}
	int q = -1;
	CHECK(ioctl(fd, TIOCOUTQ, &q) == 0 && q == 0, "TIOCOUTQ %d after a drain", q);
	set(fd, 1, B115200);
	CHECK(write(fd, "xyz", 3) == 3, "write");
	usleep(50000);
	CHECK(ioctl(fd, FIONREAD, &q) == 0 && q == 3, "FIONREAD %d, want 3", q);
	CHECK(tcflush(fd, TCIFLUSH) == 0 && ioctl(fd, FIONREAD, &q) == 0 && q == 0, "TCIFLUSH left %d", q);
	/* VMIN 0, VTIME 2: a read of nothing returns 0 after a fifth of a second */
	struct termios t;
	tcgetattr(fd, &t);
	t.c_cc[VMIN] = 0; t.c_cc[VTIME] = 2;
	tcsetattr(fd, TCSANOW, &t);
	double t0 = now();
	int r = (int)read(fd, in, 8);
	double dt = now() - t0;
	CHECK(r == 0 && dt > 0.15 && dt < 1.0, "VTIME: read %d after %.2f s", r, dt);
}

static void canonical(int fd)
{
	char b[64];
	set(fd, 0, B115200);
	CHECK(write(fd, "ab\177c", 4) == 4, "write");
	CHECK(get(fd, b, 8, 150) == 0, "an unended line was readable");
	CHECK(write(fd, "\r", 1) == 1, "write");
	int n = (int)get(fd, b, 3, 500);
	CHECK(n == 3 && memcmp(b, "ac\n", 3) == 0, "line \"%.*s\" (%d), want \"ac\\n\"", n, b, n);
	CHECK(write(fd, "\004", 1) == 1, "write");
	struct pollfd p = { .fd = fd, .events = POLLIN };
	CHECK(poll(&p, 1, 500) == 1 && read(fd, b, 8) == 0, "^D is not end of file");
	/* lines keep their ends: one read, one line, whatever ended it */
	CHECK(write(fd, "one\004two\r\004", 9) == 9, "write");
	usleep(50000);
	static const char *want[] = { "one", "two\n", "" };
	for (int i = 0; i < 3; i++) {
		n = poll(&p, 1, 500) == 1 ? (int)read(fd, b, sizeof b) : -1;
		CHECK(n == (int)strlen(want[i]) && !memcmp(b, want[i], strlen(want[i])), "read %d of three lines: %d", i, n);
	}
}

/* what a line is after the editing keys of IEXTEN */
static void edited(int fd, const char *in, const char *want)
{
	char b[64];
	CHECK(write(fd, in, strlen(in)) == (ssize_t)strlen(in), "write");
	int n = get(fd, b, (int)strlen(want), 500);
	CHECK(n == (int)strlen(want) && !memcmp(b, want, (size_t)n), "typed %zu bytes: \"%.*s\", want \"%s\"", strlen(in), n, b, want);
	tcflush(fd, TCIFLUSH);
}

static void extended(int fd)
{
	struct termios t;
	tcgetattr(fd, &t);
	t.c_lflag |= IEXTEN;
	t.c_cc[VWERASE] = 23; t.c_cc[VLNEXT] = 22; t.c_cc[VREPRINT] = 18;
	tcsetattr(fd, TCSANOW, &t);
	edited(fd, "one two-  \027x\r", "one x\n");
	edited(fd, "a\026\003b\026\177\r", "a\003b\177\n");
	/* a newline that was quoted ends no line */
	edited(fd, "a\026\nb\r", "a\nb\n");
}

/* ^S holds what the port sends, ^Q (sent although it is held) lets it go; so do
 * TCOOFF and TCOON */
static void flow(int fd)
{
	char b[16];
	struct termios t;
	set(fd, 1, B115200);
	tcgetattr(fd, &t);
	t.c_iflag |= IXON;
	t.c_cc[VSTART] = 17; t.c_cc[VSTOP] = 19;
	tcsetattr(fd, TCSANOW, &t);
	CHECK(write(fd, "\023", 1) == 1, "write");
	usleep(30000);
	CHECK(write(fd, "held", 4) == 4 && get(fd, b, 4, 150) == 0, "^S did not hold the output");
	CHECK(tcflow(fd, TCION) == 0, "TCION");
	int n = get(fd, b, 4, 500);
	CHECK(n == 4 && !memcmp(b, "held", 4), "%d bytes after ^Q", n);
	CHECK(tcflow(fd, TCOOFF) == 0 && write(fd, "prog", 4) == 4 && get(fd, b, 4, 150) == 0, "TCOOFF did not hold the output");
	CHECK(tcflow(fd, TCOON) == 0, "TCOON");
	n = get(fd, b, 4, 500);
	CHECK(n == 4 && !memcmp(b, "prog", 4), "%d bytes after TCOON", n);
	/* IXON off while held: it goes on */
	CHECK(write(fd, "\023", 1) == 1, "write");
	usleep(30000);
	CHECK(write(fd, "free", 4) == 4, "write");
	t.c_iflag &= ~(tcflag_t)IXON;
	tcsetattr(fd, TCSANOW, &t);
	n = get(fd, b, 4, 500);
	CHECK(n == 4 && !memcmp(b, "free", 4), "%d bytes after IXON went", n);
}

static volatile sig_atomic_t hups, ints;
static void on_sig(int s) { if (s == SIGHUP) hups = 1; else ints = 1; }

/* in a session of its own with the port as terminal: ^C arrives as SIGINT, and
 * the carrier going (the loop let go) as SIGHUP, after which the file is dead */
static void session(int with_drop)
{
	pid_t c = fork();
	if (!c) {
		char b;
		setsid();
		struct sigaction sa = { .sa_handler = on_sig };
		sigaction(SIGHUP, &sa, NULL);
		sigaction(SIGINT, &sa, NULL);
		int fd = open(dev, O_RDWR | O_NONBLOCK), m = TIOCM_LOOP | TIOCM_OUT2;
		if (fd < 0 || tcgetsid(fd) != getpid() || tcgetpgrp(fd) != getpid()) _exit(1);
		set(fd, 0, B115200);
		ioctl(fd, TIOCMBIS, &m);             /* looped: OUT2 is the carrier */
		usleep(20000);
		if (write(fd, "\003", 1) != 1) _exit(2);
		for (int i = 0; i < 100 && !ints; i++) usleep(10000);
		if (!ints) _exit(3);
		if (with_drop) {
			struct termios t;
			tcgetattr(fd, &t);
			t.c_cflag &= ~(tcflag_t)CLOCAL;
			tcsetattr(fd, TCSANOW, &t);
			m = TIOCM_LOOP;
			ioctl(fd, TIOCMBIC, &m);
		} else {
			if (vhangup()) _exit(4);
		}
		for (int i = 0; i < 100 && !hups; i++) usleep(10000);
		if (!hups) _exit(5);
		errno = 0;
		if (read(fd, &b, 1) != 0) _exit(6);
		if (write(fd, "x", 1) != -1 || errno != EIO) _exit(7);
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "session %s: step %d", with_drop ? "carrier" : "vhangup",
	      WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st));
}

static void names(int fd)
{
	struct serial_struct s;
	memset(&s, 0xff, sizeof s);
	CHECK(ioctl(fd, TIOCGSERIAL, &s) == 0 && s.type > 0 && s.baud_base > 0, "TIOCGSERIAL type %d base %d irq %d", s.type, s.baud_base, s.irq);
	struct stat st;
	fstat(fd, &st);
	char path[80], line[256], want[32];
	snprintf(path, sizeof path, "/sys/class/tty/%s/dev", dev + 5);
	snprintf(want, sizeof want, "%u:%u\n", major(st.st_rdev), minor(st.st_rdev));
	FILE *f = fopen(path, "r");
	CHECK(f && fgets(line, sizeof line, f) && !strcmp(line, want), "%s is not %s", path, want);
	if (f) fclose(f);
	int seen = 0;
	f = fopen("/proc/tty/drivers", "r");
	while (f && fgets(line, sizeof line, f)) {
		char node[40], kind[40];
		unsigned maj;
		if (sscanf(line, "%*s %39s %u %*s %39s", node, &maj, kind) == 3 && maj == major(st.st_rdev) &&
		    !strncmp(node, dev, strlen(node)) && !strcmp(kind, "serial")) seen = 1;
	}
	if (f) fclose(f);
	CHECK(seen, "/proc/tty/drivers has no line for %s", dev);
}

static void exclusive(int fd)
{
	CHECK(ioctl(fd, TIOCEXCL) == 0, "TIOCEXCL");
	pid_t c = fork();
	if (!c) {
		if (chmod(dev, 0666) || setgid(65534) || setuid(65534)) _exit(1);
		_exit(open(dev, O_RDWR | O_NONBLOCK) < 0 && errno == EBUSY ? 0 : 2);
	}
	int st = 0;
	waitpid(c, &st, 0);
	chmod(dev, 0660);
	CHECK(st == 0, "another user opened it under TIOCEXCL: %d", WEXITSTATUS(st));
	CHECK(ioctl(fd, TIOCNXCL) == 0, "TIOCNXCL");
}

static void modem_lines(int fd)
{
	int m = 0, v = TIOCM_RTS | TIOCM_DTR;
	loop(fd, 1);
	ioctl(fd, TIOCMBIS, &v);
	CHECK(ioctl(fd, TIOCMGET, &m) == 0 && (m & TIOCM_CTS) && (m & TIOCM_DSR), "looped RTS, DTR: TIOCMGET %#x", m);
	ioctl(fd, TIOCMBIC, &v);
	CHECK(ioctl(fd, TIOCMGET, &m) == 0 && !(m & (TIOCM_CTS | TIOCM_DSR | TIOCM_RTS | TIOCM_DTR)), "RTS, DTR off: TIOCMGET %#x", m);
	ioctl(fd, TIOCMBIS, &v);
}

int main(int argc, char **argv)
{
	if (argc > 1) dev = argv[1];
	alarm(60);
	int fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	struct termios t;
	if (fd < 0 || tcgetattr(fd, &t)) {       /* Linux has nodes for ports that are not there: EIO */
		printf("SKIP no %s: %s\n", dev, strerror(errno));
		return 0;
	}
	fcntl(fd, F_SETFL, 0);
	names(fd);
	modem_lines(fd);
	raw_and_speeds(fd);
	canonical(fd);
	extended(fd);
	flow(fd);
	exclusive(fd);
	loop(fd, 0);
	close(fd);
	session(0);
	if (argc > 2) session(1);
	fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	CHECK(fd >= 0, "open after a hangup");
	if (fd >= 0) { loop(fd, 0); tcsetattr(fd, TCSAFLUSH, &t); close(fd); }
	puts(bad ? "FAILED" : "OK");
	return bad;
}
