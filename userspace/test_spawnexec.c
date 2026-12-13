/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * How systemd 257 starts every service: PID 1 opens systemd-executor once
 * with O_PATH|O_CLOEXEC, then posix_spawn()s "/proc/self/fd/N" (and, with a
 * cgroup, clone3 CLONE_INTO_CGROUP). Each way must run the program:
 *   exec of /proc/self/fd/N for an O_PATH fd, with and without O_CLOEXEC,
 *   execveat(fd, "", AT_EMPTY_PATH) on an O_PATH fd,
 *   posix_spawn of /proc/self/fd/N.
 * Then again with /proc mounted noexec, as systemd mounts it (in a private
 * mount namespace): a magic link takes the open file's mount, not procfs's.
 * And a symlink on a noexec mount to this program runs it: the mount a path
 * is on is the one its walk ends on.
 * The program run is this one with "child", which exits 7.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static int bad;

static void expect7(const char *what, pid_t pid)
{
	int st = 0;
	if (pid < 0) { printf("FAIL %s: spawn: %s\n", what, strerror(errno)); bad = 1; return; }
	if (waitpid(pid, &st, 0) != pid || !WIFEXITED(st) || WEXITSTATUS(st) != 7) {
		printf("FAIL %s: status 0x%x\n", what, st); bad = 1;
	}
}

static pid_t run_path(const char *path)
{
	pid_t p = fork();
	if (p == 0) {
		char *av[] = { (char *)path, "child", NULL };
		execve(path, av, environ);
		_exit(100 + errno);
	}
	return p;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child")) return 7;
	char self[256], path[64];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
	if (n <= 0) { printf("FAIL readlink /proc/self/exe\nFAIL\n"); return 1; }
	self[n] = 0;

	int flags[2] = { O_PATH, O_PATH | O_CLOEXEC };
	for (int round = 0; round < 2; round++) {
	if (round == 1) {
		if (getuid() != 0) break;
		if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) {
			printf("FAIL unshare/private: %s\n", strerror(errno)); bad = 1; break;
		}
		if (mount("proc", "/proc", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)) {
			printf("FAIL mount proc noexec: %s\n", strerror(errno)); bad = 1; break;
		}
		mkdir("/tmp/spx", 0755);
		if (mount("tmpfs", "/tmp/spx", "tmpfs", MS_NOEXEC, NULL) == 0) {
			unlink("/tmp/spx/l");
			if (symlink(self, "/tmp/spx/l")) { printf("FAIL symlink: %s\n", strerror(errno)); bad = 1; }
			else expect7("symlink on noexec mount", run_path("/tmp/spx/l"));
			pid_t q = fork();
			if (q == 0) {   /* a file on the noexec mount itself stays EACCES */
				char *av[] = { "/tmp/spx/l2", NULL };
				int fd = open("/tmp/spx/l2", O_CREAT | O_WRONLY, 0755);
				if (fd >= 0) close(fd);
				execve("/tmp/spx/l2", av, environ);
				_exit(errno == EACCES ? 7 : 50);
			}
			expect7("file on noexec mount is EACCES", q);
			umount("/tmp/spx");
		}
		rmdir("/tmp/spx");
	}
	for (int i = 0; i < 2; i++) {
		int fd = open(self, flags[i]);
		if (fd < 0) { printf("FAIL open O_PATH: %s\n", strerror(errno)); bad = 1; continue; }
		snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
		expect7(i ? "exec /proc/self/fd O_PATH|O_CLOEXEC" : "exec /proc/self/fd O_PATH", run_path(path));

		pid_t p = fork();
		if (p == 0) {
			char *av[] = { self, "child", NULL };
			syscall(SYS_execveat, fd, "", av, environ, AT_EMPTY_PATH);
			_exit(100 + errno);
		}
		expect7(i ? "execveat O_PATH|O_CLOEXEC" : "execveat O_PATH", p);

		pid_t sp = -1;
		char *av[] = { path, "child", NULL };
		int e = posix_spawn(&sp, path, NULL, NULL, av, environ);
		if (e) { errno = e; sp = -1; }
		expect7(i ? "posix_spawn O_PATH|O_CLOEXEC" : "posix_spawn O_PATH", sp);
		close(fd);
	}
	}
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
