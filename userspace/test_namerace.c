/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A name looked up while another task moves or removes it. The walk asked the
 * filesystem unlocked, and the answer it then cached could be one the rename or
 * unlink had already taken back: a dentry for a name the file no longer has.
 * Once that file lost its last name, the dentry kept pointing at freed memory
 * (test_fuzz: "vfs: inode ... freed again", a /tmp name whose inode was a
 * /proc directory by then). Two threads stat the names while one renames a
 * file back and forth between a and b and another links c2 to a file and
 * unlinks it again: right after each unlink c2 must not be found, and after
 * each round exactly one of a and b exists. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define DIR_ "/tmp/namerace"
static atomic_int stop;

static void *looker(void *arg)
{
	(void)arg;
	struct stat st;
	while (!atomic_load(&stop)) {
		stat(DIR_ "/a", &st);
		stat(DIR_ "/b", &st);
		stat(DIR_ "/c2", &st);   /* the walk, which caches what it finds */
	}
	return NULL;
}

static void *mover(void *arg)
{
	(void)arg;
	for (int i = 0; i < 4000; i++) {
		if (rename(DIR_ "/a", DIR_ "/b") || rename(DIR_ "/b", DIR_ "/a")) {
			printf("FAIL rename: %s\n", strerror(errno));
			break;
		}
	}
	return NULL;
}

static void *linker(void *arg)
{
	(void)arg;
	long stale = 0;
	struct stat st;
	for (int i = 0; i < 20000; i++) {
		if (link(DIR_ "/c", DIR_ "/c2") || unlink(DIR_ "/c2")) {
			printf("FAIL link/unlink: %s\n", strerror(errno));
			break;
		}
		/* only this thread makes c2: right after its unlink no one may find it */
		if (stat(DIR_ "/c2", &st) == 0) stale++;
	}
	return (void *)stale;
}

int main(void)
{
	int fails = 0;
	mkdir(DIR_, 0755);
	for (int round = 0; round < 8 && !fails; round++) {
		unlink(DIR_ "/a"); unlink(DIR_ "/b"); unlink(DIR_ "/c"); unlink(DIR_ "/c2");
		int fd = open(DIR_ "/a", O_CREAT | O_WRONLY, 0644);
		int fc = open(DIR_ "/c", O_CREAT | O_WRONLY, 0644);
		if (fd < 0 || fc < 0) { printf("FAIL create: %s\n", strerror(errno)); return 1; }
		close(fd); close(fc);
		atomic_store(&stop, 0);
		pthread_t l[2], m, k;
		for (int i = 0; i < 2; i++) pthread_create(&l[i], NULL, looker, NULL);
		pthread_create(&m, NULL, mover, NULL);
		pthread_create(&k, NULL, linker, NULL);
		pthread_join(m, NULL);
		void *stale = NULL;
		pthread_join(k, &stale);
		if (stale) { printf("FAIL round %d: c2 found %ld times right after its unlink\n", round, (long)stale); fails++; }
		atomic_store(&stop, 1);
		for (int i = 0; i < 2; i++) pthread_join(l[i], NULL);
		struct stat st;
		int a = stat(DIR_ "/a", &st) == 0, b = stat(DIR_ "/b", &st) == 0;
		int c2 = stat(DIR_ "/c2", &st) == 0;
		if (a + b != 1) { printf("FAIL round %d: a=%d b=%d, one name expected\n", round, a, b); fails++; }
		if (c2) { printf("FAIL round %d: c2 unlinked but still found\n", round); fails++; }
	}
	unlink(DIR_ "/a"); unlink(DIR_ "/b"); unlink(DIR_ "/c"); unlink(DIR_ "/c2");
	rmdir(DIR_);
	if (!fails) printf("OK\n");
	return fails != 0;
}
