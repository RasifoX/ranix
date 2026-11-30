// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A file, directory or node made in a setgid directory takes the directory's
 * group, a new directory there is setgid itself, and a group-executable setgid
 * file made by someone outside that group without CAP_FSETID loses S_ISGID, as
 * Linux (inode_init_owner, mode_strip_sgid), judged before the umask: a
 * umask taking S_IXGRP away must not save S_ISGID. Ranix gave the creator's
 * group (LTP creat08, creat09, open10, mknod03-05), then kept S_ISGID under
 * umask S_IXGRP (creat09). Usage: test_setgiddir DIR...
 * (as root; each DIR on its own filesystem). OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define G 8        /* the directory's group, not the creator's */
#define NOBODY 65534

static int check(const char *base)
{
	char d[256], p[300];
	struct stat st;
	snprintf(d, sizeof d, "%s/sgid-dir", base);
	if (mkdir(d, 0777) && chmod(d, 0777)) { printf("FAIL mkdir %s\n", d); return 1; }
	if (chown(d, 0, G) || chmod(d, 02777)) { puts("FAIL chown/chmod dir"); return 1; }
	pid_t c = fork();
	if (c == 0) {
		gid_t none[1] = { NOBODY };
		if (setgroups(1, none) || setgid(NOBODY) || setuid(NOBODY)) _exit(2);
		umask(0);
		snprintf(p, sizeof p, "%s/file", d);
		int fd = open(p, O_CREAT | O_WRONLY, 02755);
		if (fd < 0) _exit(3);
		close(fd);
		snprintf(p, sizeof p, "%s/sub", d);
		if (mkdir(p, 0755)) _exit(4);
		snprintf(p, sizeof p, "%s/fifo", d);
		if (mknod(p, S_IFIFO | 0644, 0)) _exit(5);
		umask(0010);   /* S_IXGRP: S_ISGID is still judged on the mode asked for */
		snprintf(p, sizeof p, "%s/file2", d);
		fd = open(p, O_CREAT | O_WRONLY, 02755);
		if (fd < 0) _exit(6);
		close(fd);
		_exit(0);
	}
	int stt;
	waitpid(c, &stt, 0);
	if (!WIFEXITED(stt) || WEXITSTATUS(stt)) { printf("FAIL %s: child step %d\n", base, WEXITSTATUS(stt)); return 1; }
	const char *names[] = { "file", "sub", "fifo" };
	for (int i = 0; i < 3; i++) {
		snprintf(p, sizeof p, "%s/%s", d, names[i]);
		if (stat(p, &st)) { printf("FAIL stat %s\n", p); return 1; }
		if (st.st_gid != G) { printf("FAIL %s: group %u, want the directory's %d\n", p, (unsigned)st.st_gid, G); return 1; }
	}
	snprintf(p, sizeof p, "%s/sub", d);
	stat(p, &st);
	if (!(st.st_mode & S_ISGID)) { printf("FAIL %s: a directory in a setgid one is not setgid\n", p); return 1; }
	snprintf(p, sizeof p, "%s/file", d);
	stat(p, &st);
	if (st.st_mode & S_ISGID) { printf("FAIL %s: S_ISGID kept by a creator outside the group\n", p); return 1; }
	snprintf(p, sizeof p, "%s/file2", d);
	stat(p, &st);
	if (st.st_mode & S_ISGID) { printf("FAIL %s: S_ISGID kept under umask S_IXGRP\n", p); return 1; }
	/* root (CAP_FSETID) keeps it */
	snprintf(p, sizeof p, "%s/rootfile", d);
	umask(0);
	int fd = open(p, O_CREAT | O_WRONLY, 02755);
	if (fd < 0 || fstat(fd, &st) || !(st.st_mode & S_ISGID) || st.st_gid != G) { printf("FAIL %s: root's setgid file\n", p); return 1; }
	close(fd);
	const char *all[] = { "file", "sub", "fifo", "rootfile", "file2" };
	for (int i = 0; i < 5; i++) {
		snprintf(p, sizeof p, "%s/%s", d, all[i]);
		if (i == 1) rmdir(p); else unlink(p);
	}
	rmdir(d);
	return 0;
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++)
		if (check(argv[i])) return 1;
	puts("OK");
	return 0;
}
