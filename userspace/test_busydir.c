/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What a call makes lands in the directory it names, also when names come and
 * go in the directory above it all the time (a build's object directory, a mail
 * spool): two threads make, rename and remove files in it, while the test makes a
 * directory there and in that one a file, a link to it, a symlink, a FIFO and an
 * empty file, looks at each under its name, renames and removes it. No name may
 * be missing, and no call may fail.
 * test_busydir [DIR] (/tmp). Runs about 3 seconds. Prints FAIL lines, then OK or
 * FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SECONDS 3

static char top[200];
static volatile int stop;
static int fails;

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void *churn(void *arg)
{
	char a[256], b[256];
	snprintf(a, sizeof a, "%s/churn%ld.a", top, (long)arg);
	snprintf(b, sizeof b, "%s/churn%ld.b", top, (long)arg);
	while (!stop) {
		int fd = open(a, O_CREAT | O_WRONLY, 0644);
		if (fd >= 0) close(fd);
		for (int i = 0; i < 20; i++) { rename(a, b); rename(b, a); }
		unlink(a);
	}
	return NULL;
}

static void bad(const char *what, const char *path, unsigned round)
{
	if (++fails <= 10) printf("FAIL round %u: %s %s: %s\n", round, what, strrchr(path, '/') + 1, strerror(errno));
}

/* one directory with one name of each kind; 0 when everything was there */
static void one_round(unsigned n)
{
	char d[256], p[5][300], q[300], text[64], got[64];
	struct stat st;
	snprintf(d, sizeof d, "%s/sub%u", top, n);
	for (int i = 0; i < 5; i++) snprintf(p[i], sizeof p[i], "%s/%c", d, "flspe"[i]);
	snprintf(q, sizeof q, "%s/moved", d);
	snprintf(text, sizeof text, "to %u", n);

	if (mkdir(d, 0755)) { bad("mkdir", d, n); return; }
	if (symlink(text, p[2])) bad("symlink", p[2], n);
	memset(got, 0, sizeof got);
	if (readlink(p[2], got, sizeof got - 1) < 0 || strcmp(got, text)) bad("readlink", p[2], n);
	int fd = open(p[0], O_CREAT | O_EXCL | O_RDWR, 0644);
	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) bad("a new file", p[0], n);
	if (fd >= 0) close(fd);
	if (link(p[0], p[1])) bad("link", p[1], n);
	if (stat(p[1], &st) || st.st_nlink != 2 || st.st_size != (off_t)strlen(text)) bad("the link's file", p[1], n);
	if (mkfifo(p[3], 0644)) bad("mkfifo", p[3], n);
	if (lstat(p[3], &st) || !S_ISFIFO(st.st_mode)) bad("the FIFO", p[3], n);
	if (mknod(p[4], S_IFREG | 0600, 0)) bad("mknod", p[4], n);
	if (rename(p[2], q)) bad("rename", p[2], n);
	memset(got, 0, sizeof got);
	if (readlink(q, got, sizeof got - 1) < 0 || strcmp(got, text)) bad("readlink", q, n);
	if (!lstat(p[2], &st)) { errno = 0; bad("still there after its rename", p[2], n); }
	if (unlink(q)) bad("unlink", q, n);
	for (int i = 0; i < 5; i++) if (i != 2 && unlink(p[i])) bad("unlink", p[i], n);
	if (rmdir(d)) bad("rmdir", d, n);
}

int main(int argc, char **argv)
{
	pthread_t t[2];
	unsigned n = 0;
	setvbuf(stdout, NULL, _IONBF, 0);
	snprintf(top, sizeof top, "%s/busydir.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	if (mkdir(top, 0755)) { printf("FAIL mkdir %s: %s\nFAIL\n", top, strerror(errno)); return 1; }
	for (long i = 0; i < 2; i++) if (pthread_create(&t[i], NULL, churn, (void *)i)) { puts("FAIL thread"); return 1; }
	for (double end = now() + SECONDS; now() < end; n++) one_round(n);
	stop = 1;
	for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
	if (rmdir(top)) { printf("FAIL rmdir %s: %s\n", top, strerror(errno)); fails++; }
	if (fails > 10) printf("FAIL %d in all\n", fails);
	printf("%u rounds\n", n);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
