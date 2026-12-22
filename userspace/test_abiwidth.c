/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel reads and writes a structure of the ABI's size and not a byte more:
 * each one stands at the end of a page with nothing mapped behind it. On a CPU
 * with 4-byte longs a kernel that took them for 8 answers EFAULT here, or
 * overwrites what a program keeps next to the structure. The raw calls, as C
 * libraries go around the older ones. What the kernel fills in must reach the
 * structure's last long. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define L sizeof(long)
#define IS32 (sizeof(long) == 4)

static int fails;
static unsigned char *page[4];   /* four pages, each with a hole behind it */

/* n bytes at the end of page i, filled with a pattern */
static void *at(int i, size_t n)
{
	memset(page[i], 0xa5, 4096);
	return page[i] + 4096 - n;
}
static void *zero(int i, size_t n) { return memset(at(i, n), 0, n); }
static int untouched(int i) { long v; memcpy(&v, page[i] + 4096 - L, L); return v == (long)0xa5a5a5a5a5a5a5a5ULL; }

static void result(const char *name, long r, int out)
{
	int e = errno;
	if (r == -1 && e == ENOSYS) printf("note: no %s\n", name);
	else if (r < 0) { printf("FAIL: %s: %s\n", name, strerror(e)); fails++; }
	else if (out >= 0 && untouched(out)) { printf("FAIL: %s: the structure's last long was not written\n", name); fails++; }
}
/* the call must work, and (out >= 0) write to the end of page out */
#define T(name, out, call) do { errno = 0; long r_ = (call); result(name, r_, out); } while (0)

/* the calls with times of one long each: what musl names after their width */
#ifdef SYS_clock_gettime32
#define NR_clock_gettime SYS_clock_gettime32
#define NR_clock_getres  SYS_clock_getres_time32
#define NR_clock_nanosleep SYS_clock_nanosleep_time32
#define NR_gettimeofday  SYS_gettimeofday_time32
#define NR_timer_settime SYS_timer_settime32
#define NR_timer_gettime SYS_timer_gettime32
#define NR_timerfd_settime SYS_timerfd_settime32
#define NR_timerfd_gettime SYS_timerfd_gettime32
#else
#define NR_clock_gettime SYS_clock_gettime
#define NR_clock_getres  SYS_clock_getres
#define NR_clock_nanosleep SYS_clock_nanosleep
#define NR_gettimeofday  SYS_gettimeofday
#define NR_timer_settime SYS_timer_settime
#define NR_timer_gettime SYS_timer_gettime
#define NR_timerfd_settime SYS_timerfd_settime
#define NR_timerfd_gettime SYS_timerfd_gettime
#endif
#ifdef SYS_ugetrlimit
#define NR_getrlimit SYS_ugetrlimit
#elif defined(SYS_getrlimit)
#define NR_getrlimit SYS_getrlimit
#endif
#ifdef SYS_fcntl64
#define NR_fcntl SYS_fcntl64
#else
#define NR_fcntl SYS_fcntl
#endif

static void t_limits(void)
{
#ifdef NR_getrlimit   /* the youngest ABIs have prlimit64 only */
	unsigned long *r = at(0, 2 * L);
	T("getrlimit", 0, syscall(NR_getrlimit, RLIMIT_NOFILE, r));
	unsigned long cur = r[0], max = r[1];
	if (cur < 3 || cur > max) { printf("FAIL: getrlimit: %lu of %lu files\n", cur, max); fails++; }
	unsigned long *w = at(1, 2 * L);
	w[0] = cur - 1; w[1] = max;
	T("setrlimit", -1, syscall(SYS_setrlimit, RLIMIT_NOFILE, w));
	uint64_t *p = at(2, 16);
	T("prlimit64", 2, syscall(SYS_prlimit64, 0, RLIMIT_NOFILE, NULL, p));
	if (p[0] != cur - 1 || p[1] != max) { printf("FAIL: setrlimit set %llu of %llu, not %lu of %lu\n", (unsigned long long)p[0], (unsigned long long)p[1], cur - 1, max); fails++; }
	/* no limit is all ones in either form */
	p[0] = p[1] = ~0ULL;
	T("prlimit64, no limit", -1, syscall(SYS_prlimit64, 0, RLIMIT_DATA, p, NULL));
	r = at(0, 2 * L);
	syscall(NR_getrlimit, RLIMIT_DATA, r);
#ifndef __mips__   /* 0x7fffffff there */
	if (r[0] != ~0UL || r[1] != ~0UL) { printf("FAIL: getrlimit: no limit reads %lx, %lx\n", r[0], r[1]); fails++; }
#endif
	syscall(SYS_setrlimit, RLIMIT_DATA, r);
	syscall(SYS_prlimit64, 0, RLIMIT_DATA, NULL, p);
	if (p[0] != ~0ULL || p[1] != ~0ULL) { printf("FAIL: setrlimit: no limit became %llx, %llx\n", (unsigned long long)p[0], (unsigned long long)p[1]); fails++; }
#endif
}

