/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * A pidfd stands for one process: when that is gone and its pid is given to
 * another, every use of the pidfd says so (ESRCH, for waitid ECHILD), and it
 * stays readable. A child that waits to be reaped is still its own, an exec by a
 * thread leaves the process what it was, and CLONE_PIDFD names the child from
 * its first moment.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define P_PIDFD_ 3
#define SO_PASSPIDFD_ 76
#define SO_PEERPIDFD_ 77
#define SCM_PIDFD_ 4

static int bad;
#define FAIL(...) do { bad++; printf("FAIL " __VA_ARGS__); putchar('\n'); } while (0)

static int pidfd(pid_t p) { return (int)syscall(SYS_pidfd_open, p, 0); }
static long sig(int fd, int s) { return syscall(SYS_pidfd_send_signal, fd, s, NULL, 0); }
static int ready(int fd) { struct pollfd p = { .fd = fd, .events = POLLIN }; return poll(&p, 1, 0) == 1 && (p.revents & POLLIN); }

/* fdinfo's Pid: line; -2: there is none */
static int names(int fd)
{
	char path[64], line[128];
	int pid = -2;
	snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
	FILE *f = fopen(path, "r");
	while (f && fgets(line, sizeof line, f)) if (sscanf(line, "Pid: %d", &pid) == 1) break;
	if (f) fclose(f);
	return pid;
}

static void is(const char *what, long r, int want)
{
	int e = errno;
	if (r != -1 || e != want) FAIL("%s: %ld (%s), not %s", what, r, r == -1 ? strerror(e) : "no error", strerror(want));
}

static long wait_on(int fd, int opt)
{
	siginfo_t si;
	memset(&si, 0, sizeof si);
	long r = waitid(P_PIDFD_, fd, &si, WEXITED | opt);
	return r ? r : si.si_pid;
}

static void sleeper(void) { for (;;) pause(); }

static pid_t child(void)
{
	pid_t p = fork();
	if (!p) sleeper();
	return p;
}

static void end(pid_t p) { kill(p, SIGKILL); waitpid(p, NULL, 0); }

/* every use of fd, whose process is gone */
static void gone(int fd, const char *when)
{
	char b[80], *page = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	struct iovec v = { page, 4096 };
#define W(s) (snprintf(b, sizeof b, "%s, %s", s, when), b)
	is(W("pidfd_send_signal"), sig(fd, 0), ESRCH);
	is(W("waitid"), wait_on(fd, WNOHANG), ECHILD);
	is(W("pidfd_getfd"), syscall(SYS_pidfd_getfd, fd, 0, 0), ESRCH);
	is(W("setns"), setns(fd, CLONE_NEWUTS), ESRCH);
	is(W("process_madvise"), syscall(SYS_process_madvise, fd, &v, 1, MADV_COLD, 0), ESRCH);
	is(W("process_mrelease"), syscall(SYS_process_mrelease, fd, 0), ESRCH);
	if (!ready(fd)) FAIL("%s", W("poll: not readable"));
	if (names(fd) != -1) FAIL("%s: %d", W("fdinfo Pid"), names(fd));
	munmap(page, 4096);
}

/* a pidfd a socket gave: of a process that is gone, or none at all */
static void given(int fd, const char *what, int err)
{
	if (fd < 0) { if (err != ESRCH) FAIL("%s: %s", what, strerror(err)); return; }
	if (sig(fd, 0) != -1 || errno != ESRCH) FAIL("%s names the new process", what);
	close(fd);
}

