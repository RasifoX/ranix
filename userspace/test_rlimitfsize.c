// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* RLIMIT_FSIZE, as Linux: with a limit of 10 bytes a write of 26 is cut to 10,
 * the next is EFBIG with SIGXFSZ, a pwrite crossing it is cut, ftruncate past
 * it is EFBIG and to 0 still works. Ranix wrote all 26 (LTP setrlimit01).
 * Usage: test_rlimitfsize DIR. OK. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

static volatile sig_atomic_t xfsz;
static void on_xfsz(int s) { (void)s; xfsz = 1; }

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char f[256];
	snprintf(f, sizeof f, "%s/rlimitfsize-file", dir);
	unlink(f);
	pid_t c = fork();
	if (c == 0) {
		signal(SIGXFSZ, on_xfsz);
		struct rlimit r = { 10, 10 };
		if (setrlimit(RLIMIT_FSIZE, &r)) _exit(2);
		int fd = open(f, O_CREAT | O_RDWR | O_TRUNC, 0644);
		if (fd < 0) _exit(3);
		if (write(fd, "abcdefghijklmnopqrstuvwxyz", 26) != 10) _exit(4);
		if (write(fd, "x", 1) != -1 || errno != EFBIG || !xfsz) _exit(5);
		if (pwrite(fd, "0123456789", 10, 5) != 5) _exit(6);
		if (ftruncate(fd, 20) != -1 || errno != EFBIG) _exit(7);
		if (ftruncate(fd, 0)) _exit(8);
		_exit(0);
	}
	int st;
	waitpid(c, &st, 0);
	unlink(f);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) {
		static const char *why[] = { "", "", "setrlimit", "open", "a 26-byte write was not cut to 10", "past the limit: not EFBIG with SIGXFSZ",
		                             "a pwrite crossing the limit was not cut", "ftruncate past the limit: not EFBIG", "ftruncate to 0" };
		int e = WIFEXITED(st) ? WEXITSTATUS(st) : 0;
		printf("FAIL %s (status %#x)\n", e > 1 && e < 9 ? why[e] : "child", st);
		return 1;
	}
	puts("OK");
	return 0;
}
