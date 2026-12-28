/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The init of tests/initexitboot.sh: says why it cannot go on, and ends. */
#include <fcntl.h>
#include <signal.h>
#include <string.h>
#include <sys/mount.h>
#include <unistd.h>

static void say(const char *s) { (void)!write(2, s, strlen(s)); }

int main(void)
{
	mount("devtmpfs", "/dev", "devtmpfs", 0, 0);
	int fd = open("/dev/console", O_RDWR);
	if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
	say("INITEXIT: too old to be shown\n");
	for (int i = 0; i < 12; i++) say("INITEXIT: filler\n\n");
	say("\033[1;31mINITEXIT\033[0m: cannot open libmissing.so.1\n");
	say("INITEXIT: a line without its end");
	if (access("/signal", F_OK) == 0) { signal(SIGSEGV, SIG_DFL); kill(getpid(), SIGKILL); *(volatile int *)8 = 1; }
	_exit(127);
}
