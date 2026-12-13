/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * /dev/kmsg read without blocking, as Linux: past the last record read() is
 * EAGAIN, not 0, and poll reports nothing until a new record is logged, then
 * POLLIN. systemd-journald watches /dev/kmsg this way; with EOF and a poll
 * that was always readable it spun on that event and never told systemd it
 * was ready. Needs root (writes a record). Prints FAIL lines, then OK or FAIL. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

int main(void)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) { printf("FAIL open /dev/kmsg: %s\nFAIL\n", strerror(errno)); return 1; }
	char b[2048];
	ssize_t n;
	long recs = 0;
	for (;;) {                                   /* drain what is logged */
		n = read(fd, b, sizeof b);
		if (n < 0 && errno == EPIPE) continue;   /* overwritten: go on */
		if (n <= 0 || ++recs > 1000000) break;
	}
	if (n != -1 || errno != EAGAIN)
		FAIL("read past the last record: %zd (%s), want EAGAIN", n, n < 0 ? strerror(errno) : "no error");
	struct pollfd p = { fd, POLLIN, 0 };
	int r = poll(&p, 1, 0);
	if (r != 0) FAIL("poll with nothing new: %d revents %#x, want 0", r, p.revents);

	int w = open("/dev/kmsg", O_WRONLY);
	const char *mark = "kmsgpoll-marker-7311\n";
	if (w < 0 || write(w, mark, strlen(mark)) != (ssize_t)strlen(mark)) FAIL("write /dev/kmsg: %s", strerror(errno));
	if (w >= 0) close(w);

	p.revents = 0;
	r = poll(&p, 1, 2000);
	if (r != 1 || !(p.revents & POLLIN)) FAIL("poll after a new record: %d revents %#x, want POLLIN", r, p.revents);
	int found = 0;
	for (int i = 0; i < 10000; i++) {            /* other lines may come first */
		n = read(fd, b, sizeof b - 1);
		if (n < 0 && errno == EPIPE) continue;
		if (n <= 0) break;
		b[n] = 0;
		if (strstr(b, "kmsgpoll-marker-7311")) { found = 1; break; }
	}
	if (!found) FAIL("the new record was not read");
	close(fd);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
