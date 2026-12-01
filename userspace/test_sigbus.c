// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A file mapping touched past the page holding the file's end raises SIGBUS
 * (BUS_ADRERR, si_addr the address), as Linux; the rest of the last page reads
 * zeros. Shared and private alike, and a futex on such a word is EFAULT.
 * Ranix mapped a page there (LTP mmap13, futex_wake05). Usage: test_sigbus DIR. OK. */
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static sigjmp_buf env;
static volatile int code;
static volatile void *where;
static void on_bus(int s, siginfo_t *si, void *u) { (void)s; (void)u; code = si->si_code; where = si->si_addr; siglongjmp(env, 1); }

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int touch(volatile char *p, int write)
{
	code = 0; where = 0;
	if (sigsetjmp(env, 1) == 0) { if (write) *p = 1; else (void)*p; return 0; }
	return 1;
}

int main(int argc, char **argv)
{
	char path[256];
	snprintf(path, sizeof path, "%s/sigbus-file", argc > 1 ? argv[1] : "/tmp");
	long pg = sysconf(_SC_PAGESIZE);
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0 || ftruncate(fd, pg / 2)) FAIL("setup");
	struct sigaction sa = { .sa_sigaction = on_bus, .sa_flags = SA_SIGINFO };
	sigaction(SIGBUS, &sa, NULL);
	for (int priv = 0; priv < 2; priv++) {
		char *a = mmap(NULL, 2 * pg, PROT_READ | PROT_WRITE, priv ? MAP_PRIVATE : MAP_SHARED, fd, 0);
		if (a == MAP_FAILED) FAIL("mmap");
		if (touch(a + pg / 2 + 10, 0) || a[pg / 2 + 10] != 0) FAIL("%s: the last page past the end is not zeros", priv ? "private" : "shared");
		if (!touch(a + pg + 1, 1)) FAIL("%s: a write past the last page raised nothing", priv ? "private" : "shared");
		if (code != BUS_ADRERR || where != a + pg + 1) FAIL("%s: si_code %d si_addr %p, want BUS_ADRERR at %p", priv ? "private" : "shared", code, where, a + pg + 1);
		munmap(a, 2 * pg);
	}
	int zf = open(path, O_RDWR | O_TRUNC);
	int *w = mmap(NULL, pg, PROT_READ | PROT_WRITE, MAP_SHARED, zf, 0);
	if (w == MAP_FAILED) FAIL("mmap of the empty file");
	if (syscall(SYS_futex, w, FUTEX_WAKE, 1, NULL, NULL, 0) != -1 || errno != EFAULT)
		FAIL("futex on a word past the end: errno %d, want EFAULT", errno);
	munmap(w, pg);
	close(zf); close(fd); unlink(path);
	puts("OK");
	return 0;
}
