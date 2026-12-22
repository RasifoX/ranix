/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A mount is busy only through what is open through it. A new mount namespace's
 * mounts are its own: a file open for writing in the namespace they were copied
 * from stops neither a read-only remount nor an unmount of the copies, and one
 * opened through a copy does (Linux counts each vfsmount). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
static void want(int ok, const char *what)
{
	if (ok) return;
	printf("FAIL: %s (%s)\n", what, strerror(errno));
	bad = 1;
}

static int readonly(const char *at)
{
	return mount(NULL, at, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL);
}

/* in the new namespace: fd is open for writing through the mount m was copied from */
static int copies(int fd)
{
	if (unshare(CLONE_NEWNS)) { puts("skip: no mount namespaces here"); return 0; }
	want(!mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL), "make / private");
	want(!readonly("m"), "make a copy read-only, a writer in the other namespace");
	want(open("m/g", O_CREAT | O_WRONLY, 0600) < 0 && errno == EROFS, "a file made on the read-only copy");
	want(write(fd, "x", 1) == 1, "the writer goes on");
	want(!mount(NULL, "m", NULL, MS_REMOUNT | MS_BIND, NULL), "make the copy writable again");
	int own = open("m/g", O_CREAT | O_WRONLY, 0600);
	want(own >= 0, "a file made on the copy");
	want(readonly("m") && errno == EBUSY, "read-only with a writer of its own is EBUSY");
	want(umount("m") && errno == EBUSY, "unmount with a file of its own is EBUSY");
	close(own);
	want(!umount("m"), "unmount a copy, a file open in the other namespace");
	return bad;
}

int main(int argc, char **argv)
{
	int st;
	if (chdir(argc > 1 ? argv[1] : "/tmp") || (mkdir("mntbusy", 0755) && errno != EEXIST) || chdir("mntbusy")) return 1;
	mkdir("m", 0755);
	want(!mount("tmpfs", "m", "tmpfs", 0, NULL), "mount a tmpfs");
	int fd = open("m/f", O_CREAT | O_WRONLY, 0600);
	want(fd >= 0, "open for writing");
	fflush(stdout);
	pid_t p = fork();
	if (!p) { int r = copies(fd); fflush(stdout); _exit(r); }
	waitpid(p, &st, 0);
	if (st) bad = 1;
	want(!access("m/f", F_OK), "the first namespace still has its mount");
	want(umount("m") && errno == EBUSY, "and its open file");
	close(fd);
	want(!umount("m"), "unmount");
	rmdir("m");
	if (chdir("..") || rmdir("mntbusy")) bad = 1;
	puts(bad ? "FAIL" : "OK");
	return bad;
}