static pid_t child(void)
{
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) _exit(3);
	return c;
}

static void t_usage(void)
{
	T("getrusage", 0, syscall(SYS_getrusage, 0, at(0, 18 * L)));
	int *st = at(1, 4);
	pid_t c = child();
	T("wait4", 0, syscall(SYS_wait4, c, st, 0, at(0, 18 * L)));
	if (*st != 0x300) { printf("FAIL: wait4: status %x\n", *st); fails++; }
	c = child();
	T("waitid", 0, syscall(SYS_waitid, P_PID, c, at(1, 128), WEXITED, at(0, 18 * L)));
	T("times", 0, syscall(SYS_times, at(0, 4 * L)));
	T("sysinfo", -1, syscall(SYS_sysinfo, at(0, IS32 ? 64 : 112)));
	T("uname", -1, syscall(SYS_uname, at(0, 390)));
}

static void t_clocks(void)
{
	T("clock_gettime", 0, syscall(NR_clock_gettime, 1, at(0, 2 * L)));
	T("clock_getres", 0, syscall(NR_clock_getres, 1, at(0, 2 * L)));
	T("gettimeofday", 0, syscall(NR_gettimeofday, at(0, 2 * L), at(1, 8)));
	T("nanosleep", -1, syscall(SYS_nanosleep, zero(0, 2 * L), NULL));
	T("clock_nanosleep", -1, syscall(NR_clock_nanosleep, 1, 0, zero(0, 2 * L), NULL));
	T("setitimer", 1, syscall(SYS_setitimer, 0, zero(0, 4 * L), at(1, 4 * L)));
	T("getitimer", 0, syscall(SYS_getitimer, 0, at(0, 4 * L)));
	T("sched_rr_get_interval", 0, syscall(SYS_sched_rr_get_interval, 0, at(0, 2 * L)));
	int32_t *ev = zero(0, 64);
	int *id = at(1, 4);
	((int32_t *)ev)[L / 4 + 1] = 1;   /* sigev_notify SIGEV_NONE */
	T("timer_create", -1, syscall(SYS_timer_create, 1, ev, id));
	int tid = *id;
	T("timer_settime", 1, syscall(NR_timer_settime, tid, 0, zero(0, 4 * L), at(1, 4 * L)));
	T("timer_gettime", 0, syscall(NR_timer_gettime, tid, at(0, 4 * L)));
	syscall(SYS_timer_delete, tid);
	int fd = (int)syscall(SYS_timerfd_create, 1, 0);
	T("timerfd_settime", 1, syscall(NR_timerfd_settime, fd, 0, zero(0, 4 * L), at(1, 4 * L)));
	T("timerfd_gettime", 0, syscall(NR_timerfd_gettime, fd, at(0, 4 * L)));
	close(fd);
	T("adjtimex", -1, syscall(SYS_adjtimex, zero(0, IS32 ? 128 : 208)));
#ifdef SYS_clock_gettime64
	T("clock_gettime64", 0, syscall(SYS_clock_gettime64, 1, at(0, 16)));
	T("clock_getres_time64", 0, syscall(SYS_clock_getres_time64, 1, at(0, 16)));
	T("clock_nanosleep_time64", -1, syscall(SYS_clock_nanosleep_time64, 1, 0, zero(0, 16), NULL));
#endif
}

