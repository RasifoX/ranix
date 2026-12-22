/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A signal whose handler's stack cannot take the frame, as on Linux: the task
 * gets a SIGSEGV in its place, and dies only when that one cannot be handled.
 *   - SIGHUP on a read-only alternate stack, SIGSEGV handled on the main one:
 *     the SIGSEGV handler runs once, the SIGHUP one never, the signal mask is
 *     what it was, and the program goes on;
 *   - the SIGSEGV handler on the same stack: the task dies of SIGSEGV;
 *   - no SIGSEGV handler: the same;
 *   - SIGSEGV itself raised with only the read-only stack: the same.
 * Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define SZ 65536

static volatile sig_atomic_t hups, segvs, code;
static void on_hup(int s) { (void)s; hups++; }
static void on_segv(int s, siginfo_t *si, void *u) { (void)s; (void)u; segvs++; code = si->si_code; }

static void handle(int sig, int flags)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sigemptyset(&sa.sa_mask);
	sigaddset(&sa.sa_mask, SIGUSR2);
	sa.sa_flags = flags;
	if (sig == SIGHUP) sa.sa_handler = on_hup;
	else { sa.sa_sigaction = on_segv; sa.sa_flags |= SA_SIGINFO; }
	sigaction(sig, &sa, NULL);
}

static void readonly_altstack(void)
{
	stack_t st = { .ss_size = SZ };
	st.ss_sp = mmap(NULL, SZ, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (st.ss_sp == MAP_FAILED || sigaltstack(&st, NULL)) _exit(90);
}

static int survives(void)
{
	readonly_altstack();
	handle(SIGHUP, SA_ONSTACK);
	handle(SIGSEGV, 0);
	raise(SIGHUP);
	sigset_t now;
	sigprocmask(SIG_BLOCK, NULL, &now);
	if (hups || segvs != 1) { printf("FAIL: SIGHUP ran %d times, SIGSEGV %d, want 0 and 1\n", hups, segvs); return 1; }
	if (code != SI_KERNEL) { printf("FAIL: si_code %d, want SI_KERNEL\n", code); return 1; }
	if (sigismember(&now, SIGHUP) || sigismember(&now, SIGUSR2) || sigismember(&now, SIGSEGV)) {
		printf("FAIL: the mask kept a handler's signals\n");
		return 1;
	}
	return 0;
}

static int same_stack(void) { readonly_altstack(); handle(SIGHUP, SA_ONSTACK); handle(SIGSEGV, SA_ONSTACK); raise(SIGHUP); return 91; }
static int no_handler(void) { readonly_altstack(); handle(SIGHUP, SA_ONSTACK); raise(SIGHUP); return 92; }
static int segv_itself(void) { readonly_altstack(); handle(SIGSEGV, SA_ONSTACK); raise(SIGSEGV); return 93; }

static int run(const char *what, int (*fn)(void), int want_sig)
{
	fflush(stdout);
	pid_t p = fork();
	if (p == 0) {
		struct rlimit none = { 0, 0 };
		setrlimit(RLIMIT_CORE, &none);
		alarm(10);
		int r = fn();
		fflush(stdout);
		_exit(r);
	}
	int st = 0;
	if (p < 0 || waitpid(p, &st, 0) != p) { printf("FAIL: %s: fork\n", what); return 1; }
	int ok = want_sig ? WIFSIGNALED(st) && WTERMSIG(st) == want_sig : WIFEXITED(st) && !WEXITSTATUS(st);
	if (!ok) printf("FAIL: %s: wait status %#x\n", what, st);
	return !ok;
}

int main(void)
{
	int bad = run("a handled SIGSEGV", survives, 0);
	bad += run("SIGSEGV on the same stack", same_stack, SIGSEGV);
	bad += run("no SIGSEGV handler", no_handler, SIGSEGV);
	bad += run("SIGSEGV itself", segv_itself, SIGSEGV);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
