/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* syslog(2)'s clear, as Linux's clear_seq: SYSLOG_ACTION_CLEAR (dmesg -C)
 * hides what was logged so far from READ_ALL (dmesg), READ_CLEAR (dmesg -c)
 * reads and then clears, and neither takes anything from /dev/kmsg, whose
 * readers (journald) keep every record. A line logged after the clear shows.
 * Root. FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static char buf[1 << 20];

static void logline(const char *s)
{
	int fd = open("/dev/kmsg", O_WRONLY);
	if (fd < 0) { printf("FAIL open /dev/kmsg: %s\n", strerror(errno)); fails++; return; }
	if (write(fd, s, strlen(s)) < 0) { printf("FAIL write /dev/kmsg: %s\n", strerror(errno)); fails++; }
	close(fd);
}

/* READ_ALL (3) or READ_CLEAR (4) has s */
static int syslog_has(int type, const char *s)
{
	int n = klogctl(type, buf, sizeof(buf) - 1);
	if (n < 0) { printf("FAIL klogctl(%d): %s\n", type, strerror(errno)); fails++; return 0; }
	buf[n] = 0;
	return strstr(buf, s) != NULL;
}

/* every record /dev/kmsg still holds, read from its start, has s */
static int kmsg_has(const char *s)
{
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
	if (fd < 0) return 0;
	static char rec[8192];
	int found = 0;
	ssize_t r;
	while ((r = read(fd, rec, sizeof(rec) - 1)) > 0 || (r < 0 && errno == EPIPE)) {
		if (r <= 0) continue;   /* EPIPE: records overwritten meanwhile, go on */
		rec[r] = 0;
		if (strstr(rec, s)) found = 1;
	}
	close(fd);
	return found;
}

int main(void)
{
	char a[64], b[64];
	snprintf(a, sizeof a, "syslogclear-a-%d\n", (int)getpid());
	snprintf(b, sizeof b, "syslogclear-b-%d\n", (int)getpid());
	a[strlen(a) - 1] = 0; b[strlen(b) - 1] = 0;   /* the text to look for, no newline */

	char line[80];
	snprintf(line, sizeof line, "%s\n", a);
	logline(line);
	CHECK(syslog_has(3, a), "READ_ALL lacks a line just logged");

	CHECK(klogctl(5, NULL, 0) == 0, "CLEAR: %s", strerror(errno));
	CHECK(!syslog_has(3, a), "READ_ALL still shows a line logged before CLEAR");
	CHECK(kmsg_has(a), "CLEAR took the line from /dev/kmsg too");

	snprintf(line, sizeof line, "%s\n", b);
	logline(line);
	CHECK(syslog_has(3, b), "READ_ALL lacks a line logged after CLEAR");
	CHECK(syslog_has(4, b), "READ_CLEAR lacks a line logged after CLEAR");
	CHECK(!syslog_has(3, b), "READ_ALL still shows a line read by READ_CLEAR");
	CHECK(kmsg_has(b), "READ_CLEAR took the line from /dev/kmsg too");
	CHECK(klogctl(10, NULL, 0) > 0, "SIZE_BUFFER is not positive");

	printf("%s\n", fails ? "FAIL" : "OK");
	return fails != 0;
}
