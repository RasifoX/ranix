/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A task that returns to user mode has taken every signal it could take: the
 * program does not run on between two (Linux).
 *   stopped   a signal that came during a stop is taken as the stop ends, by
 *             SIGCONT or by SIGKILL, before the program goes on; a kill comes
 *             before one of a lower number that waited longer;
 *   traced    the same for a tracee killed in its stop, and of two signals with
 *             handlers the tracer sees both before either handler runs;
 *   ignored   one whose default is to be ignored does not hold back the next,
 *   dropped   nor does one the tracer drops;
 *   handlers  the later number's runs first: its frame is on top of the other's.
 *             So do three of one real-time signal with SA_NODEFER, the last
 *             first; without it each waits for the one before. On an alternate
 *             stack the second frame goes below the first. sigsuspend() returns
 *             when all it unblocked have been handled;
 *   restart   a call two signals interrupted goes by the first one taken: made
 *             again if that has SA_RESTART, whatever the other has;
 *   fault     the handler of a fault finds the instruction that faulted in its
 *             context, though a signal of a lower number came with it;
 *   step      a tracer that steps over a signal it drops stops at the next
 *             instruction, over one it gives, at the handler's first;
 *   waits     pause, sigsuspend, ppoll, pselect, epoll_pwait and nanosleep end once,
 *             after the handler, whether or not a tracer looks at every call; a
 *             signal that runs none does not end them;
 *   ignored   one that does nothing is not even pending, but a blocked one is kept,
 *             for sigwait() too, and the parent hears of a continue;
 *   timer     a timer whose signal was ignored fires again once it has a handler,
 *             and one of 1 ns is not posted without end meanwhile;
 *   flood     others that send without end do not keep the program from running.
 * What the program did meanwhile is told in shared memory, without a call. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/select.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#define TRIES 50
#define FAULTS 10000
#define RT (SIGRTMIN + 3)
#define ALT 65536

static volatile struct { int ran, n, sig[8], val[8]; unsigned long sp[8], turns; } *sh;   /* shared */

static void note(int sig, siginfo_t *si, void *uc)
{
	int i = sh->n++, here;
	(void)uc;
	if (i > 7) return;
	sh->sig[i] = sig;
	sh->val[i] = si->si_value.sival_int;
	sh->sp[i] = (unsigned long)&here;
}

static void on(int sig, int flags)
{
	struct sigaction a;
	memset(&a, 0, sizeof a);
	a.sa_sigaction = note;
	a.sa_flags = SA_SIGINFO | flags;
	sigaction(sig, &a, NULL);
}

static void mask(int how, int a, int b)
{
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, a);
	sigaddset(&s, b);
	sigprocmask(how, &s, NULL);
}

static void clear(void) { sh->ran = sh->n = 0; }

static int wrong(const char *what, int st)
{
	printf("     %s: status %x, the program %s, %d handlers:", what, st, sh->ran ? "ran on" : "did not run on", sh->n);
	for (int i = 0; i < sh->n && i < 8; i++) printf(" %d(%d)", sh->sig[i], sh->val[i]);
	puts("");
	return 1;
}

static int died_of(int st, int sig) { return !sh->ran && WIFSIGNALED(st) && WTERMSIG(st) == sig; }

/* a child stopped by itself, then `first` if any and `end` sent and the stop
 * over: `end` is what it dies of */
static int stopped(int traced, int first, int end, int cont)
{
	for (int i = 0; i < TRIES; i++) {
		clear();
		pid_t p = fork();
		if (p == 0) {
			if (traced) ptrace(PTRACE_TRACEME, 0, 0, 0);
			kill(getpid(), SIGSTOP);
			sh->ran = 1;
			_exit(0);
		}
		int st;
		waitpid(p, &st, WUNTRACED);
		if (!WIFSTOPPED(st)) return wrong("no stop", st);
		if (first) kill(p, first);
		kill(p, end);
		if (cont) kill(p, SIGCONT);
		waitpid(p, &st, 0);
		if (!died_of(st, end)) return wrong("after the stop", st);
	}
	return 0;
}

