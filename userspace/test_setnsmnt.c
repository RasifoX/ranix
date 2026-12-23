/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* setns() into another process's mount namespace, as nsenter -t PID -m does.
 * Linux lets a task with CAP_SYS_ADMIN and CAP_SYS_CHROOT join it through
 * /proc/PID/ns/mnt, or through a pidfd with CLONE_NEWNS (5.8), and moves the
 * joiner's root and cwd to the namespace's root: cwd reads "/" afterwards. A
 * task that shares its root and cwd with a thread gets EINVAL, as does a
 * pidfd with no namespace named. A child unshares a mount namespace and mounts
 * a tmpfs with a file in it; the parent does not see the file, a helper that
 * joins by each form does. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif

#define D "/tmp/setnsmnt.d"
#define MARK D "/mark"

/* in a helper: join child's mount namespace by fd, see the mark, cwd "/" */
static int join(const char *how, int fd)
{
	if (chdir("/tmp")) { printf("FAIL %s: chdir /tmp: %s\n", how, strerror(errno)); return 1; }
	if (setns(fd, CLONE_NEWNS)) { printf("FAIL %s: setns: %s\n", how, strerror(errno)); return 1; }
	char cwd[256];
	if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, "/")) {
		printf("FAIL %s: cwd \"%s\" after setns, want \"/\"\n", how, cwd);
		return 1;
	}
	if (access(MARK, F_OK)) { printf("FAIL %s: %s not seen in the joined namespace: %s\n", how, MARK, strerror(errno)); return 1; }
	return 0;
}

static int helper(const char *how, int fd)
{
	pid_t h = fork();
	if (h == 0) _exit(join(how, fd));
	int st = 0;
	waitpid(h, &st, 0);
	return !WIFEXITED(st) || WEXITSTATUS(st);
}

static void *idle(void *a) { pause(); return a; }

/* a task whose fs is shared with a thread cannot join (EINVAL) */
static int threaded(int fd)
{
	pid_t h = fork();
	if (h == 0) {
		pthread_t t;
		if (pthread_create(&t, NULL, idle, NULL)) _exit(2);
		int r = setns(fd, CLONE_NEWNS);
		if (r == 0 || errno != EINVAL) {
			printf("FAIL setns from a threaded task: %s, want EINVAL\n", r ? strerror(errno) : "joined");
			_exit(1);
		}
		_exit(0);
	}
	int st = 0;
	waitpid(h, &st, 0);
	return !WIFEXITED(st) || WEXITSTATUS(st);
}

int main(void)
{
	int go[2], done[2];
	setvbuf(stdout, NULL, _IONBF, 0);   /* the children's FAIL lines too, when stdout is a pipe */
	mkdir(D, 0755);
	if (pipe(go) || pipe(done)) { printf("FAIL pipe\n"); return 1; }
	pid_t c = fork();
	if (c == 0) {
		char b = 1;
		if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) ||
		    mount("tmpfs", D, "tmpfs", 0, NULL)) b = 0;
		int fd = b ? open(MARK, O_CREAT | O_WRONLY, 0644) : -1;
		if (fd < 0) b = 0; else close(fd);
		write(go[1], &b, 1);
		read(done[0], &b, 1);
		_exit(0);
	}
	char b = 0;
	int fails = 0;
	if (read(go[0], &b, 1) != 1 || !b) { printf("FAIL the child's tmpfs\n"); fails++; goto out; }
	if (access(MARK, F_OK) == 0) { printf("FAIL the child's tmpfs shows in the parent's namespace\n"); fails++; }

	char p[64];
	snprintf(p, sizeof p, "/proc/%d/ns/mnt", (int)c);
	int nfd = open(p, O_RDONLY);
	if (nfd < 0) { printf("FAIL open %s: %s\n", p, strerror(errno)); fails++; }
	else {
		fails += helper("/proc/PID/ns/mnt", nfd);
		fails += threaded(nfd);
		close(nfd);
	}
	int pfd = syscall(SYS_pidfd_open, c, 0);
	if (pfd < 0) { printf("FAIL pidfd_open: %s\n", strerror(errno)); fails++; }
	else {
		fails += helper("pidfd", pfd);
		if (setns(pfd, 0) == 0 || errno != EINVAL) { printf("FAIL setns(pidfd, 0): %s, want EINVAL\n", strerror(errno)); fails++; }
		close(pfd);
	}
	if (access(MARK, F_OK) == 0) { printf("FAIL the parent moved namespaces\n"); fails++; }
out:
	write(done[1], &b, 1);
	waitpid(c, NULL, 0);
	rmdir(D);
	printf("%s\n", fails ? "FAIL" : "OK");
	return fails != 0;
}