static void reused(void)
{
	int s[2], l[2], on = 1;
	pid_t p = child();
	while (p > 0 && p < 400) { end(p); p = child(); }   /* the pids below 300 are not given again */
	end(p);
	/* the next one is a socket's peer as well */
	socketpair(AF_UNIX, SOCK_STREAM, 0, l);
	setsockopt(l[0], SOL_SOCKET, SO_PASSPIDFD_, &on, sizeof on);
	int back[2];
	pipe(back);
	p = fork();
	if (!p) {
		socketpair(AF_UNIX, SOCK_STREAM, 0, s);
		struct iovec v = { s, sizeof s };
		char cb[CMSG_SPACE(sizeof s)] = { 0 };
		struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
		struct cmsghdr *c = CMSG_FIRSTHDR(&m);
		c->cmsg_level = SOL_SOCKET; c->cmsg_type = SCM_RIGHTS; c->cmsg_len = CMSG_LEN(sizeof s);
		memcpy(CMSG_DATA(c), s, sizeof s);
		sendmsg(l[1], &m, 0);     /* the pair it made: it is the peer */
		write(back[1], "x", 1);
		sleeper();
	}
	char x, buf[64], cb[256];
	read(back[0], &x, 1);
	int fd = pidfd(p), peer = -1;
	if (fd < 0 || sig(fd, 0) || ready(fd) || names(fd) != p) FAIL("a living process: %s", strerror(errno));
	kill(p, SIGKILL);
	siginfo_t si;
	if (waitid(P_PID, p, &si, WEXITED | WNOWAIT)) FAIL("waitid WNOWAIT: %s", strerror(errno));
	if (sig(fd, 0)) FAIL("not reaped yet: signal: %s", strerror(errno));
	if (!ready(fd)) FAIL("not reaped yet: not readable");
	long w = wait_on(fd, 0);
	if (w != p) FAIL("waitid of the one not reaped: %ld", w);
	gone(fd, "reaped");
	pid_t q = 0;
	for (long i = 0; i < 5000000 && q != p; i++) {
		q = fork();
		if (!q) { if (getpid() == p) sleeper(); _exit(0); }
		if (q < 0) break;
		if (q != p) waitpid(q, NULL, 0);
	}
	if (q != p) { FAIL("pid %d was not given again", p); return; }
	gone(fd, "pid given again");
	int fresh = pidfd(q);
	if (fresh < 0 || sig(fresh, 0) || ready(fresh) || names(fresh) != q) FAIL("the new process: %s", strerror(errno));

	struct iovec v = { buf, sizeof buf };
	struct msghdr m = { .msg_iov = &v, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
	int got = 0;
	if (recvmsg(l[0], &m, 0) < 0) FAIL("recvmsg: %s", strerror(errno));
	for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
		int n;
		memcpy(&n, CMSG_DATA(c), sizeof n);
		if (c->cmsg_type == SCM_PIDFD_) { got = 1; given(n, "SCM_PIDFD", -n); }
		if (c->cmsg_type == SCM_RIGHTS) peer = n;
	}
	if (!got) FAIL("no SCM_PIDFD");
	int pf = -1;
	socklen_t len = sizeof pf;
	int r = getsockopt(peer, SOL_SOCKET, SO_PEERPIDFD_, &pf, &len);
	given(r ? -1 : pf, "SO_PEERPIDFD", errno);
	end(q);
	gone(fresh, "the new one reaped");
	printf("pid %d given again\n", p);
}

/* a thread that is not the leader replaces the program */
static void *other(void *arg) { execl("/proc/self/exe", "sleeper", (char *)0); return arg; }
static void exec_by_thread(void)
{
	int r[2];
	char x;
	pipe(r);
	pid_t p = fork();
	if (!p) {
		pthread_t t;
		dup2(r[1], 9);
		pthread_create(&t, NULL, other, NULL);
		sleeper();
	}
	int fd = pidfd(p);
	close(r[1]);
	if (read(r[0], &x, 1) != 1) FAIL("no exec");
	if (sig(fd, 0) || ready(fd) || names(fd) != p) FAIL("exec by a thread: %s, readable %d, Pid %d of %d", strerror(errno), ready(fd), names(fd), p);
	if (sig(fd, SIGKILL)) FAIL("exec by a thread: kill: %s", strerror(errno));
	long w = wait_on(fd, 0);
	if (w != p) FAIL("exec by a thread: waitid %ld: %s", w, strerror(errno));
	gone(fd, "after an exec by a thread");
}

