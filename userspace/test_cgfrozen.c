/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* cgroup.events' "frozen" is 1 once every task below has stopped, not when
 * cgroup.freeze was written, and each change of it is announced (inotify, and
 * POLLPRI on the open file): systemd waits for it before a suspend. Which tasks
 * stop, which already count as stopped and which signals still end one, as
 * Linux. Root, own cgroup2 mount. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define M "/tmp/cgfrz"
static int bad, in = -1;
static char top[64], sub[96];
static volatile long *shared;   /* 0, 1: counters; 2: a handler ran */

#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)

static char *path(const char *cg, const char *f) { static char p[4][160]; static int i; i = (i + 1) & 3; snprintf(p[i], sizeof p[i], "%s/%s", cg, f); return p[i]; }

static int put(const char *cg, const char *f, long v)
{
	char b[24];
	int fd = open(path(cg, f), O_WRONLY), n = snprintf(b, sizeof b, "%ld", v), e;
	if (fd < 0) return errno;
	e = write(fd, b, (size_t)n) == n ? 0 : errno;
	close(fd);
	return e;
}

static int event(const char *cg, const char *key)
{
	char b[128];
	int fd = open(path(cg, "cgroup.events"), O_RDONLY), n = fd < 0 ? -1 : (int)read(fd, b, sizeof b - 1);
	if (fd >= 0) close(fd);
	b[n < 0 ? 0 : n] = 0;
	char *s = strstr(b, key);
	return s ? s[strlen(key) + 1] - '0' : -1;
}

/* the state wanted, within 5 s */
static int becomes(const char *cg, const char *key, int want)
{
	for (int i = 0; i < 1000; i++) {
		if (event(cg, key) == want) return 1;
		usleep(5000);
	}
	return 0;
}
#define FROZEN(cg, want, what) do { if (!becomes(cg, "frozen", want)) BAD("%s: frozen is not %d", what, want); } while (0)

static int told(void)
{
	char b[2048];
	struct pollfd p = { in, POLLIN, 0 };
	return poll(&p, 1, 2000) == 1 && read(in, b, sizeof b) > 0;
}
static void drain(void) { char b[2048]; usleep(250000); while (read(in, b, sizeof b) > 0) {} }

enum { SLEEPS, SPINS, READS, VFORKS, HANDLES };
static int rd[2];
static void on_usr1(int s) { (void)s; shared[2] = 1; }

static pid_t start(int kind, const char *cg)
{
	int go[2];
	if (pipe(go)) exit(1);
	pid_t c = fork();
	if (!c) {
		char x;
		close(go[1]);
		if (kind == HANDLES) signal(SIGUSR1, on_usr1);
		if (read(go[0], &x, 1) < 0) _exit(9);
		if (kind == SPINS) for (;;) shared[0]++;
		if (kind == READS) _exit(read(rd[0], &x, 1) == 1 ? 42 : 9);
		if (kind == VFORKS && !vfork()) { for (;;) pause(); }
		for (;;) pause();
	}
	close(go[0]);
	int e = put(cg, "cgroup.procs", c);
	if (e) BAD("moving a task in: %s", strerror(e));
	close(go[1]);
	usleep(20000);   /* to where it stays */
	return c;
}
static int end(pid_t c, int sig) { int st = -1; kill(c, sig); waitpid(c, &st, 0); return st; }

static void t_empty(void)
{
	drain();
	if (put(top, "cgroup.freeze", 1)) BAD("cgroup.freeze");
	FROZEN(top, 1, "an empty cgroup");
	if (!told()) BAD("no IN_MODIFY when an empty cgroup froze");
	put(top, "cgroup.freeze", 0);
	FROZEN(top, 0, "an empty cgroup thawed");
	int e = put(top, "cgroup.freeze", 2);
	if (e != ERANGE) BAD("cgroup.freeze = 2: %s, want ERANGE", strerror(e));
	if (!access(M "/cgroup.freeze", F_OK)) BAD("the root has cgroup.freeze");
}

