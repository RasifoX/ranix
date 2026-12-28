/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* rename through a link that another task points at two directories in turn: the
 * names are of different kinds there, and what one of them forbids never happens
 * to it. Then what a rename answers when more than one thing is wrong. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define W "/tmp/renameends"
static int bad;

static void mk(const char *f) { close(open(f, O_CREAT | O_WRONLY, 0644)); }

static void want(const char *what, const char *a, const char *b, unsigned fl, int err)
{
	errno = 0;
	int r = (int)syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, fl), e = r ? errno : 0;
	if (e != err) { printf("%s: %s, not %s\n", what, strerror(e), strerror(err)); bad = 1; }
}

/* a directory moves within one that was itself renamed under the task standing in it */
static void stands(const char *top)
{
	if (chdir(top) || mkdir("rs_p", 0755) || chdir("rs_p")) { printf("%s: no directory: %s\n", top, strerror(errno)); bad = 1; return; }
	char a[300], b[300];
	snprintf(a, sizeof a, "%s/rs_p", top);
	snprintf(b, sizeof b, "%s/rs_q", top);
	want("the directory stood in", a, b, 0, 0);
	if (mkdir("d", 0755) || mkdir("e", 0755)) { printf("%s: mkdir: %s\n", top, strerror(errno)); bad = 1; }
	want("below a renamed directory", "d", "e/d", 0, 0);
	want("under itself there", "e", "e/d/e", 0, EINVAL);
	want("a renamed directory under itself", b, "e/d/p", 0, EINVAL);
	rmdir("e/d"); rmdir("e");
	if (chdir(top) || rmdir("rs_q")) { printf("%s: left: %s\n", top, strerror(errno)); bad = 1; }
}

static void put(const char *path, const char *text)
{
	int f = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (f < 0 || write(f, text, 3) != 3) bad = 1;
	close(f);
}

/* an empty ext2 of 255 blocks and 32 inodes in img, mounted on dir: disks made alike
 * number their files alike */
static int disk(const char *img, const char *dir)
{
	static unsigned char d[256 * 1024];
	unsigned *sb = (unsigned *)(d + 1024), *gd = (unsigned *)(d + 2048), *root = (unsigned *)(d + 5 * 1024 + 128);
	memset(d, 0, sizeof d);
	sb[0] = 32; sb[1] = 256; sb[3] = 246; sb[4] = 22; sb[5] = 1;          /* counts, first block */
	sb[8] = sb[9] = 8192; sb[10] = 32;                                    /* per group */
	sb[13] = 0xffff0000; sb[14] = 0x0001ef53;                             /* mounts, magic, clean */
	sb[19] = 1; sb[21] = 11; sb[22] = 128; sb[24] = 2; sb[25] = 1;        /* rev 1: first inode, size, filetype, sparse_super */
	gd[0] = 3; gd[1] = 4; gd[2] = 5; gd[3] = 246 | 22 << 16; gd[4] = 1;   /* bitmaps, table, free, directories */
	memset(d + 3072, 0xff, 2048);
	d[3072 + 1] = 1; memset(d + 3072 + 2, 0, 29); d[3072 + 31] = 0x80;
	d[4096 + 1] = 3; d[4096 + 2] = d[4096 + 3] = 0;
	root[0] = 040755; root[1] = 1024; root[6] = 2 << 16; root[7] = 2; root[10] = 9;
	memcpy(d + 9 * 1024, "\2\0\0\0\14\0\1\2.\0\0\0\2\0\0\0\364\3\2\2..", 22);
	int f = open(img, O_CREAT | O_RDWR | O_TRUNC, 0600), c = open("/dev/loop-control", O_RDWR), ok = 0;
	char name[32];
	snprintf(name, sizeof name, "/dev/loop%d", ioctl(c, LOOP_CTL_GET_FREE));
	int l = open(name, O_RDWR);
	struct loop_info64 li = { .lo_flags = LO_FLAGS_AUTOCLEAR };
	if (f >= 0 && write(f, d, sizeof d) == sizeof d && l >= 0 && !ioctl(l, LOOP_SET_FD, f) && !ioctl(l, LOOP_SET_STATUS64, &li))
		ok = !mount(name, dir, "ext2", 0, 0);
	if (!ok) { printf("%s on %s: %s\n", name, dir, strerror(errno)); bad = 1; }
	close(l); close(c); close(f);
	unlink(img);
	return ok;
}

/* two layers with a file each, both files with the same number: a rename of one over
 * the other that says it was done was */
