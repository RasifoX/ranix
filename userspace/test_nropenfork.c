// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* An fd table holding an fd at or past fs.nr_open (lowered after the fd was
 * opened) cannot be copied, as Linux dup_fd: fork and unshare(CLONE_FILES) of a
 * CLONE_FILES child are EMFILE (Ranix copied it; LTP unshare03). Once the fd
 * is closed, fork works again. Needs root; nr_open is put back. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static char old[32];
static void put(const char *v) { int fd = open("/proc/sys/fs/nr_open", O_WRONLY); if (fd >= 0) { if (write(fd, v, strlen(v)) < 0) {} close(fd); } }
#define FAIL(...) do { put(old); printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static char stk[65536];
static int child(void *a) { (void)a; return unshare(CLONE_FILES) == -1 && errno == EMFILE ? 0 : 1; }

int main(void)
{
	int fd = open("/proc/sys/fs/nr_open", O_RDONLY);
	ssize_t n = fd >= 0 ? read(fd, old, sizeof old - 1) : -1;
	if (fd >= 0) close(fd);
	if (n <= 0) { puts("FAIL reading /proc/sys/fs/nr_open"); return 1; }
	old[n] = 0;
	struct rlimit rl = { 4096, 4096 };
	if (setrlimit(RLIMIT_NOFILE, &rl)) FAIL("setrlimit: %d", errno);
	if (dup2(1, 3000) != 3000) FAIL("dup2 to 3000: %d", errno);
	put("2048");
	errno = 0;
	pid_t p = fork();
	if (p == 0) _exit(0);
	if (p > 0) { waitpid(p, NULL, 0); FAIL("fork with fd 3000 past nr_open 2048 succeeded, want EMFILE"); }
	if (errno != EMFILE) FAIL("fork: errno %d, want EMFILE", errno);
	pid_t c = clone(child, stk + sizeof stk, CLONE_FILES | SIGCHLD, NULL);
	if (c < 0) FAIL("clone CLONE_FILES: %d", errno);
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("unshare(CLONE_FILES) with fd 3000 past nr_open: not EMFILE");
	close(3000);
	p = fork();
	if (p == 0) _exit(0);
	if (p < 0) FAIL("fork after closing the fd: %d", errno);
	waitpid(p, NULL, 0);
	put(old);
	puts("OK");
	return 0;
}
