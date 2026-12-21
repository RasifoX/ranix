/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An overlay copy-up keeps what the lower inode has: owner, group, permission
 * bits (set-id too) and times, for a file and for a directory, whoever
 * triggers it (Linux ovl_set_attr). nobody writes a root-owned 0666 file and
 * makes a file in a 1234-owned 0777 directory; root writes a setgid file of
 * 1234:1235 and chmods one whose mtime is old. Root. First failure or OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utime.h>

#define T0 1000000000L
#define M "/tmp/oca/merged"

static int mk(const char *p, mode_t m, uid_t u, gid_t g)
{
	int f = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (f < 0 || write(f, "lower\n", 6) != 6) return -1;
	close(f);
	struct utimbuf t = { T0, T0 };
	return chown(p, u, g) || chmod(p, m) || utime(p, &t);
}

static int want(const char *p, uid_t u, gid_t g, mode_t m, long mt)
{
	struct stat s;
	if (stat(p, &s)) { printf("FAIL stat %s: %s\n", p, strerror(errno)); return 1; }
	if (s.st_uid != u || s.st_gid != g || (s.st_mode & 07777) != m || (mt && s.st_mtime != mt)) {
		printf("FAIL %s is %u:%u %04o mtime %ld, the lower inode is %u:%u %04o mtime %ld\n", p,
		       s.st_uid, s.st_gid, s.st_mode & 07777, (long)s.st_mtime, u, g, m, mt ? mt : (long)s.st_mtime);
		return 1;
	}
	return 0;
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	umask(022);
	mkdir("/tmp/oca", 0755);
	if (mount("tmpfs", "/tmp/oca", "tmpfs", 0, "size=4m")) { printf("FAIL tmpfs: %s\n", strerror(errno)); return 1; }
	mkdir("/tmp/oca/lower", 0755); mkdir("/tmp/oca/upper", 0755);
	mkdir("/tmp/oca/work", 0755); mkdir(M, 0755);
	mkdir("/tmp/oca/lower/d", 0777);
	struct utimbuf t = { T0, T0 };
	if (mk("/tmp/oca/lower/f", 0666, 0, 0) || mk("/tmp/oca/lower/g", 02664, 1234, 1235) ||
	    mk("/tmp/oca/lower/h", 0644, 1234, 1234) || mk("/tmp/oca/lower/d/x", 0644, 1234, 1234) ||
	    chown("/tmp/oca/lower/d", 1234, 1234) || chmod("/tmp/oca/lower/d", 0777) || utime("/tmp/oca/lower/d", &t)) {
		printf("FAIL lower layer: %s\n", strerror(errno));
		return 1;
	}
	if (mount("overlay", M, "overlay", 0, "lowerdir=/tmp/oca/lower,upperdir=/tmp/oca/upper,workdir=/tmp/oca/work")) {
		printf("FAIL mount overlay: %s\n", strerror(errno));
		return 1;
	}
	pid_t c = fork();
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		int f = open(M "/f", O_WRONLY | O_APPEND);
		if (f < 0 || write(f, "x\n", 2) != 2) { printf("FAIL nobody write: %s\n", strerror(errno)); _exit(1); }
		close(f);
		if (want(M "/f", 0, 0, 0666, 0)) _exit(1);
		if (chmod(M "/f", 04777) == 0) { puts("FAIL nobody could chmod the root-owned file it wrote"); _exit(1); }
		f = open(M "/d/new", O_WRONLY | O_CREAT, 0644);
		if (f < 0) { printf("FAIL nobody create in d: %s\n", strerror(errno)); _exit(1); }
		close(f);
		if (want(M "/d", 1234, 1234, 0777, 0)) _exit(1);
		if (rmdir(M "/d") == 0 || chmod(M "/d", 0700) == 0) { puts("FAIL nobody owns the copied-up directory"); _exit(1); }
		_exit(0);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { if (WEXITSTATUS(st) == 2) puts("FAIL setuid nobody"); return 1; }
	int f = open(M "/g", O_WRONLY | O_APPEND);
	if (f < 0 || write(f, "y\n", 2) != 2) { printf("FAIL root write: %s\n", strerror(errno)); return 1; }
	close(f);
	if (want(M "/g", 1234, 1235, 02664, 0)) return 1;
	if (chmod(M "/h", 0640)) { printf("FAIL chmod h: %s\n", strerror(errno)); return 1; }
	if (want(M "/h", 1234, 1234, 0640, T0) || want("/tmp/oca/upper/h", 1234, 1234, 0640, T0)) return 1;
	if (want("/tmp/oca/upper/f", 0, 0, 0666, 0) || want("/tmp/oca/upper/d", 1234, 1234, 0777, 0)) return 1;
	umount(M);
	umount("/tmp/oca");
	puts("OK");
	return 0;
}
