/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* test_mountopen: files are opened, looked at and closed below a mountpoint on every
 * CPU while a bind mount and a tmpfs come and go on it. Each open must give one of the
 * two files that can be there, with the st_dev that belongs to it, and at the end every
 * mount can be taken away: no open has left a hold behind. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define T "/tmp/mountopen"
static volatile int stop;
static volatile long bad, seen[3], empty, other;
static dev_t dev_under;

static void put(const char *p, const char *s)
{
	int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0 || write(fd, s, 1) != 1) { perror(p); bad++; }
	if (fd >= 0) close(fd);
}

static void *opener(void *a)
{
	(void)a;
	while (!stop) {
		int fd = open(T "/at/f", O_RDONLY);
		if (fd < 0) { if (errno != ENOENT && errno != ESTALE) { bad++; other = errno; } continue; }
		char c = 0; struct stat s;
		ssize_t got = read(fd, &c, 1);
		if (got < 0 || fstat(fd, &s)) bad++;
		else if (!got) empty++;   /* made, not yet written */
		else if (c == 'u') { seen[0]++; if (s.st_dev != dev_under) bad++; }
		else if (c == 'b') { seen[1]++; if (s.st_dev != dev_under) bad++; }
		else if (c == 't') { seen[2]++; if (s.st_dev == dev_under) bad++; }
		else bad++;
		close(fd);
	}
	return NULL;
}

int main(void)
{
	mkdir(T, 0755);
	if (mount("t", T, "tmpfs", 0, NULL)) { perror("mount"); printf("mountopen: FAIL\n"); return 1; }
	mkdir(T "/at", 0755); mkdir(T "/b", 0755);
	put(T "/at/f", "u"); put(T "/b/f", "b");
	struct stat s; stat(T, &s); dev_under = s.st_dev;
	int n = (int)sysconf(_SC_NPROCESSORS_ONLN) + 1; if (n > 8) n = 8;
	pthread_t t[8];
	for (int i = 0; i < n; i++) pthread_create(&t[i], NULL, opener, NULL);
	int rounds = 0, plain = 0;
	for (; rounds < 6000; rounds++) {
		int bind = rounds & 1;
		if (mount(bind ? T "/b" : "t", T "/at", bind ? NULL : "tmpfs", bind ? MS_BIND : 0, NULL)) { perror("mount at"); bad++; break; }
		if (!bind) put(T "/at/f", "t");
		if (!(rounds % 4)) usleep(200);
		int e = rounds & 2 ? umount2(T "/at", MNT_DETACH) : -1;
		for (int k = 0; e && k < 40; k++) { e = umount2(T "/at", 0); if (e && errno != EBUSY) break; }
		if (e) e = umount2(T "/at", MNT_DETACH);   /* somebody always has it open */
		else plain++;
		if (e) { perror("umount at"); bad++; break; }
	}
	stop = 1;
	for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
	int last = umount2(T, 0);
	if (last) perror("last umount");
	printf("mountopen: %d rounds (%d let go of at once), opened under %ld bind %ld tmpfs %ld, wrong %ld (errno %ld)\n", rounds, plain, seen[0], seen[1], seen[2], bad, other);
	int ok = !bad && !last && seen[0] + seen[1] + seen[2] > 1000;
	puts(ok ? "OK" : "FAIL");
	return !ok;
}
