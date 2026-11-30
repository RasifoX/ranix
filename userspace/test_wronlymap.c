// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A PROT_WRITE mapping without PROT_READ works, as on Linux, where a write-only
 * page is readable too: LTP mmap21 maps a file PROT_WRITE, MAP_SHARED and fills
 * it from a child; Ranix sent SIGSEGV. Here: an anonymous write-only page, a
 * shared write-only file mapping written in this process and in a child, the
 * file read back. PROT_NONE still faults. Usage: test_wronlymap DIR. OK. */
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static sigjmp_buf jb;
static void on_segv(int s) { (void)s; siglongjmp(jb, 1); }

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char path[256];
	snprintf(path, sizeof path, "%s/wronlymap", dir);
	signal(SIGSEGV, on_segv);
	char *a = mmap(0, 8192, PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (a == MAP_FAILED) { puts("FAIL mmap anon"); return 1; }
	if (sigsetjmp(jb, 1)) { puts("FAIL write to a write-only anonymous page"); return 1; }
	memset(a, 7, 8192);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0 || ftruncate(fd, 8192)) { puts("FAIL file"); return 1; }
	char *m = mmap(0, 8192, PROT_WRITE, MAP_SHARED, fd, 0);
	if (m == MAP_FAILED) { puts("FAIL mmap file"); return 1; }
	if (sigsetjmp(jb, 1)) { puts("FAIL write to a write-only shared file mapping"); return 1; }
	memset(m, 'p', 4096);
	pid_t c = fork();
	if (c == 0) { memset(m + 4096, 'c', 4096); _exit(0); }
	int st = 1;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL the child's write (status %d)\n", st); return 1; }
	msync(m, 8192, MS_SYNC);
	char b[8192];
	if (pread(fd, b, sizeof b, 0) != (ssize_t)sizeof b || b[0] != 'p' || b[4095] != 'p' || b[4096] != 'c' || b[8191] != 'c') {
		puts("FAIL the file does not hold what was written");
		return 1;
	}
	char *n = mmap(0, 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (!sigsetjmp(jb, 1)) { n[0] = 1; puts("FAIL PROT_NONE could be written"); return 1; }
	close(fd);
	unlink(path);
	puts("OK");
	return 0;
}