static void t_signals(void)
{
	size_t act = IS32 ? 20 : 32;
	T("rt_sigaction", -1, syscall(SYS_rt_sigaction, SIGUSR1, zero(0, act), at(1, act), 8));
	T("rt_sigprocmask", 1, syscall(SYS_rt_sigprocmask, SIG_BLOCK, zero(0, 8), at(1, 8), 8));
	T("rt_sigpending", 0, syscall(SYS_rt_sigpending, at(0, 8), 8));
	T("sigaltstack", 0, syscall(SYS_sigaltstack, NULL, at(0, 3 * L)));
	stack_t *ss = memcpy(zero(1, 3 * L), page[0] + 4096 - 3 * L, 3 * L);
	T("sigaltstack, set", -1, syscall(SYS_sigaltstack, ss, NULL));
	uint64_t *set = zero(0, 8);
	*set = 1ULL << (SIGUSR2 - 1);
	syscall(SYS_rt_sigprocmask, SIG_BLOCK, set, NULL, 8);
	kill(getpid(), SIGUSR2);
	T("rt_sigtimedwait", -1, syscall(SYS_rt_sigtimedwait, set, at(1, 128), zero(2, 2 * L), 8));
}

static void t_waits(void)
{
	int fd[2];
	if (pipe(fd) || write(fd[1], "x", 1) != 1) { printf("FAIL: pipe\n"); fails++; return; }
	unsigned long *s = zero(0, L);
	s[0] = 1UL << fd[0];
	unsigned long mask[2] = { 0, 8 };
#ifdef SYS__newselect
	T("select", -1, syscall(SYS__newselect, fd[0] + 1, s, NULL, NULL, zero(1, 2 * L)));
#elif defined(SYS_select)
	T("select", -1, syscall(SYS_select, fd[0] + 1, s, NULL, NULL, zero(1, 2 * L)));
#endif
	T("pselect6", -1, syscall(SYS_pselect6, fd[0] + 1, s, NULL, NULL, zero(1, 2 * L), memcpy(at(2, 2 * L), mask, 2 * L)));
	struct pollfd *p = at(0, 8);
	p->fd = fd[0]; p->events = POLLIN; p->revents = 0;
	T("ppoll", -1, syscall(SYS_ppoll, p, 1, zero(1, 2 * L), NULL, 8));
	int ep = epoll_create1(0);
	struct epoll_event *e = zero(0, sizeof *e);
	e->events = EPOLLIN;
	T("epoll_ctl", -1, syscall(SYS_epoll_ctl, ep, EPOLL_CTL_ADD, fd[0], e));
	T("epoll_pwait", -1, syscall(SYS_epoll_pwait, ep, at(0, sizeof *e), 1, 0, NULL, 8));
	int *w = zero(0, 4);
	*w = 1;
	errno = 0;
	if (syscall(SYS_futex, w, 0 /* WAIT */, 1, zero(1, 2 * L), NULL, 0) != -1 || errno != ETIMEDOUT) { printf("FAIL: futex: %s\n", strerror(errno)); fails++; }
	close(ep); close(fd[0]); close(fd[1]);
}

static void t_files(void)
{
	char name[] = "/tmp/abiwidth.XXXXXX";
	int fd = mkstemp(name), p[2];
	if (fd < 0 || ftruncate(fd, 100) || pipe(p)) { printf("FAIL: %s: %s\n", name, strerror(errno)); fails++; return; }
	T("fcntl(F_GETLK)", -1, syscall(NR_fcntl, fd, 5, zero(0, IS32 ? 16 : 32)));
#ifdef SYS_fcntl64
#if defined(__arm__) || defined(__mips__)   /* 8-byte numbers on 8-byte addresses */
	T("fcntl(F_GETLK64)", -1, syscall(SYS_fcntl64, fd, 12, zero(0, 32)));
#else
	T("fcntl(F_GETLK64)", -1, syscall(SYS_fcntl64, fd, 12, zero(0, 24)));
#endif
#endif
	T("sendfile", -1, syscall(SYS_sendfile, p[1], fd, zero(0, L), 4));
#ifdef SYS_sendfile64
	T("sendfile64", -1, syscall(SYS_sendfile64, p[1], fd, zero(0, 8), 4));
#endif
	T("splice", -1, syscall(SYS_splice, fd, zero(0, 8), p[1], NULL, 4, 0));
	T("utimensat", -1, syscall(SYS_utimensat, AT_FDCWD, name, zero(0, 4 * L), 0));
#if defined(__arm__)
	T("statfs", -1, syscall(SYS_statfs, "/", at(0, 64)));
	T("statfs64", -1, syscall(SYS_statfs64, "/", 84, at(0, 84)));
	T("fstat64", 0, syscall(SYS_fstat64, fd, at(0, 104)));
#elif !defined(__mips__)
	T("statfs", -1, syscall(SYS_statfs, "/", at(0, 120)));
#endif
	T("statx", -1, syscall(SYS_statx, fd, "", AT_EMPTY_PATH, 0x7ff, at(0, 256)));
	unlink(name);
	close(fd); close(p[0]); close(p[1]);
}

