/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A call that copies from or to user memory holds its file the whole time, as
 * Linux's fdget: a sibling thread closing the fd in the middle must not free
 * the file (or its inode) under the call. Three threads call fsetxattr,
 * fgetxattr, flistxattr, fremovexattr, futimens, statx(AT_EMPTY_PATH),
 * preadv2(RWF_NOWAIT), timerfd_settime/gettime, inotify_add_watch and
 * fcntl(F_GETOWN_EX) with their user buffers on fresh, untouched pages, so
 * every copy faults (64 KiB xattr values fault 16 times), while the main
 * thread closes the same fd numbers and opens them again, mostly on a memfd
 * (whose inode goes with its last close). Another thread maps and unmaps
 * memory while one more looks mappings up next to it (shared FUTEX_WAKE,
 * madvise(MADV_HUGEPAGE), mremap growing in place): a mapping is looked up only under the lock that
 * its munmap takes. Errors such as EBADF are fine; the kernel must stay up.
 * Runs about 6 seconds. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

#define FX 200   /* a regular file: the tmpfs file or a memfd */
#define FT 201   /* a timerfd */
#define FI 202   /* an inotify fd */
#define FILEPATH "/tmp/fdpinrace_f"
#define SPAN (4UL << 20)

static volatile int stop;
static volatile long calls;
static void *volatile span;   /* the mapping thread's current region, or NULL */
static int fails;

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

/* a page nobody has touched yet: a copy to or from it faults */
static char *fresh(void)
{
	void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return p == MAP_FAILED ? NULL : p;
}
static void drop(char *p) { if (p) munmap(p, 4096); }

/* 17 untouched pages: a 64 KiB copy faults 16 times, a long stretch for the
 * close to land in */
#define BIG (17 * 4096)
static char *fresh_big(void)
{
	void *p = mmap(NULL, BIG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	return p == MAP_FAILED ? NULL : p;
}

static void *fdcalls(void *a)
{
	(void)a;
	while (!stop) {
		char *p = fresh();
		if (!p) continue;
		/* the name and the value both on the untouched page */
		strcpy(p, "user.pin");
		fsetxattr(FX, p, p + 64, 64, 0);
		drop(p);
		char *b = fresh_big();   /* a 64 KiB value in and out over untouched pages */
		if (b) {
			memcpy(b, "user.big", 9);
			fsetxattr(FX, b, b + 4096, 65536, 0);
			munmap(b, BIG);
		}
		b = fresh_big();
		if (b) {
			memcpy(b, "user.big", 9);
			fgetxattr(FX, b, b + 4096, 65536);
			munmap(b, BIG);
		}
		p = fresh();
		if (p) { memcpy(p, "user.pin", 9); fgetxattr(FX, p, p + 2048, 1024); }
		drop(p); p = fresh();
		flistxattr(FX, p, 4096);
		drop(p); p = fresh();
		if (p) { memcpy(p, "user.pin", 9); fremovexattr(FX, p); }
		drop(p); p = fresh();
		futimens(FX, (struct timespec *)p);   /* zero times are valid */
		drop(p); p = fresh();
		syscall(SYS_statx, FX, "", AT_EMPTY_PATH, 0x7ff, p);
		drop(p); p = fresh();
		if (p) {
			struct iovec iov = { p + 1024, 512 };
			syscall(SYS_preadv2, FX, &iov, 1, -1L, -1L, 8 /* RWF_NOWAIT */);
		}
		drop(p); p = fresh();
		timerfd_gettime(FT, (struct itimerspec *)p);
		drop(p); p = fresh();
		struct itimerspec z = { { 0, 0 }, { 0, 0 } };
		timerfd_settime(FT, 0, &z, (struct itimerspec *)p);
		drop(p); p = fresh();
		if (p) { strcpy(p, "/tmp"); inotify_add_watch(FI, p, IN_CREATE); }
		drop(p); p = fresh();
		fcntl(FX, F_GETOWN_EX, p);
		drop(p);
		__atomic_add_fetch(&calls, 1, __ATOMIC_RELAXED);
	}
	return NULL;
}

/* maps and unmaps a region over and over */
static void *mapper(void *a)
{
	(void)a;
	while (!stop) {
		void *m = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED) continue;
		*(volatile int *)m = 1;
		span = m;
		for (volatile int i = 0; i < 200; i++) ;
		span = NULL;
		munmap(m, SPAN);
		m = mmap(NULL, SPAN, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED) continue;
		span = m;
		for (volatile int i = 0; i < 200; i++) ;
		span = NULL;
		munmap(m, SPAN);
	}
	return NULL;
}

/* looks the mapper's region up while it may be going away */
static void *looker(void *a)
{
	(void)a;
	while (!stop) {
		char *m = span;
		if (!m) continue;
		syscall(SYS_futex, (int *)m, FUTEX_WAKE, 1, NULL, NULL, 0);   /* shared: keyed by its mapping */
		uintptr_t h = ((uintptr_t)m + (2UL << 20) - 1) & ~((2UL << 20) - 1);
		madvise((void *)h, 2UL << 20, MADV_HUGEPAGE);
		mremap(m, 4096, 8192, 0);   /* grows in place only if nothing is there */
	}
	return NULL;
}

static void reopen(int memfd)
{
	int fd = memfd ? memfd_create("fdpinrace", 0) : open(FILEPATH, O_RDWR);
	if (fd >= 0) {
		if (memfd) write(fd, "x", 1);
		dup2(fd, FX);
		close(fd);
	}
	fd = timerfd_create(CLOCK_MONOTONIC, 0);
	if (fd >= 0) { dup2(fd, FT); close(fd); }
	fd = inotify_init1(0);
	if (fd >= 0) { dup2(fd, FI); close(fd); }
}

int main(void)
{
	int fd = open(FILEPATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) { FAIL("open %s errno=%d", FILEPATH, errno); printf("FAIL\n"); return 1; }
	write(fd, "x", 1);
	close(fd);
	reopen(0);

	pthread_t t[5];
	void *(*fn[5])(void *) = { fdcalls, fdcalls, fdcalls, mapper, looker };
	for (int i = 0; i < 5; i++)
		if (pthread_create(&t[i], NULL, fn[i], NULL)) { FAIL("pthread_create %d", i); printf("FAIL\n"); return 1; }

	struct timespec t0, now;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	long rounds = 0;
	do {
		close(FX); close(FT); close(FI);
		reopen((rounds & 3) != 0);   /* mostly a memfd: its inode goes with the file */
		rounds++;
		clock_gettime(CLOCK_MONOTONIC, &now);
	} while (now.tv_sec - t0.tv_sec < 6);
	stop = 1;
	for (int i = 0; i < 5; i++) pthread_join(t[i], NULL);

	if (rounds < 10) FAIL("only %ld close rounds", rounds);
	if (calls < 10) FAIL("only %ld call rounds", calls);
	unlink(FILEPATH);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
