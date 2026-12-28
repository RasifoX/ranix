/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* dup2 and dup3 put a file in the place of another in one step: a thread that opens
 * meanwhile never gets that number, and the file it was goes away. dup3 sets
 * close-on-exec with it, dup2 clears it, and the process's record locks on what was
 * closed end, as with close. OK as on Linux. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define DIR "/tmp/dup2step"
static volatile int stop;
static int a, b, slot, bad;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)

static void *dups(void *x)
{
	while (!stop) { dup2(a, slot); dup3(b, slot, O_CLOEXEC); }
	return x;
}

int main(void)
{
	mkdir(DIR, 0755);
	int mounted = !mount("t", DIR, "tmpfs", 0, "");      /* root: a file left open keeps it busy */
	a = open(DIR, O_RDONLY);
	b = open("/", O_RDONLY);
	slot = dup(a);
	if (a < 0 || b < 0 || slot < 0) { FAIL("open: %s", strerror(errno)); return 1; }

	pthread_t t;
	int same = 0;
	if (pthread_create(&t, NULL, dups, NULL)) { FAIL("a thread"); return 1; }
	for (int i = 0; i < 40000; i++) {
		int f = open(DIR, O_RDONLY);
		if (f == slot) same++;
		else close(f);
	}
	stop = 1;
	pthread_join(t, NULL);
	if (same) FAIL("open got the number dup2 was replacing, %d times", same);

	dup3(a, slot, O_CLOEXEC);
	if (fcntl(slot, F_GETFD) != FD_CLOEXEC) FAIL("dup3 did not set close-on-exec");
	dup2(b, slot);
	if (fcntl(slot, F_GETFD) != 0) FAIL("dup2 did not clear close-on-exec");

	int l = open(DIR "/l", O_CREAT | O_RDWR, 0600), l2 = dup(l), st = 0;
	struct flock k = { .l_type = F_WRLCK };
	if (fcntl(l, F_SETLK, &k)) FAIL("a record lock: %s", strerror(errno));
	dup2(a, l2);
	pid_t c = fork();
	if (!c) {
		struct flock q = { .l_type = F_WRLCK };
		_exit(fcntl(l, F_GETLK, &q) || q.l_type != F_UNLCK);
	}
	if (waitpid(c, &st, 0) != c || st) FAIL("the record lock is still there");

	close(a); close(slot); close(l); close(l2);
	unlink(DIR "/l");
	if (mounted && umount(DIR)) FAIL("a file is still open: %s", strerror(errno));
	rmdir(DIR);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
