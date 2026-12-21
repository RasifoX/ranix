/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* RLIMIT_NPROC goes with the real uid across set*uid, as Linux's
 * flag_nproc_exceeded: with RLIMIT_NPROC 3, four processes of uid 2000 run
 * (root made them: its forks are not held to the limit); one more that
 * becomes uid 2000 by setuid cannot execve (EAGAIN) while the four are
 * there, and can once two have gone. Root. Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define U 2000
#define N 3      /* the limit */
#define K (N + 1)   /* processes of U already there */
static int fails;

/* a child that becomes uid U and execs this program with "noop": its exec's errno, or 0 */
static int setuid_then_exec(const char *self)
{
	int pp[2];
	if (pipe(pp)) return -1;
	pid_t p = fork();
	if (p == 0) {
		close(pp[0]);
		if (setgid(U) || setuid(U)) _exit(1);
		char *av[] = { (char *)self, "noop", NULL };
		execv(self, av);
		int e = errno;
		if (write(pp[1], &e, sizeof e) < 0) _exit(3);
		_exit(2);
	}
	close(pp[1]);
	int e = 0;
	if (read(pp[0], &e, sizeof e) != sizeof e) e = 0;   /* closed by the exec: it went */
	close(pp[0]);
	waitpid(p, NULL, 0);
	return e;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "noop")) return 0;
	const char *self = "/proc/self/exe";
	char me[256];
	ssize_t n = readlink(self, me, sizeof me - 1);
	if (n <= 0) { puts("FAIL readlink"); return 1; }
	me[n] = 0;
	struct rlimit rl = { N, N };
	if (setrlimit(RLIMIT_NPROC, &rl)) { printf("FAIL setrlimit: %s\n", strerror(errno)); return 1; }
	pid_t kids[K];
	for (int i = 0; i < K; i++) {
		kids[i] = fork();
		if (kids[i] == 0) { if (setgid(U) || setuid(U)) _exit(1); for (;;) pause(); }
	}
	usleep(300000);
	int e = setuid_then_exec(me);
	if (e != EAGAIN) printf("FAIL exec as process %d of a user limited to %d: %s, want EAGAIN\n", K + 1, N, e ? strerror(e) : "it ran"), fails++;
	for (int i = 0; i < 2; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
	e = setuid_then_exec(me);
	if (e) printf("FAIL exec within the limit: %s\n", strerror(e)), fails++;
	for (int i = 2; i < K; i++) { kill(kids[i], SIGKILL); waitpid(kids[i], NULL, 0); }
	if (fails) return 1;
	puts("OK");
	return 0;
}
