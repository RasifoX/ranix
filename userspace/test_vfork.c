// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* vfork, as Linux: the child runs on the parent's memory and nothing is copied
 * for it. What it writes is there afterwards (errno of an exec that failed, the
 * usual way to report one); the parent's pages take no fault again; its other
 * threads run on meanwhile. The parent sleeps until the child execs or ends: a
 * signal it handles waits for that, one that kills it does not, and the child
 * then goes on alone. The same with namespaces of the child's own. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/shm.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BIG_PAGES  8192          /* 32 MB */
#define CHILD_MS   60            /* how long a child keeps its parent waiting */
#define LONG_MS    600

static volatile int fails, wrote, phase, seen_phase = -1, count, stop;
static long ps;

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fails = fails + 1; } while (0)

static void ms_sleep(long ms)
{
	struct timespec t = { ms / 1000, ms % 1000 * 1000000 };
	while (nanosleep(&t, &t) && errno == EINTR) ;
}

static long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int status_of(pid_t c)
{
	int st = -1;
	while (waitpid(c, &st, 0) < 0 && errno == EINTR) ;
	return st;
}

static void shares(void)
{
	pid_t c = vfork();
	if (!c) { wrote = 1; _exit(7); }
	int here = wrote;   /* the child has ended: no wait needed to see it */
	int st = status_of(c);
	if (!here) FAIL("the child's write is not in the parent's memory");
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 7) FAIL("exit status %x", st);

	static volatile int err;
	c = vfork();
	if (!c) { execl("/nonexistent/program", "x", (char *)0); err = errno; _exit(127); }
	if (err != ENOENT) FAIL("a failed exec's errno did not reach the parent: %d", err);
	status_of(c);
}

/* An exec in the child leaves the parent's memory and stack whole */
static void execs(char *self)
{
	unsigned char mark[4096];
	memset(mark, 0x5a, sizeof mark);
	pid_t c = vfork();
	if (!c) { execl(self, self, "exit3", (char *)0); _exit(126); }
	int st = status_of(c);
	if (!WIFEXITED(st) || WEXITSTATUS(st) != 3) FAIL("exec in the child: status %x", st);
	for (size_t i = 0; i < sizeof mark; i++)
		if (mark[i] != 0x5a) { FAIL("the parent's stack changed over the child's exec"); break; }
}

static long minor_faults(void)
{
	struct rusage r;
	getrusage(RUSAGE_SELF, &r);
	return r.ru_minflt;
}

