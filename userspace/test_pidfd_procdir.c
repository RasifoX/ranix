/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A /proc/<pid> directory fd is a pidfd to pidfd_send_signal, as on Linux
 * (the form before pidfd_open; CPython's test_signal sends itself SIGINT that
 * way). It failed with EBADF. The signal must arrive; a non-pid directory and
 * a regular file are still EBADF. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile sig_atomic_t got;
static void on(int s) { (void)s; got = 1; }

static long send(int fd, int sig) { return syscall(SYS_pidfd_send_signal, fd, sig, NULL, 0); }

int main(void)
{
	signal(SIGUSR1, on);
	char p[32];
	snprintf(p, sizeof p, "/proc/%d", getpid());
	int fd = open(p, O_DIRECTORY | O_RDONLY);
	if (fd < 0) { printf("FAIL open %s: %s\n", p, strerror(errno)); return 1; }
	if (send(fd, SIGUSR1) != 0) { printf("FAIL send: %s\n", strerror(errno)); return 1; }
	for (int i = 0; i < 100 && !got; i++) usleep(1000);
	if (!got) { puts("FAIL signal did not arrive"); return 1; }
	int d = open("/proc", O_DIRECTORY | O_RDONLY);
	if (send(d, SIGUSR1) != -1 || errno != EBADF) { puts("FAIL /proc taken as a pidfd"); return 1; }
	int r = open("/proc/self/status", O_RDONLY);
	if (send(r, SIGUSR1) != -1 || errno != EBADF) { puts("FAIL a file taken as a pidfd"); return 1; }
	puts("OK");
	return 0;
}
