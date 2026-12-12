/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* execve ends every other thread of the process before the new image runs, as
 * Linux de_thread, and a ptrace attach never straddles an exec that changes
 * the ids (Linux cred_guard_mutex). Run as root; the processes drop to nobody.
 *   A. nobody's process with a thread writing a pipe every millisecond and a
 *      thread asleep in read() execs a setuid-root copy of this binary from
 *      its main thread: the new image has euid 0, one entry in
 *      /proc/self/task, and the writer has stopped
 *   B. the same with a plain (not setuid) copy: every exec does it
 *   C. a setuid exec made by a thread that is not the main one: the writer
 *      has stopped by the time the new image runs
 *   D. for 3 s, nobody keeps attaching to its child, which execs the setuid
 *      copy and then (back to nobody) the plain copy over and over: no attach
 *      may leave it traced while its euid is 0
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NOBODY 65534
#define SUID   "/tmp/execthr_suid"
#define PLAIN  "/tmp/execthr_plain"

static int fails;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)

static int hb_fd;
static void *writer(void *a) { (void)a; for (;;) { if (write(hb_fd, "x", 1) < 0) break; usleep(1000); } return NULL; }
static int idle_fd;
static void *sleeper(void *a) { char c; (void)a; (void)read(idle_fd, &c, 1); return NULL; }

static int count_tasks(void)
{
	DIR *d = opendir("/proc/self/task");
	if (!d) return -1;
	int n = 0;
	struct dirent *e;
	while ((e = readdir(d))) if (e->d_name[0] != '.') n++;
	closedir(d);
	return n;
}

/* the new image: exit status 0 if all is as it must be, else the step */
static int stage2(int rfd, int want_euid, int check_tasks)
{
	if ((int)geteuid() != want_euid) return 10;
	if (check_tasks && count_tasks() != 1) return 11;
	fcntl(rfd, F_SETFL, O_NONBLOCK);
	char buf[4096];
	while (read(rfd, buf, sizeof buf) > 0) ;   /* what came before the exec */
	usleep(100 * 1000);
	if (read(rfd, buf, sizeof buf) > 0) return 12;   /* written after it */
	return 0;
}

static void become_nobody(void)
{
	if (setgroups(0, NULL) || setgid(NOBODY) || setuid(NOBODY)) _exit(30);
	prctl(PR_SET_DUMPABLE, 1, 0, 0, 0);
}

static const char *exec_bin;
static char exec_fd[16], exec_euid[16], exec_tasks[4];
static void do_exec(void)
{
	execl(exec_bin, exec_bin, "stage2", exec_fd, exec_euid, exec_tasks, (char *)NULL);
	_exit(31);
}
static void *exec_thread(void *a) { (void)a; usleep(50 * 1000); do_exec(); return NULL; }

/* A, B, C: a child as nobody with a writer and a sleeper thread execs bin */
static void threaded_exec(const char *what, const char *bin, int want_euid, int from_thread)
{
	pid_t c = fork();
	if (c == 0) {
		int p[2], q[2];
		become_nobody();
		if (pipe(p) || pipe(q)) _exit(32);
		hb_fd = p[1];
		idle_fd = q[0];
		pthread_t t;
		if (pthread_create(&t, NULL, writer, NULL) || pthread_create(&t, NULL, sleeper, NULL)) _exit(33);
		exec_bin = bin;
		snprintf(exec_fd, sizeof exec_fd, "%d", p[0]);
		snprintf(exec_euid, sizeof exec_euid, "%d", want_euid);
		strcpy(exec_tasks, from_thread ? "0" : "1");
		if (from_thread) {
			if (pthread_create(&t, NULL, exec_thread, NULL)) _exit(34);
			for (;;) pause();
		}
		usleep(50 * 1000);
		do_exec();
	}
	int st = 0;
	if (waitpid(c, &st, 0) != c) { BAD("%s: waitpid errno=%d", what, errno); return; }
	if (!WIFEXITED(st) || WEXITSTATUS(st)) {
		int code = WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st);
		BAD("%s: status %d (%s)", what, code,
		    code == 10 ? "wrong euid" : code == 11 ? "other threads left" :
		    code == 12 ? "old thread still running" : "setup");
	}
}

