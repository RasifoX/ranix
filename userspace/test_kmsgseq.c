/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /dev/kmsg records count up by one, as Linux's sequence numbers: journald
 * reads a jump as lost records ("Missed 59 kernel messages" on every line). A
 * written "<38>" (facility 4, level 6) is a prefix, not text. Root. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void)
{
	int w = open("/dev/kmsg", O_WRONLY), r = open("/dev/kmsg", O_RDONLY | O_NONBLOCK), bad = 0;
	if (w < 0 || r < 0) { printf("FAIL open /dev/kmsg: %s\n", strerror(errno)); return 1; }
	lseek(r, 0, SEEK_END);
	const char *m[3] = { "<38>kmsgseq-a: one\n", "<14>kmsgseq-b: two\n", "<6>kmsgseq-c: three\n" };
	for (int i = 0; i < 3; i++) if (write(w, m[i], strlen(m[i])) < 0) { printf("FAIL write: %s\n", strerror(errno)); return 1; }
	char buf[2048];
	long long prev = -1;
	int got = 0;
	for (int i = 0; i < 64 && got < 3; i++) {
		ssize_t n = read(r, buf, sizeof buf - 1);
		if (n < 0 && errno == EAGAIN) break;
		if (n < 0) continue;   /* EPIPE: moved on */
		buf[n] = 0;
		char *semi = strchr(buf, ';');
		long long seq = strtoll(strchr(buf, ',') + 1, NULL, 10);
		if (prev >= 0 && seq != prev + 1) { printf("FAIL record %lld follows %lld\n", seq, prev); bad = 1; }
		prev = seq;
		if (semi && strstr(semi, "kmsgseq-")) {
			got++;
			if (strstr(semi, "<38>") || strstr(semi, "<14>")) { printf("FAIL the prefix stayed in the text: %s", semi + 1); bad = 1; }
		}
	}
	if (got != 3) { printf("FAIL read back %d of the 3 records\n", got); bad = 1; }
	puts(bad ? "FAILED" : "OK");
	return bad;
}
