// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* lchown of a read-only mount's mount point is EROFS, as Linux: the name is no
 * link, so the walk goes into the mounted root. Ranix judged it by the parent's
 * writable filesystem and said EPERM for a non-owner (LTP lchown02). A link on
 * the writable side that points into the read-only one is still the link's to
 * change. Usage: test_lchownro DIR (as root). OK. */
#include <errno.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char mnt[256], lnk[256];
	snprintf(mnt, sizeof mnt, "%s/lchownro-mnt", dir);
	snprintf(lnk, sizeof lnk, "%s/lchownro-link", dir);
	umount(mnt); rmdir(mnt); unlink(lnk);
	if (mkdir(mnt, 0755) || mount("none", mnt, "tmpfs", MS_RDONLY, NULL)) { puts("FAIL setup"); return 1; }
	if (symlink(mnt, lnk)) { puts("FAIL symlink"); return 1; }
	pid_t p = fork();
	if (p == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		_exit(lchown(mnt, 65534, 65534) == -1 && errno == EROFS ? 0 : 3);
	}
	int w;
	waitpid(p, &w, 0);
	int bad = !WIFEXITED(w) || WEXITSTATUS(w);
	if (bad) printf("FAIL lchown of a read-only mount point by a non-owner: not EROFS (step %d)\n", WEXITSTATUS(w));
	if (!bad && lchown(mnt, 1, 1) != -1) { puts("FAIL lchown of a read-only mount point by root succeeded"); bad = 1; }
	if (!bad && lchown(lnk, 1, 1) != 0) { printf("FAIL lchown of a link into it: errno %d\n", errno); bad = 1; }
	unlink(lnk); umount(mnt); rmdir(mnt);
	if (bad) return 1;
	puts("OK");
	return 0;
}
