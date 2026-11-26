/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The system calls an ABI keeps from before the *at forms answer, each as its
 * successor. musl reaches them by number where the ABI has one (x86_64, mips
 * o32): readlink, symlink, link, creat, chown, lchown, truncate, alarm, time,
 * epoll_create, eventfd, inotify_init, pause, epoll_wait. A number left without a case came back
 * ENOSYS: on the modem (mips) `ls -l` could not read a symlink. Each is called
 * by its own number where the ABI defines it, else skipped. Also the open flags
 * the kernel spells itself (creat's O_CREAT|O_TRUNC, O_ASYNC through F_SETFL):
 * the ABI's values, which on mips are not x86's.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
static __attribute__((unused)) void on_usr1(int s) { (void)s; }
static __attribute__((unused)) int epoll_like_create(void)
{
#ifdef SYS_epoll_create1
	return (int)syscall(SYS_epoll_create1, 0);
#else
	return -1;
#endif
}
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

int main(void)
{
	char dir[] = "/tmp/legacyXXXXXX";
	if (!mkdtemp(dir)) { printf("FAIL mkdtemp: %s\nFAIL\n", strerror(errno)); return 1; }
	char f[64], s[64], l[64], buf[64] = "";
	snprintf(f, sizeof f, "%s/f", dir);
	snprintf(s, sizeof s, "%s/s", dir);
	snprintf(l, sizeof l, "%s/l", dir);
	long r;
#ifdef SYS_creat
	r = syscall(SYS_creat, f, 0644);
	CHECK(r >= 0, "creat: %s", strerror(errno));
	if (r >= 0) { if (write((int)r, "abcdef", 6) != 6) CHECK(0, "write"); close((int)r); }
#else
	{ int fd = open(f, O_CREAT | O_WRONLY, 0644); if (fd >= 0) { if (write(fd, "abcdef", 6) != 6) CHECK(0, "write"); close(fd); } }
#endif
#ifdef SYS_symlink
	r = syscall(SYS_symlink, "f", s);
	CHECK(r == 0, "symlink: %s", strerror(errno));
#else
	CHECK(symlink("f", s) == 0, "symlink: %s", strerror(errno));
#endif
#ifdef SYS_readlink
	memset(buf, 0, sizeof buf);
	r = syscall(SYS_readlink, s, buf, sizeof buf - 1);
	CHECK(r == 1 && buf[0] == 'f', "readlink: %ld %s (%s)", r, buf, strerror(errno));
#endif
#ifdef SYS_link
	r = syscall(SYS_link, f, l);
	CHECK(r == 0, "link: %s", strerror(errno));
	struct stat st;
	CHECK(stat(f, &st) == 0 && st.st_nlink == 2, "link: nlink %ld", (long)st.st_nlink);
#endif
#ifdef SYS_truncate
	r = syscall(SYS_truncate, f, 3L);
	CHECK(r == 0, "truncate: %s", strerror(errno));
	struct stat ts;
	CHECK(stat(f, &ts) == 0 && ts.st_size == 3, "truncate: size %lld", (long long)ts.st_size);
#endif
#ifdef SYS_chown
	r = syscall(SYS_chown, f, getuid(), getgid());
	CHECK(r == 0, "chown: %s", strerror(errno));
#endif
#ifdef SYS_lchown
	r = syscall(SYS_lchown, s, getuid(), getgid());
	CHECK(r == 0, "lchown: %s", strerror(errno));
#endif
#ifdef SYS_alarm
	r = syscall(SYS_alarm, 100);
	CHECK(r == 0, "alarm: %ld %s", r, strerror(errno));
	r = syscall(SYS_alarm, 0);
	CHECK(r > 90 && r <= 100, "alarm: %ld left, want about 100", r);
#endif
#ifdef SYS_time
	struct timespec now;
	clock_gettime(CLOCK_REALTIME, &now);
	r = syscall(SYS_time, 0);
	CHECK(r >= (long)now.tv_sec && r <= (long)now.tv_sec + 2, "time: %ld, clock says %ld (%s)", r, (long)now.tv_sec, strerror(errno));
#endif
#ifdef SYS_epoll_create
	r = syscall(SYS_epoll_create, 1);
	CHECK(r >= 0, "epoll_create: %s", strerror(errno));
	if (r >= 0) close((int)r);
	r = syscall(SYS_epoll_create, 0);
	CHECK(r < 0 && errno == EINVAL, "epoll_create(0): %ld, want EINVAL", r);
#endif
#ifdef SYS_eventfd
	r = syscall(SYS_eventfd, 5);
	CHECK(r >= 0, "eventfd: %s", strerror(errno));
	if (r >= 0) {
		unsigned long long v = 0;
		CHECK(read((int)r, &v, 8) == 8 && v == 5, "eventfd: read %llu, want 5", v);
		close((int)r);
	}
#endif
#ifdef SYS_inotify_init
	r = syscall(SYS_inotify_init);
	CHECK(r >= 0, "inotify_init: %s", strerror(errno));
	if (r >= 0) close((int)r);
#endif
#ifdef SYS_pause
	{   /* pause waits for a signal: ENOSYS left a fork bomb's children spinning */
		pid_t c = fork();
		if (c == 0) {
			signal(SIGUSR1, on_usr1);
			long pr = syscall(SYS_pause);
			_exit(pr == -1 && errno == EINTR ? 0 : 1);
		}
		usleep(200000);
		kill(c, SIGUSR1);
		int st = 0;
		waitpid(c, &st, 0);
		CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "pause did not wait for the signal (status %d)", st);
	}
#endif
#ifdef SYS_epoll_wait
	{
		int ep = epoll_like_create();
		char ev[16];
		r = ep >= 0 ? syscall(SYS_epoll_wait, ep, ev, 1, 0) : -1;
		CHECK(r == 0, "epoll_wait on an empty set: %ld (%s)", r, strerror(errno));
		if (ep >= 0) close(ep);
	}
#endif
	{
		int pp[2];   /* a pipe takes O_ASYNC; a regular file has no fasync on Linux */
		CHECK(pipe(pp) == 0 && fcntl(pp[0], F_SETFL, O_ASYNC) == 0 && (fcntl(pp[0], F_GETFL) & O_ASYNC),
		      "O_ASYNC through F_SETFL on a pipe did not stick (%s)", strerror(errno));
		close(pp[0]); close(pp[1]);
	}
	(void)buf;
	unlink(l); unlink(s); unlink(f); rmdir(dir);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
