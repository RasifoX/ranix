/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /dev/stdin, /dev/stdout and /dev/stderr are links to /proc/self/fd/0..2, as
 * on Linux: opening one opens the file that fd names. They were devices that
 * passed each read and write on to the fd; a shell running
 * `( echo x > /dev/stdout ) > file` put such a device on fd 1 itself, the
 * write passed on to itself without end, and the kernel stack overflowed: the
 * laptop reset. Checks: each is a link to its fd; opened, it is the file
 * behind the fd (a regular file, seekable); a write through /dev/stdout made
 * fd 1 lands in the file under it; a read through /dev/stdin reads the file,
 * and a pipe on fd 0 too.
 * argv[1] "safe" leaves out the write that reset the machine.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(int argc, char **argv)
{
	int safe = argc > 1 && !strcmp(argv[1], "safe");
	static const char *const names[] = { "/dev/stdin", "/dev/stdout", "/dev/stderr" };
	for (int i = 0; i < 3; i++) {
		struct stat st;
		char buf[64] = "", want[32];
		snprintf(want, sizeof want, "/proc/self/fd/%d", i);
		CHECK(lstat(names[i], &st) == 0 && S_ISLNK(st.st_mode), "%s is not a link", names[i]);
		ssize_t n = readlink(names[i], buf, sizeof buf - 1);
		CHECK(n > 0 && !strcmp(buf, want), "%s links to '%s', want %s", names[i], buf, want);
	}
	char path[] = "/tmp/devstdioXXXXXX";
	int fd = mkstemp(path);
	if (fd < 0) { printf("FAIL mkstemp: %s\nFAIL\n", strerror(errno)); return 1; }
	if (write(fd, "abcdef", 6) != 6) CHECK(0, "write");
	/* stdin from the file: /dev/stdin opens the file itself */
	pid_t p = fork();
	if (p == 0) {
		lseek(fd, 0, SEEK_SET);
		dup2(fd, 0);
		int s = open("/dev/stdin", O_RDONLY);
		struct stat st;
		char b[4] = "";
		int ok = s >= 0 && fstat(s, &st) == 0 && S_ISREG(st.st_mode) &&
		         lseek(s, 2, SEEK_SET) == 2 && read(s, b, 2) == 2 && !memcmp(b, "cd", 2);
		_exit(ok ? 0 : 1);
	}
	int st = 0;
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "/dev/stdin with a file on fd 0 is not that file");
	{   /* a pipe on fd 0: /dev/stdin opens its read end */
		int pp[2];
		if (pipe(pp) == 0) {
			p = fork();
			if (p == 0) {
				dup2(pp[0], 0);
				close(pp[1]);
				char b[8] = "";
				int s = open("/dev/stdin", O_RDONLY);
				_exit(s >= 0 && read(s, b, 5) == 5 && !memcmp(b, "hello", 5) ? 0 : 1);
			}
			close(pp[0]);
			if (write(pp[1], "hello", 5) != 5) CHECK(0, "pipe write");
			close(pp[1]);
			waitpid(p, &st, 0);
			CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "/dev/stdin on a pipe did not read it");
		}
	}
	if (!safe) {
		/* ( echo x > /dev/stdout ) > file: /dev/stdout opened and put on fd 1 */
		p = fork();
		if (p == 0) {
			int t = open(path, O_WRONLY | O_TRUNC);
			dup2(t, 1);
			int o = open("/dev/stdout", O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (o < 0) _exit(2);
			dup2(o, 1);
			if (write(1, "xyz", 3) != 3) _exit(3);
			_exit(0);
		}
		waitpid(p, &st, 0);
		char b[8] = "";
		ssize_t n = pread(fd, b, sizeof b, 0);
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0 && n == 3 && !memcmp(b, "xyz", 3),
		      "a write through /dev/stdout on fd 1: status %d, file '%.*s'", st, (int)(n > 0 ? n : 0), b);
	}
	close(fd);
	unlink(path);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