/* `first` and `end` pending together, unblocked by one call; the tracer, if
 * there is one, drops the first */
static int both(int first, int end, int traced)
{
	for (int i = 0; i < TRIES; i++) {
		clear();
		pid_t p = fork();
		if (p == 0) {
			mask(SIG_BLOCK, first, end);
			if (traced) ptrace(PTRACE_TRACEME, 0, 0, 0);
			raise(first);
			raise(end);
			mask(SIG_UNBLOCK, first, end);
			sh->ran = 1;
			_exit(0);
		}
		int st;
		for (waitpid(p, &st, 0); WIFSTOPPED(st); waitpid(p, &st, 0))
			ptrace(PTRACE_CONT, p, 0, (void *)(long)(WSTOPSIG(st) == first ? 0 : WSTOPSIG(st)));
		if (!died_of(st, end)) return wrong("both", st);
	}
	return 0;
}

static int order(const char *what, int n, int s0, int v0, int s1, int v1)
{
	if (sh->n == n && sh->sig[0] == s0 && sh->sig[1] == s1 && sh->val[0] == v0 && sh->val[1] == v1) return 0;
	return wrong(what, 0);
}

static int handlers(void)
{
	clear();
	on(SIGUSR1, 0);
	on(SIGUSR2, 0);
	mask(SIG_BLOCK, SIGUSR1, SIGUSR2);
	raise(SIGUSR1);
	raise(SIGUSR2);
	mask(SIG_UNBLOCK, SIGUSR1, SIGUSR2);
	return order("handlers", 2, SIGUSR2, 0, SIGUSR1, 0);
}

static int realtime(int flags)
{
	clear();
	on(RT, flags);
	mask(SIG_BLOCK, RT, RT);
	for (int i = 1; i <= 3; i++) sigqueue(getpid(), RT, (union sigval){ .sival_int = i });
	mask(SIG_UNBLOCK, RT, RT);
	return order("real-time", 3, RT, flags ? 3 : 1, RT, 2);
}

static int altstack(void)
{
	char *m = malloc(ALT);
	stack_t ss = { .ss_sp = m, .ss_size = ALT }, off = { .ss_flags = SS_DISABLE };
	clear();
	sigaltstack(&ss, NULL);
	on(SIGUSR1, SA_ONSTACK);
	on(SIGUSR2, SA_ONSTACK);
	mask(SIG_BLOCK, SIGUSR1, SIGUSR2);
	raise(SIGUSR1);
	raise(SIGUSR2);
	mask(SIG_UNBLOCK, SIGUSR1, SIGUSR2);
	unsigned long lo = (unsigned long)m, two = sh->sp[0], one = sh->sp[1];
	int bad = order("alternate stack", 2, SIGUSR2, 0, SIGUSR1, 0);
	if (!bad && !(two > lo && two < one && one < lo + ALT)) {
		printf("     frames at %lx and %lx of %lx-%lx\n", one, two, lo, lo + ALT);
		bad = 1;
	}
	sigaltstack(&off, NULL);
	free(m);
	return bad;
}

static int suspended(void)
{
	sigset_t none;
	clear();
	on(SIGUSR1, 0);
	on(SIGUSR2, 0);
	mask(SIG_BLOCK, SIGUSR1, SIGUSR2);
	raise(SIGUSR1);
	raise(SIGUSR2);
	sigemptyset(&none);
	sigsuspend(&none);
	int bad = order("sigsuspend", 2, SIGUSR2, 0, SIGUSR1, 0);
	mask(SIG_UNBLOCK, SIGUSR1, SIGUSR2);
	return bad;
}

