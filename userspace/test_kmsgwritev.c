/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * writev() to /dev/kmsg is one record, as on Linux: systemd writes
 * "<30>", "systemd", "[1]: ", text, "\n" as five iovecs. Ranix made each piece
 * its own record (four lines per message on the console, and systemd's
 * "too many messages" cut-off came early). Read back from /dev/kmsg.
 * FAIL lines, then OK or FAIL. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

int main(void)
{
	char tag[32], text[64];
	snprintf(tag, sizeof tag, "kmsgwv%d", (int)getpid());
	snprintf(text, sizeof text, "%s[1]: one line", tag);
	int w = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
	if (w < 0) { printf("FAIL open: %s\nFAIL\n", strerror(errno)); return 1; }
	struct iovec v[5] = { { "<6>", 3 }, { tag, strlen(tag) }, { "[1]: ", 5 }, { "one line", 8 }, { "\n", 1 } };
	ssize_t n = writev(w, v, 5);
	size_t want = 3 + strlen(tag) + 5 + 8 + 1;
	int bad = 0;
	if (n != (ssize_t)want) { printf("FAIL writev %zd of %zu\n", n, want); bad = 1; }
	close(w);
	int r = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	char rec[2048];
	int whole = 0, piece = 0;
	for (;;) {
		ssize_t k = read(r, rec, sizeof rec - 1);
		if (k < 0 && errno == EPIPE) continue;   /* overwritten records */
		if (k <= 0) break;
		rec[k] = 0;
		char *msg = strchr(rec, ';');
		if (!msg) continue;
		msg++;
		char *nl = strchr(msg, '\n');
		if (nl) *nl = 0;
		if (!strcmp(msg, text)) whole = 1;
		if (!strcmp(msg, tag)) piece = 1;
	}
	close(r);
	if (!whole) { printf("FAIL the line is not one record\n"); bad = 1; }
	if (piece) { printf("FAIL a piece became its own record\n"); bad = 1; }
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