static void t_tasks(void)
{
	int st;
	if (pipe(rd)) exit(1);
	pid_t a = start(SLEEPS, top), b = start(SPINS, top), c = start(READS, top);
	drain();
	put(top, "cgroup.freeze", 1);
	FROZEN(top, 1, "asleep, spinning, reading");
	if (!told()) BAD("no IN_MODIFY when the tasks had stopped");
	long n = shared[0];
	if (write(rd[1], "x", 1) != 1) BAD("write");
	usleep(200000);
	if (shared[0] != n) BAD("a frozen task ran on");
	if (waitpid(c, &st, WNOHANG)) BAD("a frozen read returned to its task");
	if (event(top, "frozen") != 1) BAD("data for a frozen read thawed it");
	drain();
	put(top, "cgroup.freeze", 0);
	FROZEN(top, 0, "thawed");
	if (!told()) BAD("no IN_MODIFY at the thaw");
	if (waitpid(c, &st, 0) != c || !WIFEXITED(st) || WEXITSTATUS(st) != 42) BAD("the read did not go on after the thaw: %x", st);
	for (int i = 0; i < 400 && shared[0] == n; i++) usleep(5000);
	if (shared[0] == n) BAD("the spinner did not go on");
	end(a, SIGKILL); end(b, SIGKILL);
	close(rd[0]); close(rd[1]);
}

static void t_nested(void)
{
	pid_t a = start(SLEEPS, sub);
	put(top, "cgroup.freeze", 1);
	FROZEN(top, 1, "a task one level down");
	FROZEN(sub, 1, "a frozen cgroup's child");
	put(sub, "cgroup.freeze", 1);
	put(top, "cgroup.freeze", 0);
	FROZEN(top, 0, "the parent thawed");
	if (event(sub, "frozen") != 1) BAD("the child, frozen itself, thawed with its parent");
	put(sub, "cgroup.freeze", 0);
	FROZEN(sub, 0, "the child thawed");
	end(a, SIGKILL);
	put(top, "cgroup.freeze", 1);
	char nw[128];
	snprintf(nw, sizeof nw, "%s/new", top);
	if (mkdir(nw, 0755)) BAD("mkdir in a frozen cgroup");
	if (event(nw, "frozen") != 1) BAD("a cgroup made in a frozen one is not frozen");
	rmdir(nw);
	put(top, "cgroup.freeze", 0);
}

static void t_signals(void)
{
	pid_t a = start(SLEEPS, top);
	kill(a, SIGSTOP);
	waitpid(a, NULL, WUNTRACED);
	put(top, "cgroup.freeze", 1);
	FROZEN(top, 1, "a stopped task");
	kill(a, SIGCONT);
	usleep(100000);
	FROZEN(top, 1, "SIGCONT to a stopped, frozen task");
	int st = end(a, SIGTERM);
	if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGTERM) BAD("SIGTERM to a frozen task: %x", st);
	if (!becomes(top, "populated", 0) || event(top, "frozen") != 1) BAD("after the only task died frozen");
	put(top, "cgroup.freeze", 0);

	a = start(SLEEPS, top);
	put(top, "cgroup.freeze", 1);
	FROZEN(top, 1, "to be killed");
	st = end(a, SIGKILL);
	if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) BAD("SIGKILL to a frozen task: %x", st);
	put(top, "cgroup.freeze", 0);

	a = start(HANDLES, top);
	put(top, "cgroup.freeze", 1);
	FROZEN(top, 1, "with a handler");
	kill(a, SIGUSR1);
	usleep(200000);
	if (shared[2]) BAD("a handler ran in a frozen task");
	if (event(top, "frozen") != 1) BAD("a signal thawed its task");
	put(top, "cgroup.freeze", 0);
	for (int i = 0; i < 400 && !shared[2]; i++) usleep(5000);
	if (!shared[2]) BAD("the handler did not run after the thaw");
	end(a, SIGKILL);
}

static void t_traced(void)
{
	int st;
	pid_t a = start(SLEEPS, top);
	if (ptrace(PTRACE_ATTACH, a, 0, 0)) { BAD("attach"); end(a, SIGKILL); return; }
	waitpid(a, &st, __WALL);
	put(top, "cgroup.freeze", 1);
	FROZEN(top, 1, "a task in a ptrace stop");
	ptrace(PTRACE_CONT, a, 0, 0);
	usleep(100000);
	FROZEN(top, 1, "PTRACE_CONT in a frozen cgroup");
	put(top, "cgroup.freeze", 0);
	FROZEN(top, 0, "the traced task thawed");
	end(a, SIGKILL);
}