/* the tracer sees both signals before a handler runs */
static int each_told(void)
{
	clear();
	pid_t p = fork();
	if (p == 0) {
		on(SIGUSR1, 0);
		on(SIGUSR2, 0);
		mask(SIG_BLOCK, SIGUSR1, SIGUSR2);
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGUSR1);
		raise(SIGUSR2);
		mask(SIG_UNBLOCK, SIGUSR1, SIGUSR2);
		sh->ran = 1;
		_exit(0);
	}
	int st, told[4] = { 0 }, n = 0, early = 0;
	for (waitpid(p, &st, 0); WIFSTOPPED(st); waitpid(p, &st, 0)) {
		if (n < 4) told[n] = WSTOPSIG(st);
		if (++n <= 2 && (sh->n || sh->ran)) early = 1;
		ptrace(PTRACE_CONT, p, 0, (void *)(long)WSTOPSIG(st));
	}
	if (n == 2 && told[0] == SIGUSR1 && told[1] == SIGUSR2 && !early && st == 0)
		return order("traced", 2, SIGUSR2, 0, SIGUSR1, 0);
	printf("     %d stops: %d %d%s\n", n, told[0], told[1], early ? ", a handler ran between" : "");
	return wrong("traced", st);
}

/* a read that SIGUSR1 and SIGUSR2 interrupt together: it is stopped, both are
 * sent, it goes on. Then there is something to read. */
static int restart(int flags1, int flags2)
{
	int d[2];
	if (pipe(d)) return 1;
	clear();
	pid_t p = fork();
	if (p == 0) {
		char c;
		on(SIGUSR1, flags1);
		on(SIGUSR2, flags2);
		sh->ran = 1;
		ssize_t r = read(d[0], &c, 1);
		_exit(r == 1 ? 1 : r < 0 && errno == EINTR ? 2 : 3);
	}
	while (!sh->ran) usleep(1000);
	usleep(50000);
	int st;
	kill(p, SIGSTOP);
	waitpid(p, &st, WUNTRACED);
	kill(p, SIGUSR1);
	kill(p, SIGUSR2);
	kill(p, SIGCONT);
	for (int i = 0; i < 1000 && sh->n < 2; i++) usleep(1000);
	usleep(20000);
	(void)!write(d[1], "x", 1);
	waitpid(p, &st, 0);
	close(d[0]);
	close(d[1]);
	int want = flags1 & SA_RESTART ? 1 : 2;
	if (!WIFEXITED(st) || WEXITSTATUS(st) != want) return wrong(want == 1 ? "it was not made again" : "it did not end with EINTR", st);
	return order("restart", 2, SIGUSR2, 0, SIGUSR1, 0);
}

static const char *const calls[] = { "pause", "nanosleep", "sigsuspend", "ppoll", "pselect", "epoll_pwait" };
enum { NOMASK = 2, EPOLL = 5, CALLS = 6, ROUNDS = 100 };

static int wait_in(int call)
{
	struct timespec t = { 20, 0 };
	struct epoll_event e;
	sigset_t none;
	sigemptyset(&none);
	switch (call) {
	case 0: return pause();
	case 1: return nanosleep(&t, NULL);
	case 2: return sigsuspend(&none);
	case 3: return ppoll(NULL, 0, &t, &none);
	case 4: return pselect(0, NULL, NULL, NULL, &t, &none);
	default: return epoll_pwait(epoll_create1(0), &e, 1, 20000, &none);
	}
}

/* each wait ended by SIGUSR1's handler, which only the wait's own mask lets in
 * where it has one. SIGURG comes before it and runs none; epoll_pwait goes
 * without, for a tracee's is over then (EINTR, Linux too). */
