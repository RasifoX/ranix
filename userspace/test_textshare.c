/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One open file of /proc or cgroupfs, read by several threads at once: from its
 * start and further on, by pread, read and splice, 4 threads for a second a file.
 * Every read gives the file's text or its end, never an error and never bytes that
 * are not text. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mount.h>
#include <sys/stat.h>

static int fd, fails;
static volatile int over;
static const char *name;

static void fail(const char *what, long v)
{
	if (__atomic_fetch_add(&fails, 1, __ATOMIC_RELAXED) < 8) printf("FAIL %s: %s (%ld)\n", name, what, v);
}

static void text(const char *b, ssize_t n)
{
	for (ssize_t i = 0; i < n; i++)
		if (b[i] != '\n' && b[i] != '\t' && (b[i] < ' ' || b[i] > '~')) { fail("a byte that is no text", (unsigned char)b[i]); return; }
}

static void *reader(void *a)
{
	long me = (long)a;
	char b[6000];
	int p[2];
	if (pipe(p)) return NULL;
	for (unsigned k = 0; !over; k++) {
		off_t at = me == 0 || k % 3 == 0 ? 0 : (k * 37) % 5000;
		ssize_t n;
		if (me == 3) {
			n = splice(fd, &at, p[1], NULL, 4096, SPLICE_F_NONBLOCK);
			if (n > 0) n = read(p[0], b, sizeof b);
			else if (n < 0 && errno == EINVAL) n = 0;   /* a file that cannot be spliced */
		} else if (me == 2 && k % 2) {
			lseek(fd, 0, SEEK_SET);
			n = read(fd, b, sizeof b);
		} else {
			n = pread(fd, b, me == 1 ? 700 : sizeof b, at);
		}
		if (n < 0) { fail("read", errno); break; }
		text(b, n);
	}
	close(p[0]); close(p[1]);
	return NULL;
}

static void share(const char *path)
{
	pthread_t t[4];
	name = path;
	fd = open(path, O_RDONLY);
	if (fd < 0) return;   /* not in this kernel */
	over = 0;
	for (long i = 0; i < 4; i++) pthread_create(&t[i], NULL, reader, (void *)i);
	sleep(1);
	over = 1;
	for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
	close(fd);
}

/* the first reads of a file just opened, all at the same time */
static void *first(void *a)
{
	char b[200];
	pthread_barrier_wait(a);
	ssize_t n = pread(fd, b, sizeof b, 0);
	if (n <= 0) fail("a first read", n < 0 ? errno : 0);
	else text(b, n);
	return NULL;
}

static void firsts(const char *path)
{
	pthread_barrier_t bar;
	pthread_t t[4];
	name = path;
	pthread_barrier_init(&bar, NULL, 4);
	for (int k = 0; k < 300; k++) {
		fd = open(path, O_RDONLY);
		if (fd < 0) return;
		for (int i = 0; i < 4; i++) pthread_create(&t[i], NULL, first, &bar);
		for (int i = 0; i < 4; i++) pthread_join(t[i], NULL);
		close(fd);
	}
}

int main(void)
{
	mkdir("/tmp/textshare", 0755);
	int cg = !mount("none", "/tmp/textshare", "cgroup2", 0, NULL);
	share("/proc/self/maps");
	share("/proc/self/status");
	share("/proc/self/cgroup");
	share("/proc/self/mountinfo");
	share("/proc/meminfo");
	share("/proc/interrupts");
	if (cg) share("/tmp/textshare/cgroup.controllers"), share("/tmp/textshare/cgroup.procs");
	firsts("/proc/self/status");
	firsts("/proc/interrupts");
	if (cg) umount2("/tmp/textshare", MNT_DETACH);
	rmdir("/tmp/textshare");
	puts(fails ? "FAIL" : "OK");
	return !!fails;
}