/* A copied address space is shared copy-on-write: each page written faults again */
static void not_copied(void)
{
	char *m = mmap(NULL, BIG_PAGES * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { FAIL("mmap"); return; }
	madvise(m, BIG_PAGES * ps, MADV_NOHUGEPAGE);
	for (long i = 0; i < BIG_PAGES; i++) m[i * ps] = 1;
	pid_t c = vfork();
	if (!c) _exit(0);
	status_of(c);
	long before = minor_faults();
	for (long i = 0; i < BIG_PAGES; i++) m[i * ps] = 2;
	long n = minor_faults() - before;
	if (n > BIG_PAGES / 10) FAIL("%ld of %d pages faulted again after a vfork", n, BIG_PAGES);
	munmap(m, BIG_PAGES * ps);
}

static void on_usr1(int sig) { (void)sig; seen_phase = phase; }

/* A handler in the parent runs once the child is gone: it would run on the
 * stack the child is using */
static void signals_wait(void)
{
	struct sigaction sa = { .sa_handler = on_usr1 };
	sigaction(SIGUSR1, &sa, NULL);
	pid_t me = getpid();
	phase = 0;
	pid_t c = vfork();
	if (!c) {
		signal(SIGUSR1, SIG_IGN);
		kill(me, SIGUSR1);
		ms_sleep(CHILD_MS);
		phase = 1;
		_exit(0);
	}
	status_of(c);
	if (seen_phase != 1) FAIL("the parent's handler ran %s", seen_phase < 0 ? "never" : "while the child was on its stack");
	signal(SIGUSR1, SIG_DFL);
}

static void *counter(void *a)
{
	(void)a;
	while (!stop) { count = count + 1; ms_sleep(1); }
	return NULL;
}

static void threads_run(void)
{
	pthread_t t;
	if (pthread_create(&t, NULL, counter, NULL)) { FAIL("thread"); return; }
	static volatile int first, last;
	pid_t c = vfork();
	if (!c) { first = count; ms_sleep(CHILD_MS); last = count; _exit(0); }
	status_of(c);
	stop = 1;
	pthread_join(t, NULL);
	if (last <= first) FAIL("another thread's work did not show in the child (%d, then %d)", first, last);
}

/* A parent waiting in vfork dies of sig at once; its child finishes on its own */
static void parent_dies(int sig)
{
	int up[2], done[2];
	char b = 0;
	if (pipe(up) || pipe(done)) { FAIL("pipe"); return; }
	pid_t mid = fork();
	if (!mid) {
		pid_t c = vfork();
		if (!c) {
			signal(sig, SIG_IGN);
			(void)!write(up[1], "u", 1);
			ms_sleep(LONG_MS);
			(void)!write(done[1], "d", 1);
			_exit(0);
		}
		_exit(5);
	}
	(void)!read(up[0], &b, 1);
	ms_sleep(CHILD_MS / 2);
	long t0 = now_ms();
	kill(mid, sig);
	int st = status_of(mid);
	long took = now_ms() - t0;
	if (!WIFSIGNALED(st) || WTERMSIG(st) != sig) FAIL("signal %d to a parent in vfork: status %x", sig, st);
	if (took > LONG_MS / 2) FAIL("signal %d to a parent in vfork took %ld ms", sig, took);
	close(done[1]);
	b = 0;
	if (read(done[0], &b, 1) != 1 || b != 'd') FAIL("the child of a parent killed by %d did not finish", sig);
	close(up[0]); close(up[1]); close(done[0]);
}

static volatile int ns_pid;

static int ns_child(void *a)
{
	(void)a;
	ns_pid = getpid();
	_exit(sethostname("vfork-child", 11) ? 1 : 0);
}

static void namespaces(void)
{
	char before[65] = "", after[65] = "";
	size_t sz = 64 << 10;
	char *stack = malloc(sz);
	gethostname(before, 64);
	pid_t c = clone(ns_child, stack + sz, CLONE_VM | CLONE_VFORK | CLONE_NEWUTS | CLONE_NEWPID | SIGCHLD, NULL);
	if (c < 0) { printf("no namespaces here: %s\n", strerror(errno)); free(stack); return; }
	int st = status_of(c);
	gethostname(after, 64);
	if (ns_pid != 1) FAIL("a child in a pid namespace of its own: the parent sees pid %d, not 1", ns_pid);
	if (st) FAIL("the child could not set its own host name: %x", st);
	if (strcmp(before, after)) FAIL("the child's host name is the parent's too");
	free(stack);
}

/* The kernel looks for a segment's users in every process's memory. A vfork child
 * has none of its own, and after it the others are found as before */
static void others_found(void)
{
	int go[2], up[2], kids[2];
	char b = 0;
	int id = shmget(IPC_PRIVATE, ps, IPC_CREAT | 0600);
	if (id < 0) { printf("no System V memory here: %s\n", strerror(errno)); return; }
	if (pipe(go) || pipe(up)) { FAIL("pipe"); return; }
	for (int i = 0; i < 2; i++) {
		kids[i] = fork();
		if (kids[i]) continue;
		close(go[1]);
		b = shmat(id, NULL, 0) != (void *)-1;
		(void)!write(up[1], &b, 1);
		(void)!read(go[0], &b, 1);   /* until the parent closes it */
		_exit(0);
	}
	for (int i = 0; i < 2; i++)
		if (read(up[0], &b, 1) != 1 || !b) FAIL("shmat");
	pid_t c = vfork();
	if (!c) _exit(0);
	status_of(c);
	struct shmid_ds d = { 0 };
	if (shmctl(id, IPC_STAT, &d)) FAIL("IPC_STAT: %s", strerror(errno));
	else if (d.shm_nattch != 2) FAIL("a segment two others use has %lu users after a vfork", (unsigned long)d.shm_nattch);
	close(go[1]);
	for (int i = 0; i < 2; i++) status_of(kids[i]);
	shmctl(id, IPC_RMID, NULL);
	close(go[0]); close(up[0]); close(up[1]);
}

static int put(const char *dir, const char *file, const char *text)
{
	char path[128];
	snprintf(path, sizeof path, "%s/%s", dir, file);
	int fd = open(path, O_WRONLY);
	int bad = fd < 0 || write(fd, text, strlen(text)) < 0;
	if (fd >= 0) close(fd);
	return bad;
}

/* A child that goes to another cgroup before its exec, as service managers have
 * it do, leaves the memory it is on to the one who owns it */
static void stays_charged(void)
{
	char top[] = "/tmp/vforkcgXXXXXX", cg[64], text[32] = "";
	if (!mkdtemp(top)) { FAIL("mkdtemp: %s", strerror(errno)); return; }
	if (mount("none", top, "cgroup2", 0, NULL)) {
		printf("no cgroups here: %s\n", strerror(errno));
		rmdir(top);
		return;
	}
	put(top, "cgroup.subtree_control", "+memory");
	snprintf(cg, sizeof cg, "%s/vforktest", top);
	char *m = mmap(NULL, BIG_PAGES * ps, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED || mkdir(cg, 0755)) FAIL("a cgroup for the test: %s", strerror(errno));
	else {
		memset(m, 1, BIG_PAGES * ps);
		pid_t c = vfork();
		if (!c) _exit(put(cg, "cgroup.procs", "0"));
		if (status_of(c)) FAIL("the child could not change its cgroup");
		snprintf(cg, sizeof cg, "%s/vforktest/memory.current", top);
		int fd = open(cg, O_RDONLY);
		if (fd < 0 || read(fd, text, sizeof text - 1) <= 0) FAIL("memory.current: %s", strerror(errno));
		else if (atol(text) > BIG_PAGES * ps / 2) FAIL("a child's cgroup was charged for its parent's memory: %ld", atol(text));
		if (fd >= 0) close(fd);
		munmap(m, BIG_PAGES * ps);
		snprintf(cg, sizeof cg, "%s/vforktest", top);
		if (rmdir(cg)) FAIL("rmdir of the cgroup: %s", strerror(errno));
	}
	umount(top);
	rmdir(top);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "exit3")) return 3;
	ps = sysconf(_SC_PAGESIZE);
	setvbuf(stdout, NULL, _IOLBF, 0);
	shares();
	execs("/proc/self/exe");
	not_copied();
	signals_wait();
	threads_run();
	parent_dies(SIGKILL);
	parent_dies(SIGTERM);
	namespaces();
	others_found();
	stays_charged();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
