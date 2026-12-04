// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A pty's slave node, as devpts gives it: owned by whoever opened the master,
 * mode 0620 (or 0600), group tty when 0620. Ranix showed 0666 root, which
 * grantpt-checking programs refuse (LTP pty01, ptem01: "unexpected slave
 * device permission: 20666"). Also as an ordinary user (drops to nobody under
 * root). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int check(void)
{
	int m = posix_openpt(O_RDWR | O_NOCTTY);
	if (m < 0 || grantpt(m) || unlockpt(m)) { printf("FAIL posix_openpt: %s\n", strerror(errno)); return 1; }
	struct stat st;
	if (stat(ptsname(m), &st)) { printf("FAIL stat %s: %s\n", ptsname(m), strerror(errno)); return 1; }
	if (st.st_uid != getuid()) { printf("FAIL slave uid %d, the master's opener is %d\n", (int)st.st_uid, (int)getuid()); return 1; }
	if (st.st_mode != (S_IFCHR | 0620) && st.st_mode != (S_IFCHR | 0600)) { printf("FAIL slave mode %o, Linux 20620\n", st.st_mode); return 1; }
	int s = open(ptsname(m), O_RDWR | O_NOCTTY);
	if (s < 0) { printf("FAIL open slave: %s\n", strerror(errno)); return 1; }
	close(s);
	close(m);
	return 0;
}

int main(void)
{
	if (check()) return 1;
	if (getuid() == 0) {
		fflush(stdout);
		pid_t c = fork();
		if (c == 0) {
			if (setgid(65534) || setuid(65534)) { puts("FAIL setuid"); fflush(stdout); _exit(1); }
			int r = check();
			fflush(stdout);
			_exit(r);
		}
		int st;
		waitpid(c, &st, 0);
		if (!WIFEXITED(st) || WEXITSTATUS(st)) return 1;
	}
	puts("OK");
	return 0;
}
