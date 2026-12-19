/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What strace reads at a syscall stop. On Linux every syscall, rt_sigreturn
 * included, gives a tracer an entry stop and then an exit stop, in pairs; at the
 * entry stop rax holds -ENOSYS and orig_rax the number, at the exit stop rax
 * holds the value the program then gets (after rt_sigreturn, orig_rax is -1). A signal arriving as the call returns
 * is reported after the exit stop, as a signal stop of its own. strace counts
 * the stops to tell entry from exit, so a missing exit stop shifts every later
 * call (dash under strace showed wait4 returning 61, its own number).
 * Here a traced child runs wait4, nanosleep and read under a SIGALRM and
 * SIGCHLD storm and sends its results back; the tracer compares them with the
 * rax it read at each exit stop. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define ROUNDS 60
#define MAXREC (ROUNDS * 8 + 64)

static long rec[MAXREC];
static int nrec;
static int selfpipe[2];

static void on_sig(int s) { (void)s; }

/* syscall() returns -1 with errno set; the register held -errno */
static long note(long r)
{
	if (r == -1) r = -errno;
	if (nrec < MAXREC) rec[nrec++] = r;
	return r;
}

static void child(int out)
{
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_sig;           /* no SA_RESTART: interrupted calls end with EINTR */
	sigaction(SIGALRM, &sa, NULL);
	sigaction(SIGCHLD, &sa, NULL);
	if (pipe(selfpipe)) _exit(3);
	struct itimerval it = { { 0, 700 }, { 0, 700 } };
	setitimer(ITIMER_REAL, &it, NULL);
	for (int i = 0; i < ROUNDS; i++) {
		pid_t g = fork();
		if (g == 0) _exit(i & 0x7f);
		int st;
		note(syscall(SYS_wait4, -1, &st, 0, NULL));
		struct timespec ts = { 0, 300000 };
		note(syscall(SYS_nanosleep, &ts, NULL));
		char b = 'x';
		if ((i & 1) && write(selfpipe[1], &b, 1) != 1) _exit(4);
		note(syscall(SYS_read, selfpipe[0], &b, 1));   /* empty: SIGALRM ends it */
	}
	struct itimerval off = { { 0, 0 }, { 0, 0 } };
	setitimer(ITIMER_REAL, &off, NULL);
	int st;
	while (note(syscall(SYS_wait4, -1, &st, 0, NULL)) > 0 || rec[nrec - 1] == -EINTR)
		;
	if (write(out, &nrec, sizeof nrec) != sizeof nrec) _exit(5);
	if (write(out, rec, sizeof(long) * nrec) != (ssize_t)(sizeof(long) * nrec)) _exit(6);
	_exit(0);
}

static long seen[MAXREC * 2];

int main(void)
{
#ifndef __x86_64__
	puts("OK");   /* the register names below are x86_64's */
	return 0;
#else
	int res[2];
	if (pipe(res)) { puts("FAIL pipe"); return 1; }
	pid_t c = fork();
	if (c == 0) {
		close(res[0]);
		ptrace(PTRACE_TRACEME, 0, 0, 0);
		raise(SIGSTOP);
		child(res[1]);
	}
	close(res[1]);
	int st = 0, nseen = 0, bad = 0, entries = 0, exits = 0;
	if (waitpid(c, &st, 0) != c || !WIFSTOPPED(st)) { puts("FAIL no first stop"); return 1; }
	ptrace(PTRACE_SETOPTIONS, c, 0, (void *)PTRACE_O_TRACESYSGOOD);
	int sig = 0, inside = 0;
	long cur = -1;
	for (;;) {
		if (ptrace(PTRACE_SYSCALL, c, 0, (void *)(long)sig)) { puts("FAIL PTRACE_SYSCALL"); return 1; }
		sig = 0;
		if (waitpid(c, &st, 0) != c) { puts("FAIL waitpid"); return 1; }
		if (WIFEXITED(st) || WIFSIGNALED(st)) break;
		if (WSTOPSIG(st) != (SIGTRAP | 0x80)) { sig = WSTOPSIG(st); continue; }
		struct user_regs_struct r;
		if (ptrace(PTRACE_GETREGS, c, 0, &r)) { puts("FAIL GETREGS"); return 1; }
		if (!inside) {
			entries++;
			cur = (long)r.orig_rax;
			if ((long)r.rax != -ENOSYS && !bad++)
				printf("FAIL entry stop of %ld: rax %ld, Linux -ENOSYS\n", cur, (long)r.rax);
		} else {
			exits++;
			/* rt_sigreturn leaves orig_rax -1, so no restart follows it */
			long want = cur == SYS_rt_sigreturn ? -1 : cur;
			if ((long)r.orig_rax != want && !bad++)
				printf("FAIL exit stop of %ld after the entry of %ld: an exit stop is missing or doubled\n",
				       (long)r.orig_rax, cur);
			if ((cur == SYS_wait4 || cur == SYS_nanosleep || cur == SYS_read) && nseen < MAXREC * 2)
				seen[nseen++] = (long)r.rax;
		}
		inside = !inside;
	}
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL the child ended with %#x\n", st); return 1; }
	int n = 0;
	if (read(res[0], &n, sizeof n) != sizeof n || n <= 0 || n > MAXREC) { puts("FAIL no results"); return 1; }
	for (int got = 0; got < (int)sizeof(long) * n; ) {
		ssize_t k = read(res[0], (char *)rec + got, sizeof(long) * n - got);
		if (k <= 0) { puts("FAIL short results"); return 1; }
		got += (int)k;
	}
	/* the child's own read of the results pipe is not there: it only writes */
	if (nseen != n && !bad++)
		printf("FAIL %d exit stops of wait4/nanosleep/read, the child made %d calls\n", nseen, n);
	/* an interrupted call shows Linux's restart code at its exit stop
	 * (ERESTARTSYS 512 to ERESTART_RESTARTBLOCK 516); the handler then makes it EINTR */
	for (int i = 0; i < n && i < nseen; i++)
		if (seen[i] != rec[i] && !(rec[i] == -EINTR && seen[i] <= -512 && seen[i] >= -516)) {
			if (!bad++) printf("FAIL call %d: the tracer read rax %ld, the child got %ld\n", i, seen[i], rec[i]);
		}
	int eintr = 0;
	for (int i = 0; i < n; i++) eintr += rec[i] == -EINTR;
	printf("%d calls, %d interrupted, %d entry and %d exit stops\n", n, eintr, entries, exits);
	puts(bad ? "FAILED" : "OK");
	return bad != 0;
#endif
}
