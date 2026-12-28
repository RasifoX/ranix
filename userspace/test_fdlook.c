/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Descriptors looked up by some threads while others close them, give their numbers
 * to other files (dup2, open), grow the table, copy it (fork), share it (clone with
 * CLONE_FILES), leave it (unshare), close it by the range, replace the program (exec
 * in a child), and send them away (SCM_RIGHTS). A look up must give the file that had
 * the number at some moment of the call, or EBADF: every file here is a memfd of 8
 * bytes that names its kind, and a number is only ever given files of its own kind.
 * Each part runs for about a second. Prints "OK fdlook" or what was wrong.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define N 8          /* numbers BASE..BASE+N-1, each with files of its own kind */
#define BASE 40
static int src[N];   /* where a file of each kind is always open */
static volatile int stop, bad;
static volatile long looks, hits;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

static int new_file(int kind)
{
	uint64_t v = 0x1000 + kind;
	int fd = memfd_create("k", MFD_CLOEXEC);
	if (fd >= 0 && pwrite(fd, &v, 8, 0) != 8) { close(fd); fd = -1; }
	return fd;
}

static void wrong(const char *what, long a, long b)
{
	if (__atomic_add_fetch(&bad, 1, __ATOMIC_SEQ_CST) < 5) printf("FAIL fdlook: %s %ld %ld errno %d\n", what, a, b, errno);
}

static void *reader(void *arg)
{
	unsigned r = (unsigned)(uintptr_t)arg * 7919 + 1;
	long l = 0, h = 0;
	while (!stop) {
		int k = (r = r * 1103515245 + 12345) >> 16 & (N - 1);
		uint64_t v = 0;
		ssize_t n = pread(BASE + k, &v, 8, 0);
		l++;
		if (n == 8 && v == 0x1000u + k) h++;
		else if (n >= 0 || errno != EBADF) wrong("a number gave another file", k, n < 0 ? n : (long)v);
	}
	__atomic_add_fetch(&looks, l, __ATOMIC_SEQ_CST);
	__atomic_add_fetch(&hits, h, __ATOMIC_SEQ_CST);
	return NULL;
}

