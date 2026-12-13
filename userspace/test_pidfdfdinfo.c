/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A pidfd's /proc/self/fdinfo names its process, as Linux's: "Pid:\t<pid>"
 * and "NSpid:" while it lives, "Pid:\t-1" once it is reaped. systemd learns
 * whom a pidfd_spawn pidfd names from this line and starts no service
 * without it. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;

static long fdinfo_pid(int fd, const char *key)
{
	char path[64], buf[1024];
	snprintf(path, sizeof path, "/proc/self/fdinfo/%d", fd);
	int f = open(path, O_RDONLY);
	if (f < 0) return -100;
	ssize_t n = read(f, buf, sizeof buf - 1);
	close(f);
	if (n <= 0) return -100;
	buf[n] = 0;
	char *p = strstr(buf, key);
	if (!p) return -200;
	return strtol(p + strlen(key), NULL, 10);
}

int main(void)
{
	pid_t c = fork();
	if (c == 0) { pause(); _exit(0); }
	int fd = (int)syscall(SYS_pidfd_open, c, 0);
	if (fd < 0) { printf("FAIL pidfd_open\nFAIL\n"); return 1; }
	long p = fdinfo_pid(fd, "\nPid:\t"), ns = fdinfo_pid(fd, "\nNSpid:\t");
	if (p != c) { printf("FAIL Pid: %ld, want %d\n", p, (int)c); bad = 1; }
	if (ns != c) { printf("FAIL NSpid: %ld, want %d\n", ns, (int)c); bad = 1; }
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
	p = fdinfo_pid(fd, "\nPid:\t");
	if (p != -1) { printf("FAIL Pid: after reap %ld, want -1\n", p); bad = 1; }
	close(fd);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
