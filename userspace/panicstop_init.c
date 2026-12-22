/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* panicstop_init: run as the boot's only program by tests/panicstopboot.sh.
 * One thread spins and two write to the screen without a pause (so that a CPU
 * is likely stopped with the screen's lock held) on the other CPUs, then sysrq 'c' panics the kernel;
 * the panic report must say the other CPUs stopped ("cpus    3 of 3 others
 * stopped"), which the boot script checks on the serial log. With a file /late the
 * last CPU only spins and the panic waits until the host has stopped that CPU. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int late;

static void *spin(void *a)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET((int)(long)a, &s);
	sched_setaffinity(0, sizeof s, &s);
	int writes = late ? (long)a < 3 : (long)a > 1;
	int fd = writes ? open("/dev/tty0", O_WRONLY) : -1;
	static const char line[] = "the screen is busy, the screen is busy, the screen is busy\n";
	for (volatile unsigned long n = 0;; n++)
		if (fd >= 0 && write(fd, line, sizeof line - 1) < 0) break;
	return 0;
}

int main(void)
{
	mkdir("/proc", 0555);
	mount("proc", "/proc", "proc", 0, 0);
	mkdir("/dev", 0755);
	if (access("/dev/tty0", W_OK) != 0) mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	printf("PANICSTOP: screen %s\n", access("/dev/tty0", W_OK) ? "absent" : "written to");
	late = access("/late", F_OK) == 0;
	pthread_t t;
	for (long i = 1; i < 4; i++) pthread_create(&t, 0, spin, (void *)i);
	sleep(late ? 10 : 2);
	printf("PANICSTOP: crashing now\n");
	fflush(stdout);
	int fd = open("/proc/sysrq-trigger", O_WRONLY);
	if (fd >= 0) write(fd, "c", 1);
	printf("PANICSTOP: FAIL no panic\n");
	for (;;) pause();
}
