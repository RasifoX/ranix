/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* inotify merges an event identical to the last one still unread, as Linux's
 * inotify_merge does: a watched directory moved twice before anyone reads
 * gives one IN_MOVE_SELF (LTP inotify02 got two). Different events stay
 * apart: two files created give two IN_CREATE. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

static int count(int fd, uint32_t mask)
{
	char buf[4096] __attribute__((aligned(8)));
	int n = 0;
	ssize_t len = read(fd, buf, sizeof buf);
	for (char *p = buf; len > 0 && p < buf + len; ) {
		struct inotify_event *e = (struct inotify_event *)p;
		if (e->mask & mask) n++;
		p += sizeof(*e) + e->len;
	}
	return n;
}

int main(void)
{
	int fails = 0;
	mkdir("/tmp/im", 0755);
	int fd = inotify_init1(IN_NONBLOCK);
	inotify_add_watch(fd, "/tmp/im", IN_MOVE_SELF | IN_CREATE);
	rename("/tmp/im", "/tmp/im2");
	rename("/tmp/im2", "/tmp/im");
	int ms = count(fd, IN_MOVE_SELF);
	if (ms != 1) { printf("FAIL moved twice unread: %d IN_MOVE_SELF, want 1\n", ms); fails++; }
	close(creat("/tmp/im/a", 0644));
	close(creat("/tmp/im/b", 0644));
	int cr = count(fd, IN_CREATE);
	if (cr != 2) { printf("FAIL two files: %d IN_CREATE, want 2\n", cr); fails++; }
	unlink("/tmp/im/a"); unlink("/tmp/im/b"); rmdir("/tmp/im");
	if (!fails) printf("OK\n");
	return fails != 0;
}
