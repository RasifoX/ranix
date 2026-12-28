/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A Windows disk mounted for a user: uid=, gid= and the masks say whose the files
 * are, that user reads them and nobody else, nobody writes; without options they are
 * root's alone.   test_ntfsowner [IMAGE]; "OK" where there is no image.
 * The image: mkntfs, and a file "drawing.sldprt" of 3000000 bytes, byte i = i * 7 % 251. */
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define AT   "/tmp/ntfsowner"
#define FILE_AT AT "/drawing.sldprt"
static int bad;
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)

/* what uid u finds: 0 it reads all of it, else the errno, or -1 for wrong bytes */
static int as(unsigned u)
{
	int st;
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		static unsigned char b[65536];
		if (setgid(u) || setuid(u)) _exit(200);
		int fd = open(FILE_AT, O_RDONLY);
		if (fd < 0) _exit(errno);
		size_t at = 0;
		for (ssize_t n; (n = read(fd, b, sizeof b)) > 0; at += (size_t)n)
			for (ssize_t i = 0; i < n; i++) if (b[i] != (at + (size_t)i) * 7 % 251) _exit(255);
		if (at != 3000000) _exit(255);
		if (open(FILE_AT, O_WRONLY) >= 0 || errno != EROFS) _exit(201);
		if (open(AT "/new", O_CREAT | O_WRONLY, 0600) >= 0) _exit(202);
		_exit(0);
	}
	waitpid(c, &st, 0);
	return !WIFEXITED(st) ? -2 : WEXITSTATUS(st) == 255 ? -1 : WEXITSTATUS(st);
}

int main(int c, char **v)
{
	const char *image = "/bin/ntfs.img";
	char dev[32], line[512];
	struct stat f, d;
	if (c > 1 && stat(v[1], &f) == 0 && S_ISREG(f.st_mode)) image = v[1];
	int img = open(image, O_RDWR), ctl = open("/dev/loop-control", O_RDWR);
	if (img < 0) { fprintf(stderr, "%s: no image: skipped\n", image); puts("OK"); return 0; }
	int n = ioctl(ctl, LOOP_CTL_GET_FREE);
	snprintf(dev, sizeof dev, "/dev/loop%d", n);
	int loop = open(dev, O_RDWR);
	if (n < 0 || loop < 0 || ioctl(loop, LOOP_SET_FD, img)) { perror("loop"); return 1; }
	mkdir(AT, 0755);

	static const struct { const char *type, *opt; unsigned uid, gid, file, dir; int owner, other; } t[] = {
		{ "ntfs",  "",                                0,    0,    0400, 0500, EACCES, EACCES },
		{ "ntfs",  "uid=1000,gid=1000",               1000, 1000, 0400, 0500, 0,      EACCES },
		{ "ntfs3", "uid=1000,gid=1000,windows_names,iocharset=utf8", 1000, 1000, 0400, 0500, 0, EACCES },
		{ "ntfs3", "umask=022",                       0,    0,    0755, 0755, 0,      0 },
		{ "ntfs3", "uid=1000,fmask=0177,dmask=0077",  1000, 0,    0600, 0700, 0,      EACCES },
	};
	for (size_t i = 0; i < sizeof t / sizeof t[0]; i++) {
		if (mount(dev, AT, t[i].type, 0, t[i].opt)) { BAD("%s \"%s\": %s", t[i].type, t[i].opt, strerror(errno)); continue; }
		if (stat(FILE_AT, &f) || stat(AT, &d)) BAD("\"%s\": stat: %s", t[i].opt, strerror(errno));
		else if (f.st_uid != t[i].uid || f.st_gid != t[i].gid || (f.st_mode & 07777) != t[i].file || (d.st_mode & 07777) != t[i].dir || d.st_uid != t[i].uid)
			BAD("\"%s\": %u:%u %o, directory %u %o", t[i].opt, f.st_uid, f.st_gid, f.st_mode & 07777, d.st_uid, d.st_mode & 07777);
		int o = as(1000), x = as(1001);
		if (o != t[i].owner || x != t[i].other) BAD("\"%s\": user 1000 gets %d, 1001 gets %d", t[i].opt, o, x);
		if (umount(AT)) BAD("umount: %s", strerror(errno));
	}
	static const char *const no[] = { "uid=", "uid=x", "umask=9", "nosuch", "uid=1000,nosuch=1" };
	for (size_t i = 0; i < sizeof no / sizeof no[0]; i++)
		if (mount(dev, AT, "ntfs", 0, no[i]) == 0) { BAD("\"%s\" is taken", no[i]); umount(AT); }
		else if (errno != EINVAL) BAD("\"%s\": %s", no[i], strerror(errno));
	if (mount(dev, AT, "ntfs", 0, "uid=7,fmask=0133")) BAD("mount: %s", strerror(errno));
	FILE *m = fopen("/proc/mounts", "r");
	int seen = 0;
	while (m && fgets(line, sizeof line, m)) if (strstr(line, AT " ") && strstr(line, ",uid=7,gid=0,fmask=0133,")) seen = 1;
	if (m) fclose(m);
	if (!seen) BAD("/proc/mounts does not show the options");
	umount(AT);
	ioctl(loop, LOOP_CLR_FD, 0);
	rmdir(AT);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
