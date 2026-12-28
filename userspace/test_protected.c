/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/sys/fs/protected_{symlinks,hardlinks,fifos,regular}, by proc_sys_fs(5):
 *   files      each reads a number, refuses one past its range (EINVAL), and
 *              nobody may not write it
 *   symlinks   in a sticky world-writable directory a link is followed by its
 *              owner, or when the directory's owner made it; else EACCES, for
 *              root too, and by O_CREAT; on the way to another name it is followed
 *   hardlinks  no name for another's file unless one can read and write it,
 *              it is regular and not set-user-ID (EPERM); CAP_FOWNER may
 *   fifos, regular   O_CREAT on another's in such a directory is EACCES, without
 *              O_CREAT it opens; at 2 a group-writable directory counts too
 *   off        with 0 all of it is allowed
 * The old values are put back. Needs root. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define D "/tmp/protd"
#define A 1001   /* makes the files */
#define B 1002   /* runs into them */

static const char *const names[4] = { "symlinks", "hardlinks", "fifos", "regular" };
static const int max[4] = { 1, 1, 2, 2 };
static int bad;

static int sysctl(int i, int v, int wr)
{
	char p[64], b[16] = "";
	snprintf(p, sizeof p, "/proc/sys/fs/protected_%s", names[i]);
	int fd = open(p, wr ? O_WRONLY : O_RDONLY);
	if (fd < 0) return -errno;
	int r;
	if (wr) { int n = snprintf(b, sizeof b, "%d", v); r = write(fd, b, (size_t)n) == n ? 0 : -errno; }
	else r = read(fd, b, sizeof b - 1) > 0 ? atoi(b) : -EIO;
	close(fd);
	return r;
}

static void all(int s, int h, int f, int r)
{
	int v[4] = { s, h, f, r };
	for (int i = 0; i < 4; i++) sysctl(i, v[i], 1);
}

enum { OPEN, CREAT, LINK, STAT };

/* op on p as uid: 0 or the errno */
static int as(uid_t uid, int op, const char *p)
{
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) {
		if (uid && (setgid(uid) || setuid(uid))) _exit(255);
		int r = -1;
		struct stat st;
		if (op == OPEN)  r = open(p, O_RDONLY | O_NONBLOCK);
		if (op == CREAT) r = open(p, O_RDONLY | O_NONBLOCK | O_CREAT, 0644);
		if (op == LINK)  r = linkat(AT_FDCWD, p, AT_FDCWD, "o/new", 0);
		if (op == STAT)  r = stat(p, &st);
		_exit(r < 0 ? errno : 0);
	}
	int st = -1;
	waitpid(c, &st, 0);
	unlink("o/new");
	return WIFEXITED(st) ? WEXITSTATUS(st) : 254;
}

static void want(const char *what, int got, int exp)
{
	if (got == exp) return;
	printf("FAIL %s: %s, expected %s\n", what, strerror(got), strerror(exp));
	bad = 1;
}

static void mk(const char *p, mode_t mode, uid_t uid)
{
	if (S_ISFIFO(mode)) mkfifo(p, 0666);
	else if (S_ISDIR(mode)) mkdir(p, 0755);
	else close(open(p, O_CREAT | O_WRONLY, 0644));
	if (chown(p, uid, uid) || chmod(p, mode & 07777)) { printf("FAIL setup %s\n", p); bad = 1; }
}

static void lnk(const char *to, const char *p, uid_t uid)
{
	if (symlink(to, p) || lchown(p, uid, uid)) { printf("FAIL setup %s\n", p); bad = 1; }
}