static int waits(int traced)
{
	int bad = 0;
	for (int c = 0; c < CALLS; c++) {
		int st, stops = 0;
		clear();
		pid_t p = fork();
		if (p == 0) {
			on(SIGUSR1, 0);
			if (c >= NOMASK) mask(SIG_BLOCK, SIGUSR1, SIGUSR1);
			if (traced) ptrace(PTRACE_TRACEME, 0, 0, 0);
			if (traced) raise(SIGSTOP);
			sh->ran = 1;
			int r = wait_in(c);
			_exit(r == -1 && errno == EINTR ? 7 : 8);
		}
		pid_t s = fork();                 /* the sender: the tracer has its hands full */
		if (s == 0) {
			while (!sh->ran) usleep(1000);
			usleep(30000);
			if (c != EPOLL) kill(p, SIGURG);
			usleep(30000);
			kill(p, SIGUSR1);
			_exit(0);
		}
		waitpid(p, &st, 0);
		for (; WIFSTOPPED(st) && stops < ROUNDS; stops++) {
			int sig = WSTOPSIG(st);
			ptrace(PTRACE_SYSCALL, p, 0, (void *)(long)(sig == SIGTRAP || sig == SIGSTOP ? 0 : sig));
			waitpid(p, &st, 0);
		}
		if (WIFSTOPPED(st)) {
			kill(p, SIGKILL);
			waitpid(p, NULL, 0);
		}
		waitpid(s, NULL, 0);
		if (WIFEXITED(st) && WEXITSTATUS(st) == 7 && sh->n == 1) continue;
		printf("     %s:%s status %x after %d stops, %d handlers\n", calls[c], WIFSTOPPED(st) ? " it goes round," : "", st, stops, sh->n);
		bad = 1;
	}
	return bad;
}

static int is_pending(int sig)
{
	sigset_t s;
	sigpending(&s);
	return sigismember(&s, sig) == 1;
}

/* SIGURG and SIGUSR1 set to SIG_IGN: let in they leave nothing, blocked they are
 * pending and sigtimedwait() takes them */
static int nothing_to_do(void)
{
	struct timespec t = { 5, 0 };
	sigset_t set;
	int st, bad = 0;
	sigemptyset(&set);
	sigaddset(&set, SIGURG);
	sigaddset(&set, SIGUSR1);
	signal(SIGURG, SIG_DFL);
	signal(SIGUSR1, SIG_IGN);
	raise(SIGURG);
	raise(SIGUSR1);
	bad |= is_pending(SIGURG) || is_pending(SIGUSR1);
	mask(SIG_BLOCK, SIGURG, SIGUSR1);
	raise(SIGURG);
	raise(SIGUSR1);
	if (!is_pending(SIGURG) || !is_pending(SIGUSR1)) bad |= 2;
	int a = sigtimedwait(&set, NULL, &t), b = sigtimedwait(&set, NULL, &t);
	if (a + b != SIGURG + SIGUSR1 || a == b) bad |= 4;
	pid_t me = getpid(), p = fork();          /* one that comes while it waits */
	if (p == 0) {
		usleep(50000);
		_exit(kill(me, SIGURG));
	}
	if (sigtimedwait(&set, NULL, &t) != SIGURG) bad |= 8;
	waitpid(p, &st, 0);
	mask(SIG_UNBLOCK, SIGURG, SIGUSR1);
	signal(SIGUSR1, SIG_DFL);
	if (bad) printf("     wrong: %x\n", bad);
	return bad;
}

/* a continue the child ignores (SIGCONT's default) is told to a parent asleep in
 * waitpid(WCONTINUED), and leaves the child running */
static int continued(void)
{
	int st = 0;
	pid_t p = fork();
	if (p == 0) for (;;) pause();
	kill(p, SIGSTOP);
	pid_t a = waitpid(p, &st, WUNTRACED), s = fork();
	if (s == 0) {
		usleep(50000);
		_exit(kill(p, SIGCONT));
	}
	int stop = a == p && WIFSTOPPED(st);
	alarm(5);
	a = waitpid(p, &st, WCONTINUED);
	alarm(0);
	int cont = a == p && WIFCONTINUED(st);
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
	waitpid(s, NULL, 0);
	if (!stop || !cont) printf("     stop %d, continue %d\n", stop, cont);
	return !stop || !cont;
}

