/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* ioctl(FIOASYNC) is fcntl(F_SETFL)'s O_ASYNC by another name: on a pipe, FIFO,
 * socket or inotify file it sets the flag and SIGIO follows; on a file that never
 * signals it is ENOTTY, where F_SETFL ignores the flag. nginx sets it on the
 * socket to each worker, and starts no worker when it fails. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <unistd.h>

static int bad;
static volatile sig_atomic_t sigio;

static void on_sigio(int s) { (void)s; sigio++; }

static int fioasync(int fd, int on) { return ioctl(fd, FIOASYNC, &on) ? errno : 0; }
static int async_flag(int fd) { return (fcntl(fd, F_GETFL) & O_ASYNC) != 0; }

static void want(const char *file, const char *what, int got, int exp)
{
	if (got == exp) return;
	printf("%s: %s is %d, want %d\n", file, what, got, exp);
	bad = 1;
}

static void takes(const char *n, int fd)
{
	if (fd < 0) { printf("%s: not opened (%d)\n", n, errno); bad = 1; return; }
	want(n, "FIOASYNC 1", fioasync(fd, 1), 0);
	want(n, "flag after it", async_flag(fd), 1);
	want(n, "FIOASYNC 0", fioasync(fd, 0), 0);
	want(n, "flag after it", async_flag(fd), 0);
	want(n, "F_SETFL O_ASYNC", fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_ASYNC), 0);
	want(n, "flag after it", async_flag(fd), 1);
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_ASYNC);
	want(n, "flag after F_SETFL without it", async_flag(fd), 0);
	want(n, "FIOASYNC with a bad pointer", ioctl(fd, FIOASYNC, (int *)8) ? errno : 0, EFAULT);
}

static void refuses(const char *n, int fd)
{
	if (fd < 0) { printf("%s: not opened (%d)\n", n, errno); bad = 1; return; }
	want(n, "FIOASYNC 0", fioasync(fd, 0), 0);        /* nothing to change */
	want(n, "FIOASYNC 1", fioasync(fd, 1), ENOTTY);
	want(n, "F_SETFL O_ASYNC", fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_ASYNC), 0);
	want(n, "flag after it", async_flag(fd), 0);
}

int main(void)
{
	int p[2], s[2], d[2];
	char fifo[] = "/tmp/fioasync.fifo", reg[] = "/tmp/fioasync.reg";
	signal(SIGIO, on_sigio);
	unlink(fifo);
	if (pipe(p) || socketpair(AF_UNIX, SOCK_STREAM, 0, s) || socketpair(AF_UNIX, SOCK_DGRAM, 0, d) ||
	    mkfifo(fifo, 0600)) { perror("setup"); return 1; }
	takes("pipe", p[0]);
	takes("pipe, write end", p[1]);
	takes("fifo", open(fifo, O_RDWR));
	takes("unix stream", s[0]);
	takes("unix datagram", d[0]);
	takes("tcp", socket(AF_INET, SOCK_STREAM, 0));
	takes("udp", socket(AF_INET, SOCK_DGRAM, 0));
	takes("inotify", inotify_init());
	refuses("regular file", open(reg, O_RDWR | O_CREAT, 0600));
	refuses("directory", open("/tmp", O_RDONLY));
	refuses("eventfd", eventfd(0, 0));
	refuses("timerfd", timerfd_create(CLOCK_MONOTONIC, 0));
	refuses("epoll", epoll_create1(0));
	refuses("/proc file", open("/proc/self/stat", O_RDONLY));

	/* the flag works: data in the pipe is a SIGIO to its owner, until it is off */
	fcntl(p[0], F_SETOWN, getpid());
	fioasync(p[0], 1);
	if (write(p[1], "x", 1) != 1) { perror("write"); return 1; }
	for (int i = 0; i < 1000 && !sigio; i++) usleep(1000);
	want("pipe", "SIGIO count with it on", sigio, 1);
	fioasync(p[0], 0);
	if (write(p[1], "x", 1) != 1) { perror("write"); return 1; }
	usleep(20000);
	want("pipe", "SIGIO count with it off", sigio, 1);

	unlink(fifo);
	unlink(reg);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
