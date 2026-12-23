// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Who inherits the children of a process that ends (prctl(2) PR_SET_CHILD_SUBREAPER,
 * pid_namespaces(7)): its nearest ancestor marked so in its own pid namespace, else that
 * namespace's init. Children that have ended before it go the same way, and so does a
 * container's init, whose own namespace is another; both went to the machine's init, and
 * the supervisor never heard of them. And who ends with a namespace: all that is numbered
 * in it, and nobody can join it any more. Run as root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *what;
#define IS(expr, want) do { long got = (expr), exp = (want); if (got != exp) { printf("FAIL %s: line %d, %s is %ld, not %ld (errno %d)\n", what, __LINE__, #expr, got, exp, errno); fflush(stdout); _exit(1); } } while (0)

static int say[2], go[2];   /* pids from the lower ones, the word to go on to them */

static void tell(pid_t p) { if (write(say[1], &p, sizeof p) != sizeof p) _exit(9); }
static pid_t told(void) { pid_t p = -1; IS(read(say[0], &p, sizeof p), sizeof p); return p; }
static void await(void) { char c; if (read(go[0], &c, 1) != 1) _exit(9); }
static void release(void) { IS(write(go[1], "x", 1), 1); }

/* F: its child ends with 7, it sees that, leaves it be and ends with 8 */
static void leave_dead(void)
{
	siginfo_t si;
	pid_t c = fork();
	if (!c) _exit(7);
	if (c < 0 || waitid(P_PID, (id_t)c, &si, WEXITED | WNOWAIT)) _exit(9);
	_exit(8);
}

/* the next two to end are one with 7 and one with 8, in either order, and no more are there */
static void both(void)
{
	int a = 0, b = 0;
	IS(wait(&a) > 0, 1);
	IS(wait(&b) > 0, 1);
	IS(WEXITSTATUS(a) + WEXITSTATUS(b), 15);
	IS(wait(&a), -1);
	IS(errno, ECHILD);
}

static void ended_before(void)
{
	if (!fork()) leave_dead();
	both();
}

/* the new parent sleeps in wait, and is not the one the dying process reports to */
static void asleep(void)
{
	int st = 0;
	pid_t m = fork();
	if (!m) {
		usleep(200000);
		if (!fork()) leave_dead();
		wait(NULL);
		await();
		_exit(6);
	}
	IS(wait(&st) != m, 1);
	IS(WEXITSTATUS(st), 7);
	release();
	IS(wait(&st), m);
	IS(WEXITSTATUS(st), 6);
}

/* one that ignores SIGCHLD has no ended children, inherited ones neither */
static void ignored(void)
{
	pid_t c, m;
	signal(SIGCHLD, SIG_IGN);
	if (!(m = fork())) {
		signal(SIGCHLD, SIG_DFL);
		if (!fork()) {
			siginfo_t si;
			if (!(c = fork())) _exit(7);
			tell(c);
			waitid(P_PID, (id_t)c, &si, WEXITED | WNOWAIT);
			_exit(8);
		}
		wait(NULL);
		tell(0);
		await();
		_exit(6);
	}
	c = told();
	IS(told(), 0);
	for (int i = 0; i < 100 && !kill(c, 0); i++) usleep(10000);
	IS(kill(c, 0), -1);
	IS(errno, ESRCH);
	IS(waitpid(-1, NULL, WNOHANG), 0);
	release();
	IS(waitpid(m, NULL, 0), -1);
	IS(errno, ECHILD);
}

/* its first thread has ended: the process is there all the same */
static void *second_thread(void *f)
{
	usleep(100000);
	((void (*)(void))f)();
	_exit(0);
}
static void first_ended(void)
{
	pthread_t t;
	IS(pthread_create(&t, NULL, second_thread, (void *)ended_before), 0);
	pthread_exit(NULL);
}

/* a process ends with its last thread: its parent hears of the process then, not of
 * that thread, and has no such child when it ignores SIGCHLD */
static void *last_thread(void *a) { usleep(50000); _exit(7); return a; }
static pid_t outlives_its_first(void)
{
	pthread_t t;
	pid_t p = fork();
	if (!p) { if (pthread_create(&t, NULL, last_thread, NULL)) _exit(9); pthread_exit(NULL); }
	return p;
}
static void first_ended_of_child(void)
{
	struct timespec limit = { 2, 0 };
	siginfo_t si;
	sigset_t chld;
	int st = 0;
	sigemptyset(&chld);
	sigaddset(&chld, SIGCHLD);
	IS(sigprocmask(SIG_BLOCK, &chld, NULL), 0);
	pid_t p = outlives_its_first();
	IS(sigtimedwait(&chld, &si, &limit), SIGCHLD);
	IS(si.si_pid, p);
	IS(si.si_code, CLD_EXITED);
	IS(waitpid(p, &st, 0), p);
	IS(WEXITSTATUS(st), 7);
	signal(SIGCHLD, SIG_IGN);
	p = outlives_its_first();
	IS(waitpid(p, NULL, 0), -1);
	IS(errno, ECHILD);
	IS(kill(p, 0), -1);
}