/* CLONE_PIDFD of children that are over at once, and nobody waits for */
static char stack[65536] __attribute__((aligned(16)));
static int fd_seen, pid_seen, fd_made;
static int look(void *arg) { (void)arg; fd_seen = names(fd_made); pid_seen = getpid(); return 0; }
static void cloned(void)
{
	signal(SIGCHLD, SIG_IGN);
	int wrong = 0;
	for (int i = 0; i < 200; i++) {
		pid_t p = clone(look, stack + sizeof stack, CLONE_VM | CLONE_VFORK | CLONE_FILES | CLONE_PIDFD | SIGCHLD, NULL, &fd_made);
		if (p < 0) { FAIL("clone: %s", strerror(errno)); break; }
		if (fd_seen != pid_seen) wrong |= 1;
		/* it has let go of the memory; its end and the reaping follow */
		struct pollfd w = { .fd = fd_made, .events = POLLIN };
		poll(&w, 1, 2000);
		long r = 0;
		for (int k = 0; k < 1000 && !(r = sig(fd_made, 0)); k++) usleep(1000);
		if (r != -1 || errno != ESRCH) wrong |= 2;
		if (!ready(fd_made) || names(fd_made) != -1) wrong |= 4;
		close(fd_made);
	}
	if (wrong) FAIL("CLONE_PIDFD: %x (1: the child does not find itself, 2: signal, 4: poll or Pid)", wrong);
	signal(SIGCHLD, SIG_DFL);
}

/* another thread puts a file of its own on the number the new pidfd has */
static int plain, number, lost;
static volatile int over;
static void *renumber(void *arg)
{
	while (!over) {
		int put = dup2(plain, number) == number;   /* refused while the number is being given out */
		for (volatile int i = 0; i < 50; i++) ;
		if (put && fcntl(number, F_GETFD) < 0) lost++;
		close(number);
		for (volatile int i = 0; i < 200; i++) ;
	}
	return arg;
}
static void number_taken(void)
{
	char name[] = "/tmp/pidfdsameXXXXXX", b[4] = "";
	struct stat was, st;
	pthread_t t;
	plain = mkstemp(name);
	if (plain < 0 || write(plain, "abc", 3) != 3 || fstat(plain, &was)) { FAIL("%s: %s", name, strerror(errno)); return; }
	number = dup(plain);
	close(number);
	pthread_create(&t, NULL, renumber, NULL);
	int wrong = 0;
	for (int i = 0; i < 20000 && !wrong; i++) {
		int fd = -1;
		/* every other one fails after its pidfd is made: nowhere to store the number */
		long p = syscall(SYS_clone, CLONE_PIDFD | SIGCHLD, 0, i & 1 ? (int *)8 : &fd, 0, 0);
		if (!p) _exit(0);
		if (p > 0) waitpid(p, NULL, 0);
		if (i & 1 ? p != -1 || errno != EFAULT : p < 0) { FAIL("clone %d: %ld (%s)", i, p, strerror(errno)); break; }
		if (fd >= 0 && fd != number) close(fd);   /* the other thread closes that one */
		wrong = fstat(plain, &st) || st.st_ino != was.st_ino || st.st_mode != was.st_mode;
	}
	over = 1;
	pthread_join(t, NULL);
	if (wrong) FAIL("a plain file became another when a pidfd had its number");
	else if (pread(plain, b, 3, 0) != 3 || strcmp(b, "abc")) FAIL("the plain file reads %s", b);
	close(number);
	if (lost) FAIL("the plain file's number was closed %d times", lost);
	close(plain);
	unlink(name);
}

int main(int argc, char **argv)
{
	if (argc > 0 && !strcmp(argv[0], "sleeper")) { write(9, "x", 1); sleeper(); }
	setvbuf(stdout, NULL, _IOLBF, 0);
	exec_by_thread();
	cloned();
	number_taken();
	reused();
	puts(bad ? "pidfdsame FAIL" : "pidfdsame OK");
	return !!bad;
}
