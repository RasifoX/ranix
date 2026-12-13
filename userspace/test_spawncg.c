/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * clone3 CLONE_INTO_CGROUP as systemd 257 starts every service: cgroup2 on
 * a directory, a slice and a service cgroup under it (controllers enabled on
 * the way down, as systemd does), the service cgroup opened
 * O_PATH|O_DIRECTORY|O_CLOEXEC, and the child born there by clone3, as root.
 * The child must start in that cgroup (/proc/self/cgroup) and exit 7.
 * Usage: test_spawncg [MOUNTPOINT] (default: a new dir under /tmp).
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef CLONE_INTO_CGROUP
#define CLONE_INTO_CGROUP 0x200000000ULL
#endif
struct ca { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup; };

#if defined(__x86_64__)
/* clone3 with CLONE_VM, as glibc's posix_spawn/pidfd_spawn: the child runs fn
 * on the given stack and exits with its result. */
static long clone3_vm(struct ca *a, int (*fn)(void *), void *arg)
{
	register long r12 __asm__("r12") = (long)fn;
	register long r13 __asm__("r13") = (long)arg;
	long ret;
	__asm__ volatile(
		"mov $435, %%eax\n\t"
		"syscall\n\t"
		"test %%rax, %%rax\n\t"
		"jnz 1f\n\t"
		"and $-16, %%rsp\n\t"
		"mov %%r13, %%rdi\n\t"
		"call *%%r12\n\t"
		"mov %%eax, %%edi\n\t"
		"mov $60, %%eax\n\t"
		"syscall\n\t"
		"1:\n\t"
		: "=a"(ret)
		: "D"(a), "S"(sizeof *a), "r"(r12), "r"(r13)
		: "rcx", "r11", "memory");
	return ret;
}
static int exec_child(void *arg)
{
	char *av[] = { (char *)arg, "child", NULL };
	char *ev[] = { NULL };
	execve((char *)arg, av, ev);
	return 100 + errno;
}
#endif

static void put(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY);
	if (fd < 0 || write(fd, s, strlen(s)) < 0) printf("note: %s <- %s: %s\n", path, s, strerror(errno));
	if (fd >= 0) close(fd);
}

int main(int argc, char **argv)
{
	char mp[128] = "/tmp/cgi";
	if (argc > 1 && !strcmp(argv[1], "child")) {
		char buf[256] = {0};
		int c = open("/proc/self/cgroup", O_RDONLY);
		ssize_t n = c >= 0 ? read(c, buf, sizeof buf - 1) : -1;
		return n > 0 && strstr(buf, "/t.slice/x.service") ? 7 : 8;
	}
	if (argc > 1) snprintf(mp, sizeof mp, "%s", argv[1]);
	mkdir(mp, 0755);
	int mounted = 0;
	if (mount("cgroup2", mp, "cgroup2", MS_NOSUID | MS_NODEV | MS_NOEXEC, "nsdelegate,memory_recursiveprot") == 0) mounted = 1;
	else if (errno != EBUSY) { printf("FAIL mount cgroup2: %s\nFAIL\n", strerror(errno)); return 1; }
	char p[256], q[256];
	snprintf(p, sizeof p, "%s/cgroup.subtree_control", mp); put(p, "+pids +memory");
	snprintf(p, sizeof p, "%s/t.slice", mp); mkdir(p, 0755);
	snprintf(q, sizeof q, "%s/cgroup.subtree_control", p); put(q, "+pids +memory");
	snprintf(p, sizeof p, "%s/t.slice/x.service", mp); mkdir(p, 0755);
	int bad = 0;
	int fd = open(p, O_PATH | O_DIRECTORY | O_CLOEXEC);
	if (fd < 0) { printf("FAIL open %s: %s\n", p, strerror(errno)); bad = 1; }
	else {
		struct ca a; memset(&a, 0, sizeof a);
		a.flags = CLONE_INTO_CGROUP; a.exit_signal = SIGCHLD; a.cgroup = (uint64_t)fd;
		long pid = syscall(SYS_clone3, &a, sizeof a);
		if (pid == 0) {
			char buf[256] = {0};
			int c = open("/proc/self/cgroup", O_RDONLY);
			ssize_t n = c >= 0 ? read(c, buf, sizeof buf - 1) : -1;
			_exit(n > 0 && strstr(buf, "/t.slice/x.service") ? 7 : 8);
		}
		if (pid < 0) { printf("FAIL clone3 CLONE_INTO_CGROUP: %s\n", strerror(errno)); bad = 1; }
		else {
			int st = 0; waitpid(pid, &st, 0);
			if (!WIFEXITED(st) || WEXITSTATUS(st) != 7) { printf("FAIL child status 0x%x (8: not in the cgroup)\n", st); bad = 1; }
		}
#if defined(__x86_64__)
		/* as systemd: the program opened O_PATH|O_CLOEXEC, run as
		 * /proc/self/fd/N by a CLONE_VM|CLONE_VFORK|CLONE_PIDFD child born
		 * in the cgroup */
		char self[256], xp[64];
		ssize_t sn = readlink("/proc/self/exe", self, sizeof self - 1);
		int xfd = sn > 0 ? (self[sn] = 0, open(self, O_PATH | O_CLOEXEC)) : -1;
		if (xfd < 0) { printf("FAIL open self O_PATH\n"); bad = 1; }
		else {
			snprintf(xp, sizeof xp, "/proc/self/fd/%d", xfd);
			static char stack[64 * 1024] __attribute__((aligned(16)));
			int pidfd = -1;
			struct ca a; memset(&a, 0, sizeof a);
			a.flags = 0x100 /* CLONE_VM */ | 0x4000 /* CLONE_VFORK */ | 0x1000 /* CLONE_PIDFD */ | CLONE_INTO_CGROUP;
			a.pidfd = (uint64_t)(uintptr_t)&pidfd; a.exit_signal = SIGCHLD;
			a.stack = (uint64_t)(uintptr_t)stack; a.stack_size = sizeof stack; a.cgroup = (uint64_t)fd;
			long pid = clone3_vm(&a, exec_child, xp);
			if (pid < 0) { printf("FAIL clone3 VM|VFORK|PIDFD|INTO_CGROUP: %s\n", strerror((int)-pid)); bad = 1; }
			else {
				int st = 0; waitpid(pid, &st, 0);
				if (!WIFEXITED(st) || WEXITSTATUS(st) != 7) {
					printf("FAIL spawned exec: status 0x%x (8: wrong cgroup, 1xx: exec errno 1xx-100)\n", st); bad = 1;
				}
			}
			if (pidfd >= 0) close(pidfd);
			close(xfd);
		}
#endif
		close(fd);
	}
	rmdir(p);
	snprintf(p, sizeof p, "%s/t.slice", mp); rmdir(p);
	if (mounted) umount(mp);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
