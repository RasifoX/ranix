// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* cgroup v2's enabling and removal, as Linux's: cgroup.subtree_control takes
 * "+ctrl -ctrl" (an unknown name EINVAL, one the cgroup lacks ENOENT), a
 * child's cgroup.controllers is what its parent enabled, enabling in a cgroup
 * holding tasks of its own is EBUSY, disabling what a child still enables is
 * EBUSY, mkdir of an existing name is EEXIST, and rmdir takes a cgroup with
 * neither tasks nor children (EBUSY otherwise) though its control files are
 * there. Ranix had no subtree_control and no rmdir (LTP's tst_cgroup broke on
 * both). Root; on its own mount; Ranix only: on Linux the hierarchy is the
 * host's. Puts the root's subtree_control back. OK. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define M "/tmp/cg2t"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

static int put(const char *f, const char *v)
{
	int fd = open(f, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int get(const char *f, char *b, size_t n)
{
	int fd = open(f, O_RDONLY);
	if (fd < 0) return -errno;
	ssize_t r = read(fd, b, n - 1);
	close(fd);
	b[r > 0 ? r : 0] = 0;
	return 0;
}

static pid_t sleeper(const char *cg)
{
	pid_t c = fork();
	if (c == 0) { pause(); _exit(0); }
	char p[32];
	snprintf(p, sizeof p, "%d\n", (int)c);
	if (put(cg, p)) { kill(c, SIGKILL); waitpid(c, NULL, 0); return -1; }
	return c;
}

int main(void)
{
	int rc = 1, mounted = 0;
	char saved[128] = "", b[256];
	pid_t c = -1;
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	mounted = 1;
	if (get(M "/cgroup.subtree_control", saved, sizeof saved)) FAIL("no cgroup.subtree_control at the root");
	int e;
	if ((e = put(M "/cgroup.subtree_control", "-cpu"))) FAIL("root -cpu: %s", strerror(-e));
	if ((e = put(M "/cgroup.subtree_control", "+memory +pids"))) FAIL("root +memory +pids: %s", strerror(-e));
	get(M "/cgroup.subtree_control", b, sizeof b);
	if (!strstr(b, "memory") || !strstr(b, "pids") || strstr(b, "cpu")) FAIL("root subtree_control reads \"%s\"", b);
	if (mkdir(M "/a", 0755)) FAIL("mkdir a: %s", strerror(errno));
	if (mkdir(M "/a", 0755) == 0 || errno != EEXIST) FAIL("a second mkdir a was not EEXIST");
	get(M "/a/cgroup.controllers", b, sizeof b);
	if (strcmp(b, "memory pids\n")) FAIL("a's cgroup.controllers \"%s\", the root enabled memory pids", b);
	if (put(M "/a/cgroup.subtree_control", "+bogus") != -EINVAL) FAIL("+bogus not EINVAL");
	if (put(M "/a/cgroup.subtree_control", "+cpu") != -ENOENT) FAIL("+cpu, which a lacks, not ENOENT");
	if ((c = sleeper(M "/a/cgroup.procs")) < 0) FAIL("moving a task into a");
	if (put(M "/a/cgroup.subtree_control", "+memory") != -EBUSY) FAIL("enabling in a cgroup with a task of its own not EBUSY");
	if (rmdir(M "/a") == 0 || errno != EBUSY) FAIL("rmdir of a cgroup with a task not EBUSY (%s)", strerror(errno));
	kill(c, SIGKILL); waitpid(c, NULL, 0); c = -1;
	if ((e = put(M "/a/cgroup.subtree_control", "+memory"))) FAIL("a +memory once empty: %s", strerror(-e));
	if (mkdir(M "/a/b", 0755)) FAIL("mkdir a/b: %s", strerror(errno));
	get(M "/a/b/cgroup.controllers", b, sizeof b);
	if (strcmp(b, "memory\n")) FAIL("a/b's cgroup.controllers \"%s\"", b);
	if (put(M "/cgroup.subtree_control", "-memory") != -EBUSY) FAIL("the root's -memory while a enables it not EBUSY");
	if (rmdir(M "/a") == 0 || errno != EBUSY) FAIL("rmdir of a cgroup with a child not EBUSY (%s)", strerror(errno));
	if (rmdir(M "/a/b")) FAIL("rmdir a/b: %s", strerror(errno));
	if ((e = put(M "/a/cgroup.subtree_control", "-memory"))) FAIL("a -memory: %s", strerror(-e));
	if (rmdir(M "/a")) FAIL("rmdir a: %s", strerror(errno));
	struct stat st;
	if (stat(M "/a", &st) == 0 || errno != ENOENT) FAIL("a is still there after rmdir");
	rc = 0;
	puts("OK");
out:
	if (c > 0) { kill(c, SIGKILL); waitpid(c, NULL, 0); }
	rmdir(M "/a/b"); put(M "/a/cgroup.subtree_control", "-memory -pids"); rmdir(M "/a");
	if (mounted) {
		put(M "/cgroup.subtree_control", "-memory -pids -cpu");
		char w[160] = "";
		for (char *t = strtok(saved, " \n"); t; t = strtok(NULL, " \n")) { strcat(w, "+"); strcat(w, t); strcat(w, " "); }
		if (w[0]) put(M "/cgroup.subtree_control", w);
		umount(M);
	}
	rmdir(M);
	return rc;
}
