/* SPDX-License-Identifier: EUPL-1.2 */
/* A SIGKILL sent while the child is inside execve kills it, as in Linux.
 * Clearing pending signals at exec lost it and the new program ran on
 * (CPython's test_os.test_waitstatus_to_exitcode_kill: spawnv, kill, waitpid
 * got exit status 0). The parent kills at delays that land in exec.
 * Usage: test_killexec PROGRAM (a program that sleeps, e.g. /bin/sleep). */
#include <stdio.h>
#include <signal.h>
#include <unistd.h>
#include <sys/wait.h>

int main(int argc, char **argv)
{
	const char *prog = argc > 1 ? argv[1] : "/bin/sleep";
	static const int delay_us[] = { 0, 50, 100, 200, 300, 500, 800 };
	for (int r = 0; r < 70; r++) {
		pid_t p = fork();
		if (p < 0) { printf("FAIL: fork\n"); return 1; }
		if (p == 0) { execl(prog, "sleep", "5", (char *)0); _exit(127); }
		usleep(delay_us[r % 7]);
		kill(p, SIGKILL);
		int st = 0;
		waitpid(p, &st, 0);
		if (!WIFSIGNALED(st) || WTERMSIG(st) != SIGKILL) {
			printf("FAIL: run %d (kill after %d us): status 0x%x, want SIGKILL\n", r, delay_us[r % 7], st);
			return 1;
		}
	}
	printf("OK\n");
	return 0;
}
