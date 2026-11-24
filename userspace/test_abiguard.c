// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Every call that fills a struct for the caller fills that struct and not a
 * byte after it, with this arch's own layout of it (libc's sizeof). A struct
 * kept with 64-bit Linux's layout on a 32-bit arch writes past the caller's
 * (struct ifreq did: 8 bytes onto udhcpd's saved registers on the modem).
 * Each call gets a buffer of the struct's size followed by a guard; a few
 * values are read back as they were set (a 32-bit libc's SO_RCVTIMEO went in
 * as two longs and came back as half a 64-bit field). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/times.h>
#include <sys/timex.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <netinet/in.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define GUARD 32
static unsigned char buf[4096 + GUARD];
static int bad;

static void *arm(size_t n)
{
	memset(buf, 0xa5, n + GUARD);
	return buf;
}

static void check(const char *what, size_t n, long r)
{
	if (r < 0) { printf("FAIL %s: %s\n", what, strerror(errno)); bad = 1; return; }
	for (int g = 0; g < GUARD; g++)
		if (buf[n + g] != 0xa5) { printf("FAIL %s wrote past its %zu-byte struct\n", what, n); bad = 1; return; }
}

#define T(what, type, call) do { type *p = arm(sizeof(type)); (void)p; check(what, sizeof(type), (long)(call)); } while (0)

int main(void)
{
	int s = socket(AF_INET, SOCK_DGRAM, 0);
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	bind(s, (struct sockaddr *)&a, sizeof a);

	T("stat", struct stat, stat("/", p));
	T("fstat", struct stat, fstat(0, p));
	T("lstat", struct stat, lstat("/", p));
	T("statfs", struct statfs, statfs("/", p));
	T("fstatfs", struct statfs, fstatfs(0, p));
	T("sysinfo", struct sysinfo, sysinfo(p));
	T("uname", struct utsname, uname(p));
	T("getrusage", struct rusage, getrusage(RUSAGE_SELF, p));
	T("times", struct tms, times(p));
	T("clock_gettime", struct timespec, clock_gettime(CLOCK_MONOTONIC, p));
	T("clock_getres", struct timespec, clock_getres(CLOCK_MONOTONIC, p));
	T("gettimeofday", struct timeval, gettimeofday(p, NULL));
	T("getitimer", struct itimerval, getitimer(ITIMER_REAL, p));
	T("getrlimit", struct rlimit, getrlimit(RLIMIT_NOFILE, p));
	T("prlimit", struct rlimit, prlimit(0, RLIMIT_NOFILE, NULL, p));
	T("sched_getparam", struct sched_param, syscall(SYS_sched_getparam, 0, p));   /* musl stubs it */
	T("sched_rr_get_interval", struct timespec, sched_rr_get_interval(0, p));
	T("sigaction", struct sigaction, sigaction(SIGUSR1, NULL, p));
	T("sigprocmask", sigset_t, sigprocmask(SIG_BLOCK, NULL, p));
	T("sigpending", sigset_t, sigpending(p));
	T("adjtimex", struct timex, (p->modes = 0, adjtimex(p)));
	T("getsockname", struct sockaddr_in, ({ socklen_t l = sizeof(struct sockaddr_in); getsockname(s, (struct sockaddr *)p, &l); }));
	T("SO_RCVTIMEO", struct timeval, ({ socklen_t l = sizeof(struct timeval); getsockopt(s, SOL_SOCKET, SO_RCVTIMEO, p, &l); }));
	T("SO_LINGER", struct linger, ({ socklen_t l = sizeof(struct linger); getsockopt(s, SOL_SOCKET, SO_LINGER, p, &l); }));
	int fd = open("/dev/tty", O_RDWR | O_NOCTTY);
	if (fd < 0) fd = open("/dev/console", O_RDWR | O_NOCTTY);
	if (fd >= 0 && isatty(fd)) {
		T("TCGETS", struct termios, tcgetattr(fd, p));
		T("TIOCGWINSZ", struct winsize, ioctl(fd, TIOCGWINSZ, p));
	}
	struct statfs sf;
	if (statfs("/", &sf) == 0 && (sf.f_bsize <= 0 || sf.f_namelen <= 0 || sf.f_blocks < sf.f_bfree))
		{ printf("FAIL statfs values: bsize %ld namelen %ld blocks %llu bfree %llu\n", (long)sf.f_bsize,
		         (long)sf.f_namelen, (unsigned long long)sf.f_blocks, (unsigned long long)sf.f_bfree); bad = 1; }
	struct timeval tv = { 2, 500000 }, tg = {0, 0};
	socklen_t l = sizeof tg;
	if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv)) { printf("FAIL set SO_RCVTIMEO: %s\n", strerror(errno)); bad = 1; }
	else if (getsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tg, &l) || tg.tv_sec != 2 || tg.tv_usec < 490000 || tg.tv_usec > 510000)
		{ printf("FAIL SO_RCVTIMEO read back %lld.%06lld, set 2.500000\n", (long long)tg.tv_sec, (long long)tg.tv_usec); bad = 1; }
	struct linger lg = { 1, 7 }, lr = {0, 0};
	l = sizeof lr;
	if (setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof lg) || getsockopt(s, SOL_SOCKET, SO_LINGER, &lr, &l) ||
	    lr.l_onoff != 1 || lr.l_linger != 7)
		{ printf("FAIL SO_LINGER read back %d/%d, set 1/7\n", lr.l_onoff, lr.l_linger); bad = 1; }
	if (bad) return 1;
	puts("OK");
	return 0;
}
