// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* open(O_CREAT) without O_EXCL follows a last link, so through a symlink loop
 * it is ELOOP, as Linux; Ranix said EEXIST (LTP creat06). O_NOATIME is for the
 * file's owner or CAP_FOWNER only: anyone else gets EPERM (LTP open02); the
 * owner may. Usage: test_openloopnoatime DIR (as root). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char a[256], b[256], f[256];
	snprintf(a, sizeof a, "%s/loop-a", dir);
	snprintf(b, sizeof b, "%s/loop-b", dir);
	snprintf(f, sizeof f, "%s/noatime-file", dir);
	unlink(a); unlink(b); unlink(f);
	if (symlink("loop-b", a) || symlink("loop-a", b)) { puts("FAIL symlink"); return 1; }
	int fd = open(a, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd != -1 || errno != ELOOP) { printf("FAIL creat through a loop: fd %d errno %d, want ELOOP\n", fd, errno); return 1; }
	fd = open(a, O_CREAT | O_EXCL | O_WRONLY, 0644);
	if (fd != -1 || errno != EEXIST) { printf("FAIL O_EXCL on a link: errno %d, want EEXIST\n", errno); return 1; }
	unlink(a); unlink(b);
	fd = open(f, O_CREAT | O_WRONLY, 0644);
	if (fd < 0) { puts("FAIL create"); return 1; }
	close(fd);
	fd = open(f, O_RDONLY | O_NOATIME);
	if (fd < 0) { printf("FAIL the owner's O_NOATIME: errno %d\n", errno); return 1; }
	close(fd);
	pid_t p = fork();
	if (p == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		int r = open(f, O_RDONLY | O_NOATIME);
		_exit(r == -1 && errno == EPERM ? 0 : 3);
	}
	int w;
	waitpid(p, &w, 0);
	unlink(f);
	if (!WIFEXITED(w) || WEXITSTATUS(w)) { puts("FAIL O_NOATIME by someone else: not EPERM"); return 1; }
	puts("OK");
	return 0;
}
