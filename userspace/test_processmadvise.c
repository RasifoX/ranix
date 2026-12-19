// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* process_madvise(2) on a child through its pidfd, as Linux answers it: root
 * may advise MADV_COLD, MADV_PAGEOUT and MADV_WILLNEED over a list of ranges
 * and gets the bytes advised; the child's memory is unchanged after. Advice
 * that could harm another process (MADV_DONTNEED) is EINVAL, flags are
 * EINVAL, an fd that is no pidfd EBADF, an unmapped range ENOMEM, an
 * unaligned one EINVAL, a bad iovec array EFAULT. A user without
 * CAP_SYS_NICE is refused another process of its own (EPERM) and another
 * user's process (EACCES or EPERM). Both kernels with the call share these
 * answers from Linux 5.10 on. It was ENOSYS. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_process_madvise   /* older libc headers */
#if defined(__mips__)
#define SYS_process_madvise 4440
#else
#define SYS_process_madvise 440
#endif
#endif
#ifndef MADV_COLD
#define MADV_COLD 20
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static long pmadv(int fd, const struct iovec *v, unsigned long n, int advice, unsigned flags)
{
	long r = syscall(SYS_process_madvise, fd, v, n, advice, flags);
	return r < 0 ? -errno : r;
}

/* a child holding 4 written pages at the same address as ours, until killed */
static pid_t child_with(char *m, long pg, int *pidfd)
{
	int p[2];
	if (pipe(p)) return -1;
	pid_t c = fork();
	if (c == 0) {
		for (int i = 0; i < 4; i++) m[i * pg] = (char)(i + 1);
		if (write(p[1], "x", 1)) {}
		for (;;) {
			pause();
		}
	}
	char b;
	if (read(p[0], &b, 1) != 1) return -1;
	close(p[0]); close(p[1]);
	*pidfd = (int)syscall(SYS_pidfd_open, c, 0);
	return c;
}

int main(void)
{
	long pg = sysconf(_SC_PAGESIZE);
	char *m = mmap(0, 4 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { printf("FAIL mmap\n"); return 1; }
	int pidfd;
	pid_t c = child_with(m, pg, &pidfd);
	if (c < 0 || pidfd < 0) { printf("FAIL child or pidfd_open: %s\n", strerror(errno)); return 1; }

	struct iovec v[2] = { { m, pg }, { m + 2 * pg, 2 * pg } };
	long r = pmadv(pidfd, v, 2, MADV_COLD, 0);
	CHECK(r == 3 * pg, "MADV_COLD on the child: %ld, want %ld", r, 3 * pg);
	r = pmadv(pidfd, v, 2, MADV_PAGEOUT, 0);
	CHECK(r == 3 * pg, "MADV_PAGEOUT on the child: %ld", r);
	r = pmadv(pidfd, v, 1, MADV_WILLNEED, 0);
	CHECK(r == pg, "MADV_WILLNEED on the child: %ld", r);
	r = pmadv(pidfd, v, 0, MADV_COLD, 0);
	CHECK(r == 0, "no ranges: %ld", r);

	r = pmadv(pidfd, v, 1, MADV_DONTNEED, 0);
	CHECK(r == -EINVAL, "MADV_DONTNEED on another process: %ld, want -EINVAL", r);
	r = pmadv(pidfd, v, 1, MADV_COLD, 1);
	CHECK(r == -EINVAL, "flags 1: %ld", r);
	r = pmadv(0, v, 1, MADV_COLD, 0);
	CHECK(r == -EBADF, "stdin as the pidfd: %ld, want -EBADF", r);
	r = pmadv(pidfd, (struct iovec *)8, 1, MADV_COLD, 0);
	CHECK(r == -EFAULT, "a bad iovec array: %ld", r);
	r = pmadv(pidfd, v, 2000, MADV_COLD, 0);
	CHECK(r == -EINVAL, "2000 iovecs: %ld", r);
	struct iovec hole = { (void *)(uintptr_t)pg, pg };
	r = pmadv(pidfd, &hole, 1, MADV_COLD, 0);
	CHECK(r == -ENOMEM, "an unmapped range: %ld, want -ENOMEM", r);
	struct iovec odd = { m + 1, pg };
	r = pmadv(pidfd, &odd, 1, MADV_COLD, 0);
	CHECK(r == -EINVAL, "an unaligned range: %ld", r);
	/* the first range advised, the second unmapped: the bytes of the first */
	struct iovec part[2] = { { m, pg }, { (void *)(uintptr_t)pg, pg } };
	r = pmadv(pidfd, part, 2, MADV_COLD, 0);
	CHECK(r == pg, "a good then a bad range: %ld, want %ld", r, pg);

	/* the child's memory is as it wrote it, paged out or not */
	char got[4] = { 0 };
	for (int i = 0; i < 4; i++) {
		struct iovec l = { &got[i], 1 }, rv = { m + i * pg, 1 };
		if (process_vm_readv(c, &l, 1, &rv, 1, 0) != 1) got[i] = -1;
	}
	CHECK(got[0] == 1 && got[1] == 2 && got[2] == 3 && got[3] == 4,
	      "child's pages after advice: %d %d %d %d", got[0], got[1], got[2], got[3]);

	if (getuid() == 0) {
		pid_t u = fork();
		if (u == 0) {
			if (setgid(65534) || setuid(65534)) _exit(2);
			prctl(PR_SET_DUMPABLE, 1);   /* the uid change cleared it: its own child may be traced */
			int bad = 0;
			long e = pmadv(pidfd, v, 1, MADV_COLD, 0);   /* root's child */
			if (e != -EACCES && e != -EPERM) bad |= 1;
			int ofd;
			pid_t o = child_with(m, pg, &ofd);          /* one of its own */
			if (o < 0 || ofd < 0) bad |= 8;
			else if (pmadv(ofd, v, 1, MADV_COLD, 0) != -EPERM) bad |= 2;
			if (o > 0) { kill(o, SIGKILL); waitpid(o, 0, 0); }
			_exit(bad);
		}
		int ws = 0;
		waitpid(u, &ws, 0);
		CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0,
		      "unprivileged checks (bits: 1 another user's, 2 own without CAP_SYS_NICE, 8 setup): %x", ws);
	}
	kill(c, SIGKILL);
	waitpid(c, 0, 0);
	r = pmadv(pidfd, v, 1, MADV_COLD, 0);
	CHECK(r == -ESRCH, "after the child is gone: %ld, want -ESRCH", r);
	if (!fails) printf("OK\n");
	return fails != 0;
}
