/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* How much a pty holds from master to slave with nobody reading the slave.
 * Linux queues master input in the slave's tty buffers, bounded by their
 * memory: a raw slave took 20480 bytes of 1-byte writes, 18048 to 22096 of
 * 1000-byte ones, and 11776 to 15360 of 4096-byte ones or of one 64 KB write
 * before a non-blocking master write got EAGAIN (Linux 5.15, eight runs), and
 * the slave then read every byte in order. Nothing is dropped: a blocking
 * master write of 64 KB waits until the slave reads, and all of it arrives.
 * Here the depth must be 11 KB to 24 KB, and full must mean EAGAIN or
 * waiting, not loss.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>
#include <sys/wait.h>

#define DEPTH_MIN (11 * 1024)
#define DEPTH_MAX (24 * 1024)
#define BIG       (64 * 1024)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static unsigned char pat[BIG], got[BIG + 4096];

static int open_raw(int *m, int *s)
{
	*m = posix_openpt(O_RDWR | O_NOCTTY);
	if (*m < 0 || grantpt(*m) || unlockpt(*m)) return -1;
	*s = open(ptsname(*m), O_RDWR | O_NOCTTY);
	if (*s < 0) return -1;
	struct termios t;
	tcgetattr(*s, &t);
	cfmakeraw(&t);
	return tcsetattr(*s, TCSANOW, &t);
}

/* everything the slave has, without waiting */
static long drain(int s)
{
	long n = 0;
	fcntl(s, F_SETFL, O_NONBLOCK);
	for (;;) {
		ssize_t r = read(s, got + n, sizeof(got) - n);
		if (r <= 0) break;
		n += r;
	}
	return n;
}

static void depth(int chunk)
{
	int m, s;
	if (open_raw(&m, &s)) { CHECK(0, "open pty"); return; }
	fcntl(m, F_SETFL, O_NONBLOCK);
	long tot = 0;
	int err = 0;
	while (tot < BIG) {
		long n = BIG - tot < chunk ? BIG - tot : chunk;
		ssize_t r = write(m, pat + tot, n);
		if (r <= 0) { err = r < 0 ? errno : 0; break; }
		tot += r;
	}
	CHECK(tot >= DEPTH_MIN && tot <= DEPTH_MAX, "%d-byte writes: %ld bytes taken, want %d..%d",
	      chunk, tot, DEPTH_MIN, DEPTH_MAX);
	CHECK(err == EAGAIN, "%d-byte writes: a full pty gave errno %d, want EAGAIN", chunk, err);
	long n = drain(s);
	CHECK(n == tot && !memcmp(got, pat, n), "%d-byte writes: slave read %ld of %ld, or not in order",
	      chunk, n, tot);
	close(s);
	close(m);
}

static void on_alarm(int sig) { (void)sig; }

/* a blocking 64 KB write waits for the reader and loses nothing */
static void blocking(void)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_alarm;   /* no SA_RESTART: a read that waits for lost bytes ends */
	sigaction(SIGALRM, &sa, NULL);
	int m, s;
	if (open_raw(&m, &s)) { CHECK(0, "open pty"); return; }
	pid_t c = fork();
	if (c == 0) {
		close(s);
		_exit(write(m, pat, BIG) == BIG ? 0 : 1);
	}
	usleep(300000);
	alarm(10);
	long n = 0;
	while (n < BIG) {
		ssize_t r = read(s, got + n, BIG - n);
		if (r <= 0) break;
		n += r;
	}
	alarm(0);
	int st = 0;
	kill(c, SIGKILL);   /* a writer still waiting has failed already */
	waitpid(c, &st, 0);
	CHECK(n == BIG && !memcmp(got, pat, BIG), "blocking write: slave read %ld of %d, or not in order", n, BIG);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "blocking write: status %x", st);
	close(s);
	close(m);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int i = 0; i < BIG; i++) pat[i] = (unsigned char)(i * 7 + 1);
	depth(1);
	depth(1000);
	depth(4096);
	depth(BIG);
	blocking();
	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
