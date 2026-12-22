// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A process group forking as fast as it can, killed by kill(-pgrp, SIGKILL)
 * until none is left, ten times: every task dies and the kernel stays up. The
 * test boots trace each kfree's callers by walking frame pointers; from a task
 * dying in signal delivery that walk followed a link into a freed task's stack
 * slot and faulted holding heap_lock, a kernel panic within seconds (first met
 * as cgroup.kill's test). Not run on a live Linux host (a fork storm). OK. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int round_(void)
{
	int p[2];
	if (pipe(p)) return -1;
	pid_t lead = fork();
	if (lead == 0) {
		setpgid(0, 0);
		int nul = open("/dev/null", O_RDWR);
		dup2(nul, 1); dup2(nul, 2);
		close(p[0]);
		if (write(p[1], "x", 1) != 1) _exit(1);
		close(p[1]);
		for (int i = 0; i < 4; i++) if (fork() == 0) break;   /* five forkers */
		for (int n = 0;;) {
			pid_t g = n < 400 ? fork() : -1;
			if (g == 0) { pause(); _exit(0); }
			if (g > 0) n++; else usleep(1000);
			while (waitpid(-1, NULL, WNOHANG) > 0) ;
		}
	}
	close(p[1]);
	char z;
	if (read(p[0], &z, 1) != 1) return -1;
	close(p[0]);
	usleep(100000);
	/* a dead task is of its group until it has been waited for, and all of them are ours */
	for (int i = 0; i < 10000; i++) {
		if (kill(-lead, SIGKILL) && errno == ESRCH) return 0;
		while (waitpid(-1, NULL, WNOHANG) > 0) ;
		usleep(1000);
	}
	return 1;
}

int main(void)
{
	if (prctl(PR_SET_CHILD_SUBREAPER, 1)) { perror("FAIL PR_SET_CHILD_SUBREAPER"); return 1; }
	for (int r = 0; r < 10; r++) {
		int e = round_();
		if (e) { printf("FAIL round %d: %s\n", r, e < 0 ? "setup" : "tasks of the group outlived kill(-pgrp, SIGKILL)"); return 1; }
	}
	puts("OK");
	return 0;
}
