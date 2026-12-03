// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* clone3 CLONE_INTO_CGROUP as Linux's (5.7): the child is born in the cgroup
 * the fd names (it is in that cgroup's cgroup.procs from its start; the fd may
 * be O_PATH, as LTP's clone303 opens it: Ranix said EBADF), an fd that
 * is not a cgroup directory is EBADF, a cgroup that enables controllers for its
 * children is EBUSY (no internal process), and with CLONE_THREAD EINVAL. Ranix
 * took the flag and left the child where its parent was (LTP clone303). Root,
 * on its own cgroup2 mount; Ranix only (on Linux the hierarchy is the host's). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_clone3
#define SYS_clone3 435
#endif
#define CLONE_INTO_CGROUP_ 0x200000000ULL
#define M "/tmp/cgct"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

struct ca { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; };

static long clone_into(int cgfd, uint64_t extra)
{
	struct ca a;
	memset(&a, 0, sizeof a);
	a.flags = CLONE_INTO_CGROUP_ | extra;
	a.exit_signal = (extra & CLONE_THREAD) ? 0 : SIGCHLD;
	a.cgroup = (uint64_t)cgfd;
	long r = syscall(SYS_clone3, &a, sizeof a);
	if (r == 0) { pause(); _exit(0); }
	return r < 0 ? -errno : r;
}

static int put(const char *f, const char *v)
{
	int fd = open(f, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int procs_has(const char *f, long pid)
{
	char b[256] = {0};
	int fd = open(f, O_RDONLY);
	if (fd < 0) return 0;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	if (n <= 0) return 0;
	for (char *t = strtok(b, "\n"); t; t = strtok(NULL, "\n")) if (atol(t) == pid) return 1;
	return 0;
}

int main(void)
{
	int rc = 1, mounted = 0, fa = -1, fb = -1;
	long c = 0;
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	mounted = 1;
	if (mkdir(M "/a", 0755) || mkdir(M "/b", 0755)) FAIL("mkdir: %s", strerror(errno));
	fa = open(M "/a", O_RDONLY | O_DIRECTORY);
	if (fa < 0) FAIL("open a: %s", strerror(errno));
	c = clone_into(fa, 0);
	if (c < 0) FAIL("clone3 CLONE_INTO_CGROUP: %s", strerror((int)-c));
	if (!procs_has(M "/a/cgroup.procs", c)) FAIL("the child %ld is not in the cgroup it was born into", c);
	if (procs_has(M "/cgroup.procs", c)) FAIL("the child is in the root cgroup too");
	kill((pid_t)c, SIGKILL); waitpid((pid_t)c, NULL, 0); c = 0;
	{
		int fp = open(M "/a", O_PATH | O_DIRECTORY);
		c = clone_into(fp, 0);
		close(fp);
		if (c < 0) FAIL("clone3 with an O_PATH cgroup fd: %s (Linux takes it)", strerror((int)-c));
		if (!procs_has(M "/a/cgroup.procs", c)) FAIL("the child of an O_PATH fd is not in the cgroup");
		kill((pid_t)c, SIGKILL); waitpid((pid_t)c, NULL, 0); c = 0;
	}
	int reg = open(M "/a/cgroup.procs", O_RDONLY);
	long e = clone_into(reg, 0);
	close(reg);
	if (e != -EBADF) FAIL("a cgroup file, not a directory: %s, Linux EBADF", e < 0 ? strerror((int)-e) : "made a child");
	if (put(M "/cgroup.subtree_control", "+pids")) FAIL("root +pids");
	if (put(M "/b/cgroup.subtree_control", "+pids")) FAIL("b +pids");
	fb = open(M "/b", O_RDONLY | O_DIRECTORY);
	e = clone_into(fb, 0);
	if (e != -EBUSY) { if (e > 0) { kill((pid_t)e, SIGKILL); waitpid((pid_t)e, NULL, 0); } FAIL("into a cgroup enabling controllers: %s, Linux EBUSY", e < 0 ? strerror((int)-e) : "made a child"); }
	e = clone_into(fa, CLONE_THREAD | CLONE_SIGHAND | CLONE_VM);
	if (e != -EINVAL) FAIL("with CLONE_THREAD: %s, EINVAL", e < 0 ? strerror((int)-e) : "made a thread");
	rc = 0;
	puts("OK");
out:
	if (c > 0) { kill((pid_t)c, SIGKILL); waitpid((pid_t)c, NULL, 0); }
	if (fa >= 0) close(fa);
	if (fb >= 0) close(fb);
	if (mounted) {
		put(M "/b/cgroup.subtree_control", "-pids");
		put(M "/cgroup.subtree_control", "-pids");
		rmdir(M "/a"); rmdir(M "/b");
		umount(M);
	}
	rmdir(M);
	return rc;
}
