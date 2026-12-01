// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* chmod by the owner, outside the file's group and without CAP_FSETID, keeps
 * the rest of the mode but drops S_ISGID, as Linux setattr_copy; root keeps
 * it. Ranix kept it (LTP chmod05, a directory). Usage: test_chmodsgid DIR (as
 * root). OK. */
#define _GNU_SOURCE
#include <grp.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char d[256];
	struct stat st;
	snprintf(d, sizeof d, "%s/chmodsgid-dir", dir);
	rmdir(d);
	if (mkdir(d, 0755) || chown(d, 65534, 8)) { puts("FAIL setup"); return 1; }
	pid_t p = fork();
	if (p == 0) {
		gid_t g[1] = { 65534 };
		if (setgroups(1, g) || setgid(65534) || setuid(65534)) _exit(2);
		_exit(chmod(d, 02777) ? 3 : 0);
	}
	int w;
	waitpid(p, &w, 0);
	if (!WIFEXITED(w) || WEXITSTATUS(w)) { printf("FAIL owner's chmod: step %d\n", WEXITSTATUS(w)); return 1; }
	if (stat(d, &st) || (st.st_mode & 07777) != 0777) { printf("FAIL mode %04o after the owner outside the group, want 0777\n", (unsigned)(st.st_mode & 07777)); return 1; }
	if (chmod(d, 02777) || stat(d, &st) || (st.st_mode & 07777) != 02777) { printf("FAIL root's chmod: %04o, want 2777\n", (unsigned)(st.st_mode & 07777)); return 1; }
	rmdir(d);
	puts("OK");
	return 0;
}
