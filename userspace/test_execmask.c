/* SPDX-License-Identifier: EUPL-1.2 */
/* execve keeps the signal mask and the pending signals (POSIX, Linux); only
 * caught signals go back to SIG_DFL. posix_spawn's setsigmask relies on it
 * (CPython's test_posix.TestPosixSpawn.test_setsigmask). Prints OK. */
#include <stdio.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

static void h(int s) { (void)s; }

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child")) {
		sigset_t m, p;
		sigprocmask(SIG_BLOCK, NULL, &m);
		sigpending(&p);
		struct sigaction sa;
		sigaction(SIGUSR2, NULL, &sa);
		if (!sigismember(&m, SIGUSR1)) { printf("FAIL: mask lost across exec\n"); return 1; }
		if (!sigismember(&p, SIGUSR1)) { printf("FAIL: pending SIGUSR1 lost across exec\n"); return 1; }
		if (sa.sa_handler != SIG_DFL) { printf("FAIL: caught SIGUSR2 not reset to SIG_DFL\n"); return 1; }
		return 0;
	}
	pid_t pid = fork();
	if (pid == 0) {
		sigset_t m;
		sigemptyset(&m);
		sigaddset(&m, SIGUSR1);
		sigprocmask(SIG_BLOCK, &m, NULL);
		signal(SIGUSR2, h);
		raise(SIGUSR1);                  /* blocked: stays pending */
		execl(argv[0], argv[0], "child", (char *)0);
		_exit(127);
	}
	int st = 0;
	waitpid(pid, &st, 0);
	if (WIFSIGNALED(st)) { printf("FAIL: child killed by signal %d\n", WTERMSIG(st)); return 1; }
	if (!WIFEXITED(st) || WEXITSTATUS(st)) return 1;
	printf("OK\n");
	return 0;
}
