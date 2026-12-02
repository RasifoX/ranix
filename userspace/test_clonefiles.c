// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* clone(CLONE_FILES) without CLONE_VM shares the fd table, as Linux: what the
 * child closes or opens is the parent's (Ranix copied the table for every
 * clone without CLONE_VM: LTP close_range01's child closed nothing of its
 * parent's). And exec takes the table apart first (Linux unshare_files): the
 * child's new image must not close its parent's close-on-exec descriptors.
 * So do close_range(CLOSE_RANGE_UNSHARE) and unshare(CLONE_FILES): what the
 * child closes after them is its own (close_range02 passed only while the
 * table was never shared). OK. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static int fd;
static char stk[65536];

static int open_at(int at, int flags)
{
	int t = open("/dev/null", O_RDONLY | flags);
	if (t < 0) return -1;
	if (t != at && (dup3(t, at, flags & O_CLOEXEC) < 0 || close(t))) return -1;
	return at;
}
static int is_open(int f) { return fcntl(f, F_GETFD) >= 0; }

static int swap_child(void *a) { (void)a; close(fd); return open_at(50, 0) == 50 ? 0 : 1; }
static int range_child(void *a) { (void)a; return syscall(SYS_close_range, 3, ~0U, 0) ? 1 : 0; }
static int unshare_range_child(void *a)
{
	(void)a;
	if (syscall(SYS_close_range, 70, 70, 2 /* CLOSE_RANGE_UNSHARE */)) return 1;
	return fcntl(70, F_GETFD) >= 0;   /* gone here */
}
static int unshare_child(void *a)
{
	(void)a;
	if (unshare(CLONE_FILES) || close(71)) return 1;
	return 0;
}
static int exec_child(void *a)
{
	(void)a;
	execl("/proc/self/exe", "test_clonefiles", "exit", (char *)NULL);
	return 127;
}

static int run(int (*fn)(void *))
{
	int st;
	pid_t c = clone(fn, stk + sizeof stk, CLONE_FILES | SIGCHLD, NULL);
	if (c < 0 || waitpid(c, &st, 0) != c) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "exit")) return 0;
	fd = open_at(40, 0);
	if (fd < 0 || run(swap_child)) FAIL("child that closes and opens");
	if (is_open(40)) FAIL("the child's close of fd 40 did not reach the parent");
	if (!is_open(50)) FAIL("the child's fd 50 is not the parent's");
	close(50);
	if (open_at(41, 0) < 0 || open_at(1000, 0) < 0 || run(range_child)) FAIL("close_range child");
	if (is_open(41) || is_open(1000)) FAIL("the child's close_range left the parent's fds open");
	if (open_at(70, 0) < 0 || run(unshare_range_child)) FAIL("close_range(CLOSE_RANGE_UNSHARE) child");
	if (!is_open(70)) FAIL("close_range(CLOSE_RANGE_UNSHARE) in the child closed the parent's fd 70");
	if (open_at(71, 0) < 0 || run(unshare_child)) FAIL("unshare(CLONE_FILES) child");
	if (!is_open(71)) FAIL("a close after unshare(CLONE_FILES) closed the parent's fd 71");
	close(70);
	close(71);
	if (open_at(60, O_CLOEXEC) < 0) FAIL("open close-on-exec fd");
	if (run(exec_child)) FAIL("exec child");
	if (!is_open(60)) FAIL("the child's exec closed the parent's close-on-exec fd 60");
	close(60);
	puts("OK");
	return 0;
}