/* ── what the other side does, one round ── */
static void do_close(int i)  { int k = i % N; close(BASE + k); dup2(src[k], BASE + k); }
static void do_fresh(int i)  /* the last hold goes with the close: the file ends under the readers */
{
	int k = i % N, fd = new_file(k);
	if (fd < 0) return;
	dup2(fd, BASE + k);
	close(fd);
	if (i & 1) close(BASE + k);
}
static void do_grow(int i)
{
	static int top = 64;
	do_close(i);
	int fd = fcntl(src[0], F_DUPFD, top);
	if (fd >= 0) close(fd);
	top = top < 60000 ? top * 2 : 64;
}
static void do_fork(int i)
{
	do_close(i);
	pid_t p = fork();
	if (!p) {   /* the copy: whole, and its own */
		for (int k = 0; k < N; k++) {
			uint64_t v = 0;
			if (pread(BASE + k, &v, 8, 0) != 8 || v != 0x1000u + k) _exit(1);
			close(BASE + k);
		}
		_exit(0);
	}
	int st = 0;
	if (p > 0 && (waitpid(p, &st, 0) != p || st)) wrong("the copy of a fork", st, 0);
}
static int sharer(void *arg) { (void)arg; for (int i = 0; i < 20; i++) do_close(i); return 0; }
static void do_share(int i)
{
	static char stack[65536] __attribute__((aligned(16)));
	(void)i;
	pid_t p = clone(sharer, stack + sizeof stack, CLONE_FILES | CLONE_VM | SIGCHLD, NULL);
	if (p > 0) waitpid(p, NULL, 0);
}
static void *leaver(void *arg)
{
	(void)arg;
	if (syscall(SYS_unshare, CLONE_FILES)) { wrong("unshare", 0, 0); return NULL; }
	for (int k = 0; k < N; k++) close(BASE + k);
	return NULL;
}
static void do_unshare(int i)
{
	pthread_t t;
	do_close(i);
	if (!pthread_create(&t, NULL, leaver, NULL)) pthread_join(t, NULL);
}
static void do_range(int i)
{
	(void)i;
	syscall(SYS_close_range, BASE, BASE + N - 1, 0);
	for (int k = 0; k < N; k++) dup2(src[k], BASE + k);
}
static void do_exec(int i)
{
	do_close(i);
	pid_t p = fork();
	if (!p) { execl("/proc/self/exe", "x", "child", (char *)0); _exit(2); }
	int st = 0;
	if (p > 0 && (waitpid(p, &st, 0) != p || st)) wrong("exec", st, 0);
}
static int sv[2];
static void do_send(int i)
{
	int k = i % N, fd = new_file(k), got = -1;
	if (fd < 0) return;
	char c = 'x', cb[CMSG_SPACE(sizeof(int))] = { 0 };
	struct iovec io = { &c, 1 };
	struct msghdr m = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
	struct cmsghdr *h = CMSG_FIRSTHDR(&m);
	h->cmsg_level = SOL_SOCKET; h->cmsg_type = SCM_RIGHTS; h->cmsg_len = CMSG_LEN(sizeof(int));
	memcpy(CMSG_DATA(h), &fd, sizeof fd);
	if (sendmsg(sv[0], &m, 0) != 1) wrong("sendmsg", 0, 0);
	close(fd);                       /* in flight only */
	m.msg_controllen = sizeof cb;
	if (recvmsg(sv[1], &m, 0) != 1 || !(h = CMSG_FIRSTHDR(&m))) { wrong("recvmsg", 0, 0); return; }
	memcpy(&got, CMSG_DATA(h), sizeof got);
	dup2(got, BASE + k);
	close(got);
}
/* F_SETFD of one number against the opens and closes of others: no mark may be lost */
static void do_flag(int i)
{
	int fd = BASE + N + 1 + i % 3;
	do_close(i);
	dup2(src[0], fd);
	fcntl(fd, F_SETFD, FD_CLOEXEC);
	for (int k = 0; k < 3; k++) { dup2(src[k], BASE + k); if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) wrong("a lost close-on-exec mark", fd, k); }
	close(fd);
}

static void part(const char *name, void (*fn)(int), double secs)
{
	pthread_t t[3];
	long n = 0;
	looks = hits = stop = 0;
	for (int k = 0; k < N; k++) dup2(src[k], BASE + k);
	for (int i = 0; i < 3; i++) pthread_create(&t[i], NULL, reader, (void *)(uintptr_t)(i + 1));
	for (double end = now() + secs; now() < end;) for (int i = 0; i < 16; i++) fn((int)n++);
	stop = 1;
	for (int i = 0; i < 3; i++) pthread_join(t[i], NULL);
	printf("fdlook %s: %ld rounds, %ld looks, %ld found\n", name, n, looks, hits);
	if (!looks || !hits) wrong("nobody looked", looks, hits);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "child")) {
		for (int fd = 3; fd < 300; fd++) if (fcntl(fd, F_GETFD) != -1 && (fd < BASE || fd >= BASE + N)) return 1;
		return 0;
	}
	setvbuf(stdout, NULL, _IONBF, 0);
	struct rlimit rl = { 65536, 65536 };
	setrlimit(RLIMIT_NOFILE, &rl);
	for (int fd = 3; fd < 300; fd++) close(fd);
	for (int k = 0; k < N; k++) if ((src[k] = new_file(k)) < 0) { perror("memfd_create"); return 1; }
	if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv)) { perror("socketpair"); return 1; }
	part("close", do_close, 1);
	part("last close", do_fresh, 2);
	part("grow", do_grow, 1);
	part("fork", do_fork, 1);
	part("CLONE_FILES", do_share, 1);
	part("unshare", do_unshare, 1);
	part("close_range", do_range, 1);
	part("exec", do_exec, 1);
	part("SCM_RIGHTS", do_send, 1);
	part("FD_CLOEXEC", do_flag, 1);
	if (bad) { printf("FAIL fdlook: %d\n", bad); return 1; }
	printf("OK fdlook\n");
	return 0;
}