/* a periodic timer that fires for a while with its signal ignored */
static int timer(void)
{
	struct sigevent ev;
	struct itimerspec its = { { 0, 5000000 }, { 0, 5000000 } };
	timer_t id;
	memset(&ev, 0, sizeof ev);
	ev.sigev_notify = SIGEV_SIGNAL;
	ev.sigev_signo = SIGUSR2;
	signal(SIGUSR2, SIG_IGN);
	if (timer_create(CLOCK_MONOTONIC, &ev, &id)) return 1;
	timer_settime(id, 0, &its, NULL);
	usleep(50000);
	clear();
	on(SIGUSR2, 0);
	for (int i = 0; i < 1000 && sh->n < 3; i++) usleep(1000);
	timer_delete(id);
	if (sh->n < 3) printf("     %d signals after it got a handler\n", sh->n);
	return sh->n < 3;
}

/* A timer of 1 ns that nobody hears is not posted again and again: when it is
 * heard at last, by a thread that waits for it, a while has gone by since */
static int unheard(void)
{
	struct sigevent ev;
	struct itimerspec its = { { 0, 1 }, { 0, 1 } };
	struct timespec sec = { 1, 0 };
	siginfo_t si;
	sigset_t one;
	timer_t id;
	memset(&ev, 0, sizeof ev);
	memset(&si, 0, sizeof si);
	ev.sigev_notify = SIGEV_SIGNAL;
	ev.sigev_signo = SIGUSR2;
	signal(SIGUSR2, SIG_IGN);
	if (timer_create(CLOCK_MONOTONIC, &ev, &id)) return 1;
	timer_settime(id, 0, &its, NULL);
	usleep(50000);
	sigemptyset(&one);
	sigaddset(&one, SIGUSR2);
	sigprocmask(SIG_BLOCK, &one, NULL);
	on(SIGUSR2, 0);
	int sig = sigtimedwait(&one, &si, &sec);
	timer_delete(id);
	signal(SIGUSR2, SIG_IGN);
	sigprocmask(SIG_UNBLOCK, &one, NULL);
	if (sig == SIGUSR2 && si.si_overrun >= 500000) return 0;
	printf("     signal %d, %d went by before it\n", sig, si.si_overrun);
	return 1;
}

static void pin(int cpu)
{
	cpu_set_t c;
	CPU_ZERO(&c);
	CPU_SET(cpu, &c);
	sched_setaffinity(0, sizeof c, &c);
}

/* one task that counts, and on the other CPUs up to three that send it SIGCONT */
static int flood(void)
{
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), n = 0;
	pid_t p[4];
	if (cpus < 2) return 0;               /* a sender does not run while it does */
	sh->turns = 0;
	if ((p[n++] = fork()) == 0) {
		pin(cpus - 1);
		for (;;) sh->turns++;
	}
	for (; n < 4 && n < cpus; n++)
		if ((p[n] = fork()) == 0) {
			pin(n - 1);
			for (;;) kill(p[0], SIGCONT);
		}
	usleep(100000);
	unsigned long was = sh->turns;
	usleep(300000);
	unsigned long now = sh->turns;
	while (n--) {
		kill(p[n], SIGKILL);
		waitpid(p[n], NULL, 0);
	}
	if (now - was < 100000) printf("     %lu turns in 300 ms\n", now - was);
	return now - was < 100000;
}

#ifdef __x86_64__
extern const char after_kill[], fault_at[];

static int step(int give)
{
	struct user_regs_struct r = { 0 };
	int st, at;
	clear();
	pid_t p = fork();
	if (p == 0) {
		long nr = SYS_kill, me = getpid();
		on(SIGUSR1, 0);
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		__asm__ volatile("syscall\n.globl after_kill\nafter_kill: nop; nop" : "+a"(nr) : "D"(me), "S"((long)SIGUSR1) : "rcx", "r11", "memory");
		_exit(0);
	}
	waitpid(p, &st, 0);
	ptrace(PTRACE_SINGLESTEP, p, 0, (void *)(long)(give ? SIGUSR1 : 0));
	waitpid(p, &st, 0);
	at = st;
	if (WIFSTOPPED(st)) {
		ptrace(PTRACE_GETREGS, p, 0, &r);
		ptrace(PTRACE_CONT, p, 0, 0);
		waitpid(p, &st, 0);
	}
	if (WIFSTOPPED(at) && WSTOPSIG(at) == SIGTRAP && r.rip == (unsigned long)(give ? (const char *)note : after_kill + 1) && st == 0 && sh->n == give) return 0;
	printf("     the step's end %x at %llx (the handler is at %lx, the call ended at %lx)\n", at, (unsigned long long)r.rip, (unsigned long)note, (unsigned long)after_kill);
	return wrong("step", st);
}

