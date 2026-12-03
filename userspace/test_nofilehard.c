// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_NOFILE's hard limit is at least 4096 by default (Linux INR_OPEN_MAX;
 * the soft one stays 1024), so an unprivileged program can raise its own soft
 * limit and open more files. Ranix set both to 1024: LTP pipe15 (2051 fds)
 * stopped at TCONF. Run as root: drops to nobody, then raises soft to hard and
 * holds 3000 descriptors. OK. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int child(void)
{
	if (setgid(65534) || setuid(65534)) FAIL("dropping to nobody: %s", strerror(errno));
	struct rlimit r;
	if (getrlimit(RLIMIT_NOFILE, &r)) FAIL("getrlimit");
	if (r.rlim_max != RLIM_INFINITY && r.rlim_max < 4096)
		FAIL("RLIMIT_NOFILE hard is %llu, Linux's default is 4096", (unsigned long long)r.rlim_max);
	r.rlim_cur = r.rlim_max == RLIM_INFINITY || r.rlim_max > 4096 ? 4096 : r.rlim_max;
	if (setrlimit(RLIMIT_NOFILE, &r)) FAIL("raising the soft limit to %llu unprivileged: %s", (unsigned long long)r.rlim_cur, strerror(errno));
	for (int i = 0; i < 3000; i++)
		if (dup(0) < 0) FAIL("dup number %d with soft %llu: %s", i, (unsigned long long)r.rlim_cur, strerror(errno));
	return 0;
}

int main(void)
{
	if (getuid() != 0) FAIL("needs root (drops to nobody)");
	pid_t p = fork();
	if (p == 0) { int r = child(); fflush(stdout); _exit(r); }   /* _exit drops stdio's buffer */
	int st;
	if (waitpid(p, &st, 0) != p || !WIFEXITED(st)) FAIL("the child did not exit");
	if (WEXITSTATUS(st)) return 1;   /* it said why */
	puts("OK");
	return 0;
}
