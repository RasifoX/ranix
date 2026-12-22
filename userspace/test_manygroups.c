// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* setgroups takes up to 65536 groups (NGROUPS_MAX), as /proc/sys/kernel/
 * ngroups_max says; Ranix kept 32 in the task (LTP setgroups03). The list is
 * the task's for file access, across fork, in /proc/self/status and for the
 * peer of a unix socket (SO_PEERGROUPS), and one task's change is not
 * another's. Root. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); return 1; } while (0)
#define MANY 65536
#ifndef SO_PEERGROUPS
#define SO_PEERGROUPS 59
#endif

static gid_t in[MANY + 1], out[MANY + 1];

static int status_groups(void)
{
	FILE *f = fopen("/proc/self/status", "r");
	static char line[MANY * 12];
	int n = -1, after = 0;
	while (f && fgets(line, sizeof line, f)) {
		if (!strncmp(line, "Groups:", 7)) {
			n = 0;
			for (char *t = strtok(line + 7, " \t\n"); t; t = strtok(NULL, " \t\n")) n++;
		} else if (!strncmp(line, "VmRSS:", 6)) after = 1;
	}
	if (f) fclose(f);
	return after ? n : -2;
}

static int as_user(const char *path, int want)
{
	pid_t p = fork();
	if (!p) {
		if (setresgid(4000000, 4000000, 4000000) || setresuid(12345, 12345, 12345)) _exit(9);
		int fd = open(path, O_RDONLY);
		_exit((fd >= 0) == want ? 0 : 1);
	}
	int st;
	return waitpid(p, &st, 0) == p && WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1;
}

int main(void)
{
	/* the greatest first: the kernel keeps them in order */
	for (int i = 0; i <= MANY; i++) in[i] = (gid_t)(1000 + 2 * (MANY - i));
	if (syscall(SYS_setgroups, MANY + 1, in) != -1 || errno != EINVAL) FAIL("65537 groups: errno %d, want EINVAL", errno);
	if (syscall(SYS_setgroups, MANY, (void *)-1L) != -1 || errno != EFAULT) FAIL("bad list: errno %d, want EFAULT", errno);
	if (syscall(SYS_setgroups, MANY, in)) FAIL("65536 groups: errno %d", errno);
	if (syscall(SYS_getgroups, 0, NULL) != MANY) FAIL("getgroups count %ld", syscall(SYS_getgroups, 0, NULL));
	if (syscall(SYS_getgroups, MANY - 1, out) != -1 || errno != EINVAL) FAIL("a short list: errno %d, want EINVAL", errno);
	if (syscall(SYS_getgroups, MANY, out) != MANY) FAIL("getgroups: errno %d", errno);
	for (int i = 0; i < MANY; i++)
		if (out[i] != in[MANY - 1 - i]) FAIL("group %d is %u, want %u", i, out[i], in[MANY - 1 - i]);
	int n = status_groups();
	if (n != MANY) FAIL("/proc/self/status lists %d groups", n);

	/* by a name in the working directory: the way to it is not the question */
	char dir[64];
	const char *path = "f";
	snprintf(dir, sizeof dir, "/tmp/manygroups.%d", getpid());
	if (mkdir(dir, 0755) || chdir(dir)) FAIL("mkdir: errno %d", errno);
	int fd = open(path, O_CREAT | O_WRONLY, 0040);
	if (fd < 0) FAIL("create: errno %d", errno);
	close(fd);
	int bad = 0;
	static const int at[] = { 0, 40, MANY / 2 + 1, MANY - 1 };
	for (unsigned i = 0; i < 4; i++) {
		if (chown(path, 0, in[at[i]]) || chmod(path, 0040) || as_user(path, 1)) bad = bad ? bad : 1 + (int)i;
	}
	if (chown(path, 0, in[7] + 1) || chmod(path, 0040) || as_user(path, 0)) bad = 9;   /* no such group in it */
	unlink(path);
	if (chdir("/") || rmdir(dir)) bad = bad ? bad : 10;
	if (bad) FAIL("file access by group, case %d", bad);

	/* the peer's groups are those of the moment of the connection */
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) FAIL("socketpair: errno %d", errno);
	gid_t two[2] = { 77, 55 };
	pid_t p = fork();
	if (!p) _exit(setgroups(2, two) || getgroups(MANY, out) != 2 || out[0] != 55 || out[1] != 77 ? 1 : 0);
	int st;
	if (waitpid(p, &st, 0) != p || st) FAIL("the child's own list: %x", st);
	if (getgroups(0, NULL) != MANY) FAIL("a child's setgroups changed the parent's");
	if (setgroups(0, NULL) || getgroups(0, NULL) != 0) FAIL("no groups: %d", getgroups(0, NULL));
	for (int i = 0; i < 2; i++) {
		socklen_t len = sizeof(gid_t) * MANY;
		memset(out, 0, sizeof out);
		if (getsockopt(sv[i], SOL_SOCKET, SO_PEERGROUPS, out, &len)) FAIL("SO_PEERGROUPS: errno %d", errno);
		if (len != sizeof(gid_t) * MANY || out[0] != in[MANY - 1] || out[MANY - 1] != in[0])
			FAIL("SO_PEERGROUPS: %u bytes, %u..%u", (unsigned)len, out[0], out[MANY - 1]);
	}
	puts("OK");
	return 0;
}