static void t_moves(void)
{
	pid_t a = start(SPINS, M), v;
	put(top, "cgroup.freeze", 1);
	put(top, "cgroup.procs", a);
	FROZEN(top, 1, "a running task moved in");
	long n = shared[0];
	usleep(100000);
	if (shared[0] != n) BAD("moved into a frozen cgroup, it runs");
	put(M, "cgroup.procs", a);
	for (int i = 0; i < 400 && shared[0] == n; i++) usleep(5000);
	if (shared[0] == n) BAD("moved out of a frozen cgroup, it does not run");
	if (event(top, "frozen") != 1) BAD("the cgroup it left is empty and not frozen");
	end(a, SIGKILL);

	/* born in it: clone3(CLONE_INTO_CGROUP) */
	struct { uint64_t flags, pidfd, ctid, ptid, sig, stack, ssize, tls, set_tid, ntid, cg; } ca = { 0 };
	int d = open(top, O_RDONLY | O_DIRECTORY);
	ca.flags = 0x200000000ULL; ca.sig = SIGCHLD; ca.cg = (uint64_t)d;
	shared[1] = 0;
	pid_t c = (pid_t)syscall(SYS_clone3, &ca, sizeof ca);
	if (!c) { shared[1] = 1; for (;;) pause(); }
	if (c < 0) BAD("clone3: %s", strerror(errno));
	else {
		FROZEN(top, 1, "a task born in a frozen cgroup");
		usleep(100000);
		if (shared[1]) BAD("born in a frozen cgroup, it ran");
		end(c, SIGKILL);
	}
	close(d);
	put(top, "cgroup.freeze", 0);

	v = start(VFORKS, top);
	put(top, "cgroup.freeze", 1);
	FROZEN(top, 1, "a parent in vfork");
	put(top, "cgroup.freeze", 0);
	put(top, "cgroup.kill", 1);
	waitpid(v, NULL, 0);
	becomes(top, "populated", 0);
}

static void t_poll(void)
{
	char b[128];
	int fd = open(path(top, "cgroup.events"), O_RDONLY);
	struct pollfd p = { fd, POLLPRI, 0 };
	if (read(fd, b, sizeof b) <= 0) BAD("read");
	int r = poll(&p, 1, 0);
	if (r) BAD("poll of a file just read: %d %x", r, p.revents);
	put(top, "cgroup.freeze", 1);
	r = poll(&p, 1, 2000);
	if (r != 1 || !(p.revents & POLLPRI)) BAD("no POLLPRI when it froze: %d %x", r, p.revents);
	close(fd);
	put(top, "cgroup.freeze", 0);
}

/* A task is never stopped inside the kernel, where it may hold a lock: others
 * keep making names in the directory it works in. */
static void t_locks(void)
{
	char d[2][64];
	for (int i = 0; i < 2; i++) snprintf(d[i], sizeof d[i], M ".d/%d", i);
	mkdir(M ".d", 0755);
	pid_t w[4];
	for (int i = 0; i < 4; i++) {
		w[i] = fork();
		if (!w[i]) { for (;;) { mkdir(d[0], 0755); rmdir(d[0]); } }
		put(top, "cgroup.procs", w[i]);
	}
	for (int i = 0; i < 150 && !bad; i++) {
		put(top, "cgroup.freeze", 1);
		FROZEN(top, 1, "tasks busy in the kernel");
		pid_t c = fork();
		if (!c) { for (int k = 0; k < 20; k++) { mkdir(d[1], 0755); rmdir(d[1]); } _exit(0); }
		int st, k = 0;
		while (waitpid(c, &st, WNOHANG) == 0 && k < 1000) { usleep(5000); k++; }
		if (k == 1000) BAD("round %d: a frozen task holds a kernel lock", i);
		put(top, "cgroup.freeze", 0);
		if (k == 1000) waitpid(c, &st, 0);
	}
	for (int i = 0; i < 4; i++) end(w[i], SIGKILL);
	rmdir(d[0]); rmdir(d[1]); rmdir(M ".d");
}

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL) && errno != EBUSY) { printf("FAIL mount: %s\n", strerror(errno)); return 1; }
	snprintf(top, sizeof top, M "/frz.%d", (int)getpid());
	snprintf(sub, sizeof sub, "%s/sub", top);
	if (mkdir(top, 0755) || mkdir(sub, 0755)) { printf("FAIL mkdir: %s\n", strerror(errno)); return 1; }
	in = inotify_init1(IN_NONBLOCK);
	if (inotify_add_watch(in, path(top, "cgroup.events"), IN_MODIFY) < 0) BAD("watch: %s", strerror(errno));
	t_empty();
	t_tasks();
	t_nested();
	t_signals();
	t_traced();
	t_moves();
	t_poll();
	t_locks();
	put(top, "cgroup.kill", 1);
	usleep(100000);
	rmdir(sub); rmdir(top);
	umount(M); rmdir(M);
	puts(bad ? "FAILED" : "OK");
	return bad;
}