int main(void)
{
	int old[4];
	if (geteuid() != 0) { puts("OK (not root)"); return 0; }
	for (int i = 0; i < 4; i++)
		if ((old[i] = sysctl(i, 0, 0)) < 0) { printf("FAIL protected_%s: %s\n", names[i], strerror(-old[i])); return 1; }
	for (int i = 0; i < 4; i++) {
		want("one past the range", -sysctl(i, max[i] + 1, 1), EINVAL);
		want("the highest value", -sysctl(i, max[i], 1), 0);
		want("reading it back", sysctl(i, 0, 0), max[i]);
	}
	pid_t c = fork();
	if (c == 0) _exit(setuid(B) ? 9 : -sysctl(0, 0, 1));
	int st = -1;
	waitpid(c, &st, 0);
	want("nobody's write", WIFEXITED(st) ? WEXITSTATUS(st) : -1, EACCES);

	mkdir(D, 0755);
	if (mount("protd", D, "tmpfs", 0, "mode=755") || chdir(D)) { puts("FAIL mount"); return 1; }
	mk("s", S_IFDIR | 01777, 0);         /* like /tmp */
	mk("w", S_IFDIR | 0777, 0);          /* not sticky */
	mk("a", S_IFDIR | 01777, A);         /* A's own sticky one */
	mk("g", S_IFDIR | 01775, 0);         /* sticky, group-writable */
	mk("o", S_IFDIR | 0777, 0);          /* new hard links go here */
	mk("d", S_IFDIR | 0755, 0);
	mk("d/t", S_IFREG | 0644, 0);
	lnk("../d", "s/dir", A);
	lnk("../none", "s/dangling", A);
	static const char *const dirs[] = { "s", "w", "a" };
	char p[64];
	for (int i = 0; i < 3; i++) { snprintf(p, sizeof p, "%s/l", dirs[i]); lnk("../d/t", p, A); }

	all(1, 0, 0, 0);
	want("symlink: another's link in a sticky directory", as(B, OPEN, "s/l"), EACCES);
	want("symlink: the same for root", as(0, OPEN, "s/l"), EACCES);
	want("symlink: stat through it", as(B, STAT, "s/l"), EACCES);
	want("symlink: with a slash after it", as(B, OPEN, "s/dir/"), EACCES);
	want("symlink: on the way", as(B, OPEN, "s/dir/t"), 0);
	want("symlink: O_CREAT through a dangling one", as(0, CREAT, "s/dangling"), EACCES);
	want("symlink: its owner", as(A, OPEN, "s/l"), 0);
	want("symlink: a directory not sticky", as(B, OPEN, "w/l"), 0);
	want("symlink: the directory owner's link", as(B, OPEN, "a/l"), 0);
	want("symlink: no such file made", access("none", F_OK) ? errno : 0, ENOENT);

	mk("d/ro", S_IFREG | 0644, A);
	mk("d/rw", S_IFREG | 0666, A);
	mk("d/suid", S_IFREG | 04666, A);
	mk("d/sgidx", S_IFREG | 02676, A);
	mk("d/sgid", S_IFREG | 02666, A);
	mk("d/fifo", S_IFIFO | 0666, A);
	all(0, 1, 0, 0);
	want("hardlink: a file one cannot write", as(B, LINK, "d/ro"), EPERM);
	want("hardlink: a set-user-ID file", as(B, LINK, "d/suid"), EPERM);
	want("hardlink: set-group-ID and group-executable", as(B, LINK, "d/sgidx"), EPERM);
	want("hardlink: set-group-ID alone", as(B, LINK, "d/sgid"), 0);
	want("hardlink: a FIFO", as(B, LINK, "d/fifo"), EPERM);
	want("hardlink: another's link itself", as(B, LINK, "w/l"), EPERM);
	want("hardlink: a file one reads and writes", as(B, LINK, "d/rw"), 0);
	want("hardlink: one's own", as(A, LINK, "d/ro"), 0);
	want("hardlink: root", as(0, LINK, "d/ro"), 0);

	static const char *const cd[] = { "s", "w", "a", "g" };
	for (int i = 0; i < 4; i++) {
		snprintf(p, sizeof p, "%s/f", cd[i]); mk(p, S_IFREG | 0666, A);
		snprintf(p, sizeof p, "%s/p", cd[i]); mk(p, S_IFIFO | 0666, A);
	}
	for (int lv = 1; lv <= 2; lv++) {
		for (int k = 0; k < 2; k++) {
			const char *n = k ? "p" : "f", *w = k ? "fifo" : "regular";
			char q[64], m[96];
			all(0, 0, k ? lv : 0, k ? 0 : lv);
#define TRY(uid, op, dir, exp, txt) do { snprintf(q, sizeof q, "%s/%s", dir, n); \
	snprintf(m, sizeof m, "%s=%d: %s", w, lv, txt); want(m, as(uid, op, q), exp); } while (0)
			TRY(B, CREAT, "s", EACCES, "another's in a sticky directory");
			TRY(0, CREAT, "s", EACCES, "the same for root");
			TRY(B, OPEN, "s", 0, "without O_CREAT");
			TRY(A, CREAT, "s", 0, "its owner");
			TRY(B, CREAT, "w", 0, "a directory not sticky");
			TRY(B, CREAT, "a", 0, "the directory owner's");
			TRY(B, CREAT, "g", lv == 2 ? EACCES : 0, "a group-writable sticky directory");
			snprintf(q, sizeof q, "s/%s", k ? "f" : "p");
			snprintf(m, sizeof m, "%s=%d: the other kind", w, lv);
			want(m, as(B, CREAT, q), 0);
		}
	}

	all(0, 0, 0, 0);
	want("off: symlink", as(B, OPEN, "s/l"), 0);
	want("off: hardlink", as(B, LINK, "d/suid"), 0);
	want("off: regular", as(B, CREAT, "s/f"), 0);
	want("off: fifo", as(B, CREAT, "s/p"), 0);

	all(old[0], old[1], old[2], old[3]);
	if (chdir("/") || umount(D)) puts("FAIL umount");
	rmdir(D);
	if (!bad) puts("OK");
	return bad;
}
