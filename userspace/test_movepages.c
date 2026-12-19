// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* move_pages(2) and migrate_pages(2) on one memory node, as Linux answers
 * them: move_pages with no nodes reports node 0 for a present page, -ENOENT
 * for a file's page not mapped in yet, -EFAULT for an anonymous page never
 * touched and where nothing is mapped; moving
 * to node 0 reports 0, to a node with no memory is ENODEV; bad flags are
 * EINVAL, a missing pid ESRCH, MOVE_ALL needs CAP_SYS_NICE and another user's
 * process ptrace access (EPERM). migrate_pages from and to node 0 returns 0,
 * to no usable node EINVAL, to a node the task may not use EPERM without
 * CAP_SYS_NICE, and a mask of too many bits EINVAL. A child's pages are read
 * by pid too. Both were ENOSYS. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static long mp(pid_t pid, unsigned long n, void **pages, const int *nodes, int *st, int flags)
{
	long r = syscall(SYS_move_pages, pid, n, pages, nodes, st, flags);
	return r < 0 ? -errno : r;
}

static long mig(pid_t pid, unsigned long maxnode, unsigned long *o, unsigned long *n)
{
	long r = syscall(SYS_migrate_pages, pid, maxnode, o, n);
	return r < 0 ? -errno : r;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *m = mmap(0, 3 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	char *gone = (char *)(uintptr_t)pg;   /* the page after NULL: never mapped */
	if (m == MAP_FAILED) { printf("FAIL mmap\n"); return 1; }
	m[0] = 1;
	m[2 * pg] = 1;
	static int stack_var = 1;
	int fd = open("/proc/self/exe", O_RDONLY);
	char *file = fd < 0 ? MAP_FAILED : mmap(0, pg, PROT_READ, MAP_PRIVATE, fd, 0);
	if (file == MAP_FAILED) { printf("FAIL mmap of /proc/self/exe\n"); return 1; }
	void *pages[5] = { m, m + pg, gone, &stack_var, file };
	int st[5] = { 99, 99, 99, 99, 99 };
	long r = mp(0, 5, pages, NULL, st, 0);
	CHECK(r == 0, "move_pages query: %ld", r);
	CHECK(st[0] == 0, "status of a present page: %d, want node 0", st[0]);
	CHECK(st[1] == -EFAULT, "status of an untouched anonymous page: %d, want -EFAULT", st[1]);
	CHECK(st[2] == -EFAULT, "status of an unmapped address: %d, want -EFAULT", st[2]);
	CHECK(st[3] == 0, "status of a data page: %d", st[3]);
	CHECK(st[4] == -ENOENT, "status of a file page not touched: %d, want -ENOENT", st[4]);

	int to0[2] = { 0, 0 };
	void *two[2] = { m, m + 2 * pg };
	int st2[2] = { 99, 99 };
	r = mp(0, 2, two, to0, st2, 2 /* MPOL_MF_MOVE */);
	CHECK(r == 0 && st2[0] == 0 && st2[1] == 0, "move to node 0: %ld, status %d %d", r, st2[0], st2[1]);
	int to1[1] = { 1 };
	r = mp(0, 1, two, to1, st2, 2);
	CHECK(r == -ENODEV, "move to node 1 (no memory): %ld, want -ENODEV", r);
	r = mp(0, 1, two, NULL, st2, 0x100);
	CHECK(r == -EINVAL, "move_pages flags 0x100: %ld", r);
	r = mp(0, 1, (void **)8, NULL, st2, 0);
	CHECK(r == -EFAULT, "move_pages with a bad page array: %ld", r);
	r = mp(0x3ffffff0, 1, two, NULL, st2, 0);
	CHECK(r == -ESRCH, "move_pages of a missing pid: %ld", r);
	r = mp(0, 0, NULL, NULL, NULL, 0);
	CHECK(r == 0, "move_pages of no pages: %ld", r);

	unsigned long n0 = 1, n1 = 2, none = 0, big[2] = { 0, 0 };
	r = mig(0, 2, &n0, &n0);
	CHECK(r == 0, "migrate_pages node 0 to node 0: %ld", r);
	r = mig(getpid(), 64, &n0, &n0);
	CHECK(r == 0, "migrate_pages of own pid: %ld", r);
	r = mig(0, 64, &n0, &none);
	CHECK(r == -EINVAL, "migrate_pages to no node: %ld, want -EINVAL", r);
	r = mig(0, 4096 * 8 + 2, big, big);
	CHECK(r == -EINVAL, "migrate_pages with too many bits: %ld", r);
	r = mig(0, 64, (unsigned long *)8, &n0);
	CHECK(r == -EFAULT, "migrate_pages from a bad mask: %ld", r);
	r = mig(0x3ffffff0, 64, &n0, &n0);
	CHECK(r == -ESRCH, "migrate_pages of a missing pid: %ld", r);

	/* a child's pages, read by pid; then the same from another user */
	int pfd[2];
	if (pipe(pfd)) return 1;
	pid_t c = fork();
	if (c == 0) { m[pg] = 2; close(pfd[0]); if (write(pfd[1], "x", 1)) {} pause(); _exit(0); }
	char b;
	if (read(pfd[0], &b, 1) != 1) return 1;
	void *cp[2] = { m, m + pg };
	int cs[2] = { 99, 99 };
	r = mp(c, 2, cp, NULL, cs, 0);
	CHECK(r == 0 && cs[0] == 0 && cs[1] == 0, "child's pages by pid: %ld, status %d %d", r, cs[0], cs[1]);
	if (getuid() == 0) {
		pid_t u = fork();
		if (u == 0) {
			if (setgid(65534) || setuid(65534)) _exit(2);
			int bad = 0;
			if (mp(c, 2, cp, NULL, cs, 0) != -EPERM) bad |= 1;
			if (mp(0, 1, cp, NULL, cs, 4 /* MPOL_MF_MOVE_ALL */) != -EPERM) bad |= 2;
			if (mig(c, 64, &n0, &n0) != -EPERM) bad |= 4;
			if (mig(0, 64, &n0, &n1) != -EPERM) bad |= 8;
			_exit(bad);
		}
		int ws = 0;
		waitpid(u, &ws, 0);
		CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "unprivileged checks (bits: 1 other's pages, 2 MOVE_ALL, 4 other's migrate, 8 node 1): %x", ws);
		r = mig(0, 64, &n0, &n1);
		CHECK(r == -EINVAL, "root's migrate_pages to node 1 only: %ld, want -EINVAL", r);
	}
	kill(c, SIGKILL);
	waitpid(c, 0, 0);
	if (!fails) printf("OK\n");
	return fails != 0;
}
