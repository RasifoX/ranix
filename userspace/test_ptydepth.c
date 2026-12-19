/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* How much a pty holds with nobody reading. Linux keeps a terminal's waiting
 * bytes in tty buffers that grow as needed, bounded by their memory, so the
 * depth depends a little on the write sizes: a raw pty slave took 13824 to
 * 15360 bytes of one 60 KB non-blocking write, 20480 in 1-byte writes and
 * 22048 in 1000-byte ones before EAGAIN stayed (Linux 5.15, measured), and
 * all of it reaches the master intact. Here it must be 12 KB to 24 KB, three
 * to six times the 4 KB ring Ranix had. Once read, the depth is there
 * again. Input
 * the master writes in raw mode is kept the same way: 8000 bytes reach the
 * slave whole. A slow reader such as sshd under heavy output then makes the
 * writer wait less often. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <termios.h>
#include <unistd.h>

#define DEPTH_MIN (12 * 1024)
#define DEPTH_MAX (24 * 1024)
#define BIG   (60 * 1024)

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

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

static unsigned char pat(long i) { return (unsigned char)('A' + (i * 7 + i / 251) % 26); }

/* write to fd (non-blocking) in chunk-sized pieces until EAGAIN stays for
 * five tries 20 ms apart (Linux moves bytes on to the reader's side a moment
 * after the write): bytes taken */
static long fill(int fd, const unsigned char *src, long len, int chunk)
{
	long tot = 0;
	for (int again = 0; tot < len && again < 5; ) {
		long n = len - tot < chunk ? len - tot : chunk;
		ssize_t w = write(fd, src + tot, (size_t)n);
		if (w < 0) {
			if (errno != EAGAIN) { printf("note: write: %s\n", strerror(errno)); break; }
			again++;
			usleep(20000);
			continue;
		}
		again = 0;
		if (w == 0) { printf("FAIL write returned 0\n"); fails++; break; }
		tot += w;
	}
	return tot;
}

/* read exactly want bytes (non-blocking, a short wait between tries) and
 * compare them with src; -1 when the data differ */
static long drain(int fd, const unsigned char *src, long want)
{
	static unsigned char got[BIG];
	long have = 0;
	for (int idle = 0; have < want && idle < 200; ) {
		ssize_t r = read(fd, got + have, (size_t)(want - have));
		if (r > 0) { have += r; idle = 0; continue; }
		idle++;
		usleep(5000);
	}
	if (memcmp(got, src, (size_t)have)) return -1;
	return have;
}

static void slave_to_master(const unsigned char *src, int chunk, int rounds)
{
	int m, s;
	if (open_raw(&m, &s)) { printf("FAIL pty open: %s\n", strerror(errno)); fails++; return; }
	fcntl(s, F_SETFL, O_NONBLOCK);
	fcntl(m, F_SETFL, O_NONBLOCK);
	for (int round = 0; round < rounds; round++) {
		long took = fill(s, src, BIG, chunk);
		CHECK(took >= DEPTH_MIN && took <= DEPTH_MAX,
		      "slave took %ld of %d bytes in %d-byte writes (round %d), want %d to %d",
		      took, BIG, chunk, round, DEPTH_MIN, DEPTH_MAX);
		long got = drain(m, src, took);
		CHECK(got == took, "master read %ld of the %ld written (round %d)%s", got, took, round,
		      got < 0 ? ": data differ" : "");
	}
	close(s);
	close(m);
}

int main(void)
{
	static unsigned char src[BIG];
	for (long i = 0; i < BIG; i++) src[i] = pat(i);

	slave_to_master(src, BIG, 3);   /* one 60 KB write, three times: grown, read, again */
	slave_to_master(src, 1, 1);
	slave_to_master(src, 1000, 1);

	int m, s;
	if (open_raw(&m, &s)) { printf("FAIL pty open: %s\n", strerror(errno)); return 1; }
	fcntl(s, F_SETFL, O_NONBLOCK);
	long w = 0;   /* a tty write may be short: what it took, then the rest */
	for (ssize_t r = 1; w < 8000 && r > 0; ) {
		r = write(m, src + w, (size_t)(8000 - w));
		if (r > 0) w += r;
	}
	CHECK(w == 8000, "master write of 8000: %ld", w);
	long got = drain(s, src, 8000);
	CHECK(got == 8000, "slave read %ld of 8000 the master wrote%s", got, got < 0 ? ": data differ" : "");
	close(s);
	close(m);

	printf(fails ? "FAIL\n" : "OK\n");
	return fails ? 1 : 0;
}
