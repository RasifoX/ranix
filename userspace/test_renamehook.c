/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A rename, made slow on purpose between the filesystem's answer and the dentry
 * update (test kernel: ranix.test_hooks, PR_RANIX_TEST_HOOK bit 4), while
 * another thread looks the new name up all the while. The look-up must not
 * cache the new name a second time beside the dentry the rename moves there:
 * that second dentry outlives the next rename, so a and b would both be found
 * (c-namerace saw it 1 run in 3). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define PR_RANIX_TEST_HOOK 0x52580020
#define HOOK_RENAME_PAUSE  4
#define DIR_ "/tmp/renamehook"

static atomic_int stop;

static void *looker(void *arg)
{
	(void)arg;
	struct stat st;
	while (!atomic_load(&stop)) { stat(DIR_ "/b", &st); stat(DIR_ "/a", &st); }
	return NULL;
}

int main(void)
{
	if (prctl(PR_RANIX_TEST_HOOK, HOOK_RENAME_PAUSE, 0, 0, 0) != 0) {
		puts("FAIL PR_RANIX_TEST_HOOK: boot with ranix.test_hooks");
		return 1;
	}
	int fails = 0;
	mkdir(DIR_, 0755);
	unlink(DIR_ "/a"); unlink(DIR_ "/b");
	int fd = open(DIR_ "/a", O_CREAT | O_WRONLY, 0644);
	if (fd < 0) { printf("FAIL create: %s\n", strerror(errno)); return 1; }
	close(fd);
	pthread_t l;
	pthread_create(&l, NULL, looker, NULL);
	for (int round = 0; round < 4 && !fails; round++) {
		const char *from = round & 1 ? DIR_ "/b" : DIR_ "/a";
		const char *to   = round & 1 ? DIR_ "/a" : DIR_ "/b";
		if (rename(from, to) != 0) { printf("FAIL round %d rename: %s\n", round, strerror(errno)); fails++; break; }
		struct stat st;
		int a = stat(DIR_ "/a", &st) == 0, b = stat(DIR_ "/b", &st) == 0;
		int want_b = !(round & 1);
		if (a != !want_b || b != want_b) {
			printf("FAIL round %d: a=%d b=%d after the rename to %s\n", round, a, b, to + strlen(DIR_) + 1);
			fails++;
		}
	}
	atomic_store(&stop, 1);
	pthread_join(l, NULL);
	prctl(PR_RANIX_TEST_HOOK, 0, 0, 0, 0);
	unlink(DIR_ "/a"); unlink(DIR_ "/b"); rmdir(DIR_);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