/* the init of a new namespace, which runs f and ends with 5 */
static pid_t container(void (*f)(void))
{
	int st;
	pid_t p = fork();
	if (!p) {
		if (unshare(CLONE_NEWPID)) _exit(9);
		if (!(p = fork())) { if (getpid() != 1) _exit(9); f(); _exit(5); }
		tell(p);
		_exit(p < 0 ? 9 : 0);
	}
	IS(waitpid(p, &st, 0), p);
	IS(st, 0);
	return told();
}

static void its_init(void)
{
	int st = 0;
	pid_t i = container(await);
	release();
	IS(wait(&st), i);
	IS(WEXITSTATUS(st), 5);
}

static void inside(void)
{
	int st = 0;
	pid_t i = container(ended_before);
	IS(wait(&st), i);
	IS(WEXITSTATUS(st), 5);
}

static void inside_first_ended(void)
{
	int st = 0;
	pid_t i = container(first_ended);
	IS(wait(&st), i);
	IS(st, 0);
}

/* put into the container by one outside: outside is where its parent was */
static void joined(void)
{
	char ns[64];
	int st = 0;
	pid_t i = container((void (*)(void))pause), f = fork(), c;
	if (!f) {
		snprintf(ns, sizeof ns, "/proc/%d/ns/pid", (int)i);
		int fd = open(ns, O_RDONLY);
		if (fd < 0 || setns(fd, CLONE_NEWPID) || (c = fork()) < 0) _exit(9);
		if (!c) { await(); _exit(4); }
		tell(c);
		_exit(0);
	}
	IS(waitpid(f, &st, 0), f);
	IS(st, 0);
	c = told();
	release();
	IS(waitpid(c, &st, 0), c);
	IS(WEXITSTATUS(st), 4);
	IS(kill(i, SIGKILL), 0);
	IS(waitpid(i, &st, 0), i);
}

/* a container in a container ends with the outer one */
static int held[2], up[2];
static void inner(void) { close(held[0]); pause(); }
static void outer(void)
{
	IS(pipe(say), 0);   /* the one inside tells this one */
	container(inner);
	close(held[1]);
	if (write(up[1], "x", 1) != 1) _exit(9);
	pause();
}
static void nested(void)
{
	int st = 0;
	char c;
	IS(pipe(held) || pipe(up), 0);
	pid_t i = container(outer);
	IS(read(up[0], &c, 1), 1);
	close(held[1]);
	struct pollfd p = { held[0], POLLIN, 0 };
	IS(poll(&p, 1, 0), 0);
	IS(kill(i, SIGKILL), 0);
	IS(poll(&p, 1, 3000), 1);
	IS(waitpid(i, &st, 0), i);
}

static void no_init(void)
{
	pid_t p;
	IS(unshare(CLONE_NEWPID), 0);
	if (!(p = fork())) _exit(getpid() != 1);
	int st = -1;
	IS(waitpid(p, &st, 0), p);
	IS(st, 0);
	if (!(p = fork())) _exit(0);
	IS(p, -1);
	IS(errno, ENOMEM);
}

static const struct { const char *name; void (*f)(void); } cases[] = {
	{ "ended before its parent", ended_before }, { "its new parent asleep", asleep },
	{ "its new parent ignores SIGCHLD", ignored }, { "its new parent's first thread ended", first_ended },
	{ "a child's first thread ended", first_ended_of_child }, { "a container's init", its_init }, { "in a container", inside },
	{ "in a container, init's first thread ended", inside_first_ended }, { "joined a container", joined },
	{ "a container in a container", nested }, { "a container whose init is gone", no_init },
};

int main(void)
{
	int fails = 0;
	for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
		int st = 0;
		what = cases[i].name;
		fflush(stdout);
		pid_t p = fork();
		if (!p) {
			setpgid(0, 0);
			alarm(5);
			IS(prctl(PR_SET_CHILD_SUBREAPER, 1), 0);
			IS(pipe(say) || pipe(go), 0);
			cases[i].f();
			_exit(0);
		}
		/* what a case that failed leaves would hold our output open for ever */
		siginfo_t si;
		waitid(P_PID, (id_t)p, &si, WEXITED | WNOWAIT);
		kill(-p, SIGKILL);
		waitpid(p, &st, 0);
		if (WIFSIGNALED(st)) printf("FAIL %s: %s\n", what, WTERMSIG(st) == SIGALRM ? "nothing heard for 5 s" : strsignal(WTERMSIG(st)));
		fails += st != 0;
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