/* D, the child: plain and setuid copies in turn, back to nobody each time */
static int chain(int n)
{
	if (n <= 0) return 0;
	if (geteuid() == 0 && setuid(NOBODY)) return 40;
	char a[16];
	snprintf(a, sizeof a, "%d", n - 1);
	const char *next = (n & 1) ? SUID : PLAIN;
	execl(next, next, "chain", a, (char *)NULL);
	return 41;
}

static long status_euid(pid_t pid)
{
	char path[64], buf[2048];
	snprintf(path, sizeof path, "/proc/%d/status", (int)pid);
	int fd = open(path, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, sizeof buf - 1);
	close(fd);
	if (n <= 0) return -1;
	buf[n] = 0;
	char *u = strstr(buf, "\nUid:");
	if (!u) return -1;
	long r, e;
	if (sscanf(u + 5, "%ld %ld", &r, &e) != 2) return -1;
	return e;
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

/* D, the attacher (nobody, the chain's parent) */
static int attach_race(void)
{
	become_nobody();
	signal(SIGTRAP, SIG_IGN);   /* inherited: a SIGTRAP left after a detach does no harm */
	pid_t c = fork();
	if (c == 0) { execl(PLAIN, PLAIN, "chain", "1000000", (char *)NULL); _exit(42); }
	int bad = 0, attached = 0;
	double end = now_s() + 3.0;
	while (now_s() < end) {
		if (ptrace(PTRACE_ATTACH, c, NULL, NULL) != 0) continue;
		attached++;
		int st = 0;
		if (waitpid(c, &st, __WALL) != c || !WIFSTOPPED(st)) break;   /* gone */
		if (status_euid(c) == 0) bad++;
		ptrace(PTRACE_DETACH, c, NULL, NULL);
		kill(c, SIGCONT);
	}
	kill(c, SIGKILL);
	while (waitpid(c, NULL, __WALL) > 0) ;
	printf("attach-race: %d attaches, %d into euid 0\n", attached, bad);
	return bad ? 50 : 0;
}

static int copy_bin(const char *src, const char *dst, mode_t mode)
{
	int in = open(src, O_RDONLY);
	unlink(dst);
	int out = open(dst, O_CREAT | O_WRONLY, 0700);
	if (in < 0 || out < 0) return -1;
	char b[65536];
	ssize_t n;
	while ((n = read(in, b, sizeof b)) > 0) if (write(out, b, (size_t)n) != n) return -1;
	close(in); close(out);
	return chown(dst, 0, 0) || chmod(dst, mode) ? -1 : 0;
}

int main(int argc, char **argv)
{
	if (argc == 5 && !strcmp(argv[1], "stage2")) return stage2(atoi(argv[2]), atoi(argv[3]), atoi(argv[4]));
	if (argc == 3 && !strcmp(argv[1], "chain")) return chain(atoi(argv[2]));
	if (geteuid() != 0) { puts("FAIL run as root"); return 1; }

	char self[4096];
	ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1);
	if (n < 0) { puts("FAIL readlink /proc/self/exe"); return 1; }
	self[n] = 0;
	if (copy_bin(self, SUID, 04755) || copy_bin(self, PLAIN, 0755)) { puts("FAIL copy"); return 1; }

	threaded_exec("A setuid exec from main thread", SUID, 0, 0);
	threaded_exec("B plain exec from main thread", PLAIN, NOBODY, 0);
	threaded_exec("C setuid exec from another thread", SUID, 0, 1);

	pid_t c = fork();
	if (c == 0) { alarm(20); _exit(attach_race()); }
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st))
		BAD("D attach during exec: status %d", WIFEXITED(st) ? WEXITSTATUS(st) : 128 + WTERMSIG(st));

	unlink(SUID);
	unlink(PLAIN);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