static void layers(void)
{
	char t[4] = "", o[600], at[100];
	mkdir("l", 0755); mkdir("u", 0755); mkdir("o", 0755);
	if (!getcwd(at, sizeof at) || !disk("li", "l")) return;
	if (!disk("ui", "u")) goto low;
	mkdir("l/w", 0755); mkdir("l/d", 0755); put("l/d/low", "low");
	mkdir("u/w", 0755); mkdir("u/d", 0755); put("u/d/upp", "upp");
	struct stat a, b;
	if (stat("l/d/low", &a) || stat("u/d/upp", &b) || a.st_ino != b.st_ino) { puts("the two files have other numbers"); bad = 1; }
	snprintf(o, sizeof o, "lowerdir=%s/l/d,upperdir=%s/u/d,workdir=%s/u/w", at, at, at);
	if (mount("o", "o", "overlay", 0, o)) { printf("no overlay: %s\n", strerror(errno)); bad = 1; goto out; }
	int r = rename("o/upp", "o/low"), e = errno, f = open("o/low", O_RDONLY);
	if (f < 0 || read(f, t, 3) != 3) bad = 1;
	close(f);
	if (strcmp(t, r ? "low" : "upp")) { printf("one layer's file over another's: %s, but it has %s\n", r ? strerror(e) : "done", t); bad = 1; }
	umount2("o", MNT_DETACH);
out:
	umount2("u", MNT_DETACH);
low:
	umount2("l", MNT_DETACH);
}

int main(int argc, char **argv)
{
	int secs = argc > 1 && atoi(argv[1]) > 0 ? atoi(argv[1]) : 8;
	setvbuf(stdout, NULL, _IONBF, 0);
	mkdir(W, 0777);
	if (mount("t", W, "tmpfs", 0, NULL)) { puts("FAIL: mount"); return 1; }
	mkdir(W "/t", 0755); mkdir(W "/u", 0755); symlink(W "/t", W "/L");
	pid_t turner = fork();
	if (!turner)
		for (;;) { unlink(W "/L"); symlink(W "/u", W "/L"); unlink(W "/L"); symlink(W "/t", W "/L"); }
	long n = 0, under = 0, file = 0, dir = 0;
	struct stat st;
	for (time_t end = time(NULL) + secs; time(NULL) < end && !under; n++) {
		mkdir(W "/t/D", 0755); mkdir(W "/t/D/s", 0755); mk(W "/u/D");
		rename(W "/L/D", W "/t/D/s/x");
		if (lstat(W "/t/D", &st)) under++;
		unlink(W "/t/D/s/x");
		mk(W "/t/f"); mkdir(W "/t/E", 0755); mk(W "/u/E");
		rename(W "/t/f", W "/L/E");
		if (!lstat(W "/t/E", &st) && !S_ISDIR(st.st_mode)) { file++; unlink(W "/t/E"); }
		mkdir(W "/t/G", 0755); mk(W "/t/H"); mkdir(W "/u/H", 0755);
		rename(W "/t/G", W "/L/H");
		if (!lstat(W "/t/H", &st) && S_ISDIR(st.st_mode)) { dir++; rmdir(W "/t/H"); }
	}
	kill(turner, SIGKILL);
	waitpid(turner, NULL, 0);
	if (under | file | dir) bad = 1;
	printf("%ld turns: %ld directories under themselves, %ld files over a directory, %ld directories over a file\n", n, under, file, dir);

	mkdir(W "/a", 0755); mkdir(W "/a/b", 0755); mkdir(W "/m", 0755); mk(W "/x"); link(W "/x", W "/y");
	mkdir(W "/a/m", 0755); mount("t", W "/m", "tmpfs", 0, NULL);
	want("nothing there", W "/none", W "/a", 0, ENOENT);
	want("nothing there, onto itself", W "/none", W "/none", 0, ENOENT);
	want("NOREPLACE onto itself", W "/x", W "/x", 1, EEXIST);
	want("onto itself", W "/x", W "/x", 0, 0);
	want("NOREPLACE, another kind", W "/x", W "/a", 1, EEXIST);
	want("two names of one file", W "/x", W "/y", 0, 0);
	want("exchange with nothing", W "/x", W "/none", 2, ENOENT);
	want("under itself", W "/a", W "/a/b/c", 0, EINVAL);
	want("exchange under itself", W "/a/b", W "/a", 2, EINVAL);
	want("file over a directory", W "/x", W "/a", 0, EISDIR);
	want("directory over a file", W "/a", W "/x", 0, ENOTDIR);
	want("directory over a full one", W "/a/b", W "/a", 0, ENOTEMPTY);
	want("file over a mount point", W "/x", W "/m", 0, EISDIR);
	want("directory over a mount point", W "/a/m", W "/m", 0, EBUSY);
	want("mount point away", W "/m", W "/n", 0, EBUSY);
	want("NOREPLACE, mount point there", W "/a/m", W "/m", 1, EEXIST);
	want("exchange of two kinds", W "/x", W "/a", 2, 0);
	want("and back", W "/x", W "/a", 2, 0);
	chmod(W, 0755);
	if (chdir(W)) bad = 1;
	/* in another's directory: no write, but the names can be seen */
	pid_t c = fork();
	if (!c) {
		bad = 0;
		if (setuid(1000)) _exit(1);
		want("not one's own, nothing there", "t/none", "t/f2", 0, ENOENT);
		want("not one's own, NOREPLACE", "x", "a", 1, EEXIST);
		want("not one's own, two names", "x", "y", 0, 0);
		want("not one's own, another kind", "x", "a", 0, EACCES);
		_exit(bad);
	}
	int s = 0;
	waitpid(c, &s, 0);
	if (s) bad = 1;
	stands("/dev");
	stands(W);
	layers();
	if (chdir("/")) bad = 1;
	umount2(W, MNT_DETACH);
	rmdir(W);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
