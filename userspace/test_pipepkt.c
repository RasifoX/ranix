// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* pipe2(O_DIRECT), Linux's packet pipe: the write end shows O_DIRECT; each write is
 * a packet and a read returns one packet, dropping what did not fit its
 * buffer; a write past PIPE_BUF is cut into PIPE_BUF packets; sixteen packets
 * fill it (Linux's 16 pipe buffers) and a seventeenth O_NONBLOCK write is
 * EAGAIN. Ranix refused the flag (EINVAL, LTP pipe2_01). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	int p[2];
	if (pipe2(p, O_DIRECT)) FAIL("pipe2(O_DIRECT): errno %d", errno);
	if (fcntl(p[0], F_GETFL) & O_DIRECT) FAIL("the read end shows O_DIRECT (Linux: only the write end)");
	if (!(fcntl(p[1], F_GETFL) & O_DIRECT)) FAIL("the write end's F_GETFL does not show O_DIRECT");
	char b[8192];
	if (write(p[1], "abc", 3) != 3 || write(p[1], "defgh", 5) != 5) FAIL("write");
	ssize_t n = read(p[0], b, sizeof b);
	if (n != 3 || memcmp(b, "abc", 3)) FAIL("first read returned %zd bytes, want the 3-byte packet", n);
	if ((n = read(p[0], b, sizeof b)) != 5 || memcmp(b, "defgh", 5)) FAIL("second read returned %zd, want 5", n);
	if (write(p[1], "0123456789", 10) != 10 || write(p[1], "XY", 2) != 2) FAIL("write 2");
	if ((n = read(p[0], b, 4)) != 4 || memcmp(b, "0123", 4)) FAIL("a 4-byte read of a 10-byte packet returned %zd", n);
	if ((n = read(p[0], b, sizeof b)) != 2 || memcmp(b, "XY", 2)) FAIL("the rest of the short-read packet was not dropped: next read %zd", n);
	static char big[6000];
	memset(big, 'z', sizeof big);
	if (write(p[1], big, sizeof big) != (ssize_t)sizeof big) FAIL("write 6000");
	if ((n = read(p[0], b, sizeof b)) != PIPE_BUF) FAIL("a 6000-byte write read back as %zd, want a PIPE_BUF packet", n);
	if ((n = read(p[0], b, sizeof b)) != 6000 - PIPE_BUF) FAIL("its second packet is %zd bytes, want %d", n, 6000 - PIPE_BUF);
	fcntl(p[1], F_SETFL, fcntl(p[1], F_GETFL) | O_NONBLOCK);
	int k = 0;
	while (k < 40 && write(p[1], "x", 1) == 1) k++;
	if (k != 16 || errno != EAGAIN) FAIL("%d one-byte packets went in before EAGAIN (errno %d), want 16", k, errno);
	puts("OK");
	return 0;
}
