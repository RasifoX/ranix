// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* recvmmsg waits for all vlen messages, MSG_WAITFORONE for the first only, and
 * its timeout is checked (EFAULT, EINVAL), looked at after each message and
 * left with the time that remains. Ranix ignored it and never waited past the
 * first message (LTP recvmmsg01). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
struct kts { long long sec, nsec; };   /* the kernel's 64-bit timespec */

static int sv[2];
static char b[4][16];
static struct iovec v[4];
static struct mmsghdr m[4];

static long rmm(int fd, struct mmsghdr *mm, unsigned n, int fl, void *ts)
{
	return syscall(SYS_recvmmsg, fd, mm, n, fl, ts);
}

static long ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* n messages, one every gap ms, from a child */
static pid_t sender(int n, int gap)
{
	pid_t p = fork();
	if (!p) {
		for (int i = 0; i < n; i++) {
			usleep((unsigned)gap * 1000);
			if (send(sv[1], "hello", 5, 0) != 5) _exit(1);
		}
		_exit(0);
	}
	return p;
}

int main(void)
{
	alarm(20);
	if (socketpair(AF_UNIX, SOCK_DGRAM, 0, sv)) FAIL("socketpair");
	for (int i = 0; i < 4; i++) {
		v[i] = (struct iovec){ b[i], sizeof b[i] };
		m[i].msg_hdr.msg_iov = &v[i];
		m[i].msg_hdr.msg_iovlen = 1;
	}
	struct kts t = { -1, 0 };
	if (rmm(sv[0], m, 4, 0, &t) != -1 || errno != EINVAL) FAIL("negative seconds: errno %d", errno);
	t = (struct kts){ 1, 1000000001 };
	if (rmm(sv[0], m, 4, 0, &t) != -1 || errno != EINVAL) FAIL("nanoseconds too many: errno %d", errno);
	if (rmm(sv[0], m, 4, 0, (void *)-1L) != -1 || errno != EFAULT) FAIL("bad timeout address: errno %d", errno);
	t = (struct kts){ 1, 0 };
	if (rmm(-1, m, 4, 0, &t) != -1 || errno != EBADF) FAIL("bad fd: errno %d", errno);
	if (rmm(1, m, 4, 0, &t) != -1 || errno != ENOTSOCK) FAIL("not a socket: errno %d", errno);

	/* all of them, waited for */
	pid_t p = sender(3, 30);
	long r = rmm(sv[0], m, 3, 0, NULL);
	waitpid(p, NULL, 0);
	if (r != 3 || m[2].msg_len != 5) FAIL("three, one at a time: %ld errno %d", r, errno);
	/* the first only */
	p = sender(2, 30);
	r = rmm(sv[0], m, 4, MSG_WAITFORONE, NULL);
	waitpid(p, NULL, 0);
	if (r != 1) FAIL("MSG_WAITFORONE: %ld errno %d, want 1", r, errno);
	recv(sv[0], b[0], sizeof b[0], 0);
	/* the timeout ends it at the message that comes after it, none left */
	t = (struct kts){ 0, 100000000 };
	p = sender(4, 70);
	long t0 = ms();
	r = rmm(sv[0], m, 4, 0, &t);
	t0 = ms() - t0;
	waitpid(p, NULL, 0);
	if (r != 2 || t.sec || t.nsec) FAIL("timeout: %ld messages in %ld ms, %lld.%09lld s left, want 2 and 0", r, t0, t.sec, t.nsec);
	while (recv(sv[0], b[0], sizeof b[0], MSG_DONTWAIT) > 0) { }
	/* time left when all came */
	t = (struct kts){ 5, 0 };
	send(sv[1], "a", 1, 0);
	send(sv[1], "b", 1, 0);
	r = rmm(sv[0], m, 2, 0, &t);
	if (r != 2 || t.sec != 4) FAIL("time left: %ld messages, %lld.%09lld s", r, t.sec, t.nsec);
	/* none there, not to wait */
	if (rmm(sv[0], m, 2, MSG_DONTWAIT, NULL) != -1 || errno != EAGAIN) FAIL("MSG_DONTWAIT, empty: errno %d", errno);
	puts("OK");
	return 0;
}
