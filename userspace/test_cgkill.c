// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* cgroup.kill as Linux's (5.14): "1" SIGKILLs every task in the cgroup and
 * below, including children forked while the kill runs (five tasks forking in
 * a loop are put in and the cgroup must empty and be removable within 5 s);
 * anything else is EINVAL; the root has no such file. Ranix had none (LTP
 * cgroup_core03 TCONF). Root, on its own cgroup2 mount; Ranix only (on Linux
 * the hierarchy is the host's). OK. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define M "/tmp/cgkt"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

static int put(const char *f, const char *v)
{
	int fd = open(f, O_WRONLY);
	if (fd < 0) return -errno;
	int r = write(fd, v, strlen(v)) < 0 ? -errno : 0;
	close(fd);
	return r;
}

static int procs_empty(const char *f)
{
	char b[64] = {0};
	int fd = open(f, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	return n == 0;
}

int main(void)
{
	int rc = 1, mounted = 0;
	pid_t kids[5] = {0};
	struct stat st;
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	mounted = 1;
	if (stat(M "/cgroup.kill", &st) == 0) FAIL("the root has a cgroup.kill (Linux: not on the root)");
	if (mkdir(M "/k", 0755)) FAIL("mkdir: %s", strerror(errno));
	if (put(M "/k/cgroup.kill", "2") != -EINVAL) FAIL("cgroup.kill \"2\" not EINVAL");
	for (int i = 0; i < 5; i++) {
		int p[2];
		if (pipe(p)) FAIL("pipe");
		kids[i] = fork();
		if (kids[i] == 0) {
			char z;
			close(p[1]);
			if (read(p[0], &z, 1) != 1) _exit(1);   /* moved first */
			for (;;) {                             /* fork, the children sleeping */
				pid_t g = fork();
				if (g == 0) { pause(); _exit(0); }
				if (g < 0) usleep(1000);
				while (waitpid(-1, NULL, WNOHANG) > 0) ;
			}
		}
		close(p[0]);
		char pid[16];
		snprintf(pid, sizeof pid, "%d\n", (int)kids[i]);
		if (put(M "/k/cgroup.procs", pid)) FAIL("moving a task in");
		if (write(p[1], "x", 1) != 1) FAIL("start");
		close(p[1]);
	}
	usleep(200000);
	int e;
	if ((e = put(M "/k/cgroup.kill", "1\n"))) FAIL("cgroup.kill 1: %s", strerror(-e));
	for (int i = 0; i < 5; i++) {
		int s;
		waitpid(kids[i], &s, 0);
		if (!WIFSIGNALED(s) || WTERMSIG(s) != SIGKILL) FAIL("task %d was not SIGKILLed", i);
		kids[i] = 0;
	}
	struct timespec t0, t;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (;;) {
		if (procs_empty(M "/k/cgroup.procs") == 1 && rmdir(M "/k") == 0) break;
		clock_gettime(CLOCK_MONOTONIC, &t);
		if (t.tv_sec - t0.tv_sec > 5) FAIL("the cgroup did not empty within 5 s (a child forked during the kill outlived it?)");
		usleep(20000);
	}
	rc = 0;
	puts("OK");
out:
	for (int i = 0; i < 5; i++) if (kids[i] > 0) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
	if (mounted) {
		put(M "/k/cgroup.kill", "1");
		usleep(100000);
		rmdir(M "/k");
		umount(M);
	}
	rmdir(M);
	return rc;
}