static volatile int faults, astray;
static void *page;

static void on_fault(int sig, siginfo_t *si, void *uc)
{
	greg_t *g = ((ucontext_t *)uc)->uc_mcontext.gregs;
	(void)sig;
	(void)si;
	faults++;
	if (g[REG_RIP] != (greg_t)fault_at) astray++;
	mprotect(page, 4096, PROT_READ | PROT_WRITE);
}

/* one task faults over and over, another sends it SIGUSR1 every few us: without
 * the pause its handler is most of what runs */
static int fault(void)
{
	page = mmap(NULL, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct sigaction a;
	memset(&a, 0, sizeof a);
	a.sa_sigaction = on_fault;
	a.sa_flags = SA_SIGINFO;
	sigaction(SIGSEGV, &a, NULL);
	on(SIGUSR1, 0);
	pid_t me = getpid(), p = fork();
	if (p == 0) for (;;) {
		kill(me, SIGUSR1);
		for (volatile int j = 0; j < 1000; j++) ;
	}
	for (int i = 0; i < FAULTS; i++) {
		__asm__ volatile(".globl fault_at\nfault_at: movb $1, (%0)" : : "r"(page) : "memory");
		mprotect(page, 4096, PROT_NONE);
	}
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
	signal(SIGSEGV, SIG_DFL);
	if (astray || faults != FAULTS) printf("     %d faults, %d with another instruction in the context\n", faults, astray);
	return astray || faults != FAULTS;
}
#else                                      /* no steps, no ucontext to look at */
static int step(int give) { (void)give; return 0; }
static int fault(void) { return 0; }
#endif

static int say(const char *what, int bad) { printf("%s %s\n", bad ? "FAIL" : "ok  ", what); return bad; }

int main(void)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	int fails = say("stopped, then SIGTERM and SIGCONT", stopped(0, 0, SIGTERM, 1));
	fails += say("stopped, then SIGKILL", stopped(0, 0, SIGKILL, 0));
	fails += say("stopped, a SIGBUS waiting, then SIGKILL", stopped(0, SIGBUS, SIGKILL, 0));
	fails += say("traced and stopped, then SIGKILL", stopped(1, 0, SIGKILL, 0));
	fails += say("ignored: SIGURG, then SIGPROF", both(SIGURG, SIGPROF, 0));
	fails += say("dropped by the tracer: SIGUSR1, then SIGUSR2", both(SIGUSR1, SIGUSR2, 1));
	fails += say("handlers: SIGUSR2's, then SIGUSR1's", handlers());
	fails += say("three of one real-time signal", realtime(0));
	fails += say("three with SA_NODEFER", realtime(SA_NODEFER));
	fails += say("handlers on an alternate stack", altstack());
	fails += say("sigsuspend: both handlers", suspended());
	fails += say("traced: both told, then the handlers", each_told());
	fails += say("restart: SA_RESTART, then without", restart(SA_RESTART, 0));
	fails += say("restart: without, then SA_RESTART", restart(0, SA_RESTART));
	fails += say("waits end once, after the handler", waits(0));
	fails += say("waits, a tracer at every call", waits(1));
	fails += say("ignored: nothing pending, blocked ones kept", nothing_to_do());
	fails += say("a continue is told to the parent", continued());
	fails += say("a timer whose signal was ignored", timer());
	fails += say("a timer of 1 ns, ignored", unheard());
	fails += say("fault: its instruction in the context", fault());
	fails += say("step over a signal dropped", step(0));
	fails += say("step into its handler", step(1));
	fails += say("flood of SIGCONT", flood());
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