/* queues and sockets: a message's type and a queue's attributes are longs */
static void t_queues(void)
{
#ifdef SYS_msgget
	int q = (int)syscall(SYS_msgget, 0, 0600), stat = 2 | (IS32 ? 0x100 : 0);   /* IPC_STAT, in the newer layout */
	long *m = at(0, L + 4);
	m[0] = 1;
	memset(m + 1, 1, 4);
	T("msgsnd", -1, syscall(SYS_msgsnd, q, m, 4, 0));
	T("msgctl", -1, syscall(SYS_msgctl, q, stat, at(0, IS32 ? 88 : 120)));
	T("msgrcv", 1, syscall(SYS_msgrcv, q, at(1, L + 4), 4, 0, 0));
	syscall(SYS_msgctl, q, 0, NULL);
	q = (int)syscall(SYS_semget, 0, 1, 0600);
	T("semctl", -1, syscall(SYS_semctl, q, 0, stat, at(0, IS32 ? 64 : sizeof(long) * 13)));
	syscall(SYS_semctl, q, 0, 0, 0);
	q = (int)syscall(SYS_shmget, 0, 4096, 0600);
	T("shmctl", -1, syscall(SYS_shmctl, q, stat, at(0, IS32 ? 84 : 112)));
	syscall(SYS_shmctl, q, 0, NULL);
#endif
	long *a = zero(0, 8 * L);
	a[1] = 2; a[2] = 8;   /* mq_maxmsg, mq_msgsize */
	int mq = (int)syscall(SYS_mq_open, "abiwidth", O_RDWR | O_CREAT, 0600, a);
	T("mq_open", -1, mq);
	T("mq_getsetattr", 1, syscall(SYS_mq_getsetattr, mq, NULL, at(1, 8 * L)));
	syscall(SYS_mq_unlink, "abiwidth"); close(mq);
	int sv[2];
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { printf("FAIL: socketpair\n"); fails++; return; }
	int *n = at(1, 4);
#ifndef __mips__
	*n = (int)(2 * L);
	T("getsockopt(SO_RCVTIMEO)", 0, syscall(SYS_getsockopt, sv[0], SOL_SOCKET, 20, at(0, 2 * L), n));
	if (*n != (int)(2 * L)) { printf("FAIL: SO_RCVTIMEO: %d bytes\n", *n); fails++; }
	T("setsockopt(SO_RCVTIMEO)", -1, syscall(SYS_setsockopt, sv[0], SOL_SOCKET, 20, zero(0, 2 * L), 2 * L));
#endif
	*n = 8;
	T("getsockopt(SO_LINGER)", 0, syscall(SYS_getsockopt, sv[0], SOL_SOCKET, SO_LINGER, at(0, 8), n));
	T("get_robust_list", 1, syscall(SYS_get_robust_list, 0, at(0, L), at(1, L)));
	close(sv[0]); close(sv[1]);
}

/* io_uring's registered buffers are struct iovec: a pointer and a size */
static void t_uring(void)
{
#ifdef SYS_io_uring_register
	int ring = (int)syscall(SYS_io_uring_setup, 4, zero(0, 120));
	if (ring < 0) { printf("note: no io_uring\n"); return; }
	long *v = at(1, 4 * L);
	v[0] = (long)page[2]; v[1] = 512;
	v[2] = (long)page[3]; v[3] = 4096;
	T("io_uring_register(BUFFERS)", -1, syscall(SYS_io_uring_register, ring, 0, v, 2));
	T("io_uring_register(UNREGISTER_BUFFERS)", -1, syscall(SYS_io_uring_register, ring, 1, NULL, 0));
	close(ring);
#endif
}

int main(void)
{
	char *m = mmap(NULL, 8 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED) { printf("FAIL mmap\n"); return 1; }
	for (int i = 0; i < 4; i++) { page[i] = (unsigned char *)m + (size_t)(2 * i) * 4096; munmap(page[i] + 4096, 4096); }
	t_limits();
	t_usage();
	t_clocks();
#ifndef __mips__   /* signal sets of 16 bytes there */
	t_signals();
#endif
	t_waits();
	t_files();
	t_queues();
	t_uring();
	printf(fails ? "FAIL %d\n" : "OK\n", fails);
	return fails != 0;
}
