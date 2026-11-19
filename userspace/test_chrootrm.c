/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A task's root removed under it. The root was only marked "not to evict", so
 * an rmdir of the directory freed its dentry while a chrooted task still began
 * every walk there; the memory went to the next allocation and the walk read
 * garbage (test_fuzz: a kernel page fault in resolve_walk_ms, every CPU then
 * stuck in a TLB shootdown the faulted one never answered). Linux keeps the
 * root as a counted path: after the rmdir the task still stands in an empty,
 * nameless directory, "/" stats as that same directory, and nothing can be
 * made in it.
 * A child chroots, the parent removes the directory and churns the dentry
 * cache, then the child walks. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define BASE "/tmp/chrootrm"

static int child(int go_r, int done_w)
{
	if (chroot(BASE "/r") || chdir("/")) { printf("FAIL chroot: %s\n", strerror(errno)); return 1; }
	struct stat before;
	if (stat("/", &before)) return 1;
	char c = 'r';
	write(done_w, &c, 1);
	if (read(go_r, &c, 1) != 1) return 1;
	int fails = 0;
	for (int i = 0; i < 2000; i++) {
		struct stat st;
		if (stat("/", &st) || !S_ISDIR(st.st_mode) || st.st_ino != before.st_ino) {
			printf("FAIL stat / after rmdir: %s, ino %lu, was %lu\n", strerror(errno),
			       (unsigned long)st.st_ino, (unsigned long)before.st_ino);
			fails++; break;
		}
		stat("/x/y", &st);
		stat("/..", &st);
	}
	int fd = open("/new", O_CREAT | O_WRONLY, 0644);
	if (fd >= 0) { printf("FAIL created a file in a removed root\n"); fails++; close(fd); }
	return fails != 0;
}

int main(void)
{
	mkdir(BASE, 0755);
	int go[2], done[2];
	for (int round = 0; round < 20; round++) {
		if (mkdir(BASE "/r", 0755)) { printf("FAIL mkdir: %s\n", strerror(errno)); return 1; }
		if (pipe(go) || pipe(done)) return 1;
		pid_t pid = fork();
		if (pid == 0) { close(go[1]); close(done[0]); _exit(child(go[0], done[1])); }
		close(go[0]); close(done[1]);
		char c;
		if (read(done[0], &c, 1) != 1) { printf("FAIL child did not chroot\n"); return 1; }
		if (rmdir(BASE "/r")) { printf("FAIL rmdir: %s\n", strerror(errno)); return 1; }
		/* churn the dentry cache so a freed root's memory is taken again */
		char n[64];
		for (int i = 0; i < 300; i++) {
			snprintf(n, sizeof n, BASE "/c%d", i);
			mkdir(n, 0755);
		}
		for (int i = 0; i < 300; i++) {
			snprintf(n, sizeof n, BASE "/c%d", i);
			rmdir(n);
		}
		write(go[1], "g", 1);
		int status;
		waitpid(pid, &status, 0);
		close(go[1]); close(done[0]);
		if (!WIFEXITED(status) || WEXITSTATUS(status)) {
			printf("FAIL round %d: child status 0x%x\n", round, status);
			return 1;
		}
	}
	rmdir(BASE);
	printf("OK\n");
	return 0;
}
