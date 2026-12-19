/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* FIONREAD on an inotify fd says how many bytes a read takes now: 0 when the
 * queue is empty, the events with their padded names after a change, as Linux.
 * Qt's file watcher depends on it. OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	char d[256], f[300];
	snprintf(d, sizeof d, "%s/inofr.%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());
	snprintf(f, sizeof f, "%s/abc", d);
	mkdir(d, 0755);
	int in = inotify_init1(IN_NONBLOCK), n = -1, bad = 0;
	inotify_add_watch(in, d, IN_CREATE);
	if (ioctl(in, FIONREAD, &n) || n != 0) { printf("FAIL FIONREAD on an empty queue: %d (%s), want 0\n", n, strerror(errno)); bad = 1; }
	close(open(f, O_CREAT | O_WRONLY, 0644));
	n = -1;
	if (ioctl(in, FIONREAD, &n)) { printf("FAIL FIONREAD after a create: %s\n", strerror(errno)); bad = 1; }
	char buf[512];
	ssize_t r = read(in, buf, sizeof buf);
	if (!bad && n != r) { printf("FAIL FIONREAD said %d, read took %zd\n", n, r); bad = 1; }
	unlink(f); rmdir(d); close(in);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
