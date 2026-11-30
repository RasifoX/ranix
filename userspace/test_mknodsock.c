// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mknod makes a socket node (S_IFSOCK) as Linux, with no CAP_MKNOD, and the
 * umask applies to every node type. Ranix answered EINVAL for a socket (LTP
 * mknod07 wants EACCES in an unwritable directory) and gave device nodes the
 * mode asked for, umask ignored. Usage: test_mknodsock DIR (as root). OK. */
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char s[256], c[256], d[256], n[300];
	struct stat st;
	snprintf(s, sizeof s, "%s/mknod-sock", dir);
	snprintf(c, sizeof c, "%s/mknod-chr", dir);
	snprintf(d, sizeof d, "%s/mknod-ro", dir);
	unlink(s); unlink(c); rmdir(d);
	umask(022);
	if (mknod(s, S_IFSOCK | 0777, 0)) { printf("FAIL mknod S_IFSOCK: errno %d\n", errno); return 1; }
	if (stat(s, &st) || !S_ISSOCK(st.st_mode) || (st.st_mode & 0777) != 0755) { printf("FAIL socket node mode %o\n", (unsigned)st.st_mode); return 1; }
	if (mknod(c, S_IFCHR | 0666, makedev(1, 3))) { printf("FAIL mknod S_IFCHR: errno %d\n", errno); return 1; }
	if (stat(c, &st) || !S_ISCHR(st.st_mode) || (st.st_mode & 0777) != 0644) { printf("FAIL device node mode %o, want the umask applied\n", (unsigned)(st.st_mode & 0777)); return 1; }
	if (mkdir(d, 0500)) { puts("FAIL mkdir"); return 1; }
	pid_t p = fork();
	if (p == 0) {
		snprintf(n, sizeof n, "%s/sock", d);
		if (setgid(65534) || setuid(65534)) _exit(2);
		_exit(mknod(n, S_IFSOCK | 0777, 0) == -1 && errno == EACCES ? 0 : 3);
	}
	int w;
	waitpid(p, &w, 0);
	unlink(s); unlink(c); rmdir(d);
	if (!WIFEXITED(w) || WEXITSTATUS(w)) { puts("FAIL socket node in an unwritable directory: not EACCES"); return 1; }
	puts("OK");
	return 0;
}
