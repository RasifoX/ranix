/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* devtmpfs is one filesystem however often it is mounted. What was made in it is
 * still there, unchanged, when one of its mounts goes: a chroot script mounts it a
 * second time, looks into it and takes it away again. What was removed or replaced
 * through one mount is gone from the other, though that one has seen it before,
 * and gives its memory back. Root. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <unistd.h>

#define BASE   "/tmp/devtwice"
#define SIZE   20000
#define OTHERS 600
#define NAMES  4

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)
#define TRY(what, call) do { if (call) FAIL("%s: %s", what, strerror(errno)); } while (0)

static const char *const name[NAMES] = { "tw.d", "tw.d/in", "tw.f", "tw.l" };
static const char text[] = "where/the/link/leads";

/* name in mount m, 0 or 1 */
static const char *at(int m, const char *n)
{
	static char p[4][64];
	static int next;
	char *b = p[next++ % 4];
	snprintf(b, sizeof p[0], BASE "/%d/%s", m, n);
	return b;
}

static int make(const char *path, int fill, size_t size, mode_t mode)
{
	static char buf[SIZE];
	int fd = open(path, O_CREAT | O_EXCL | O_WRONLY, mode), bad = fd < 0;
	memset(buf, fill, sizeof buf);
	for (size_t n = 0; !bad && n < size; n += sizeof buf) bad = write(fd, buf, sizeof buf) != sizeof buf;
	if (fd >= 0) close(fd);
	return bad;
}

static int holds(int fd, int fill)
{
	static char buf[SIZE];
	ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof buf);
	if (fd >= 0) close(fd);
	if (n != SIZE) return 0;
	for (int i = 0; i < SIZE; i++) if (buf[i] != (char)fill) return 0;
	return 1;
}

static int has(const char *path, int fill) { return holds(open(path, O_RDONLY), fill); }

/* the inode number readdir gives for the entry called want in dir; 0: not there */
static unsigned long listed(const char *dir, const char *want)
{
	DIR *d = opendir(dir);
	unsigned long ino = 0;
	if (!d) return 0;
	for (struct dirent *e; (e = readdir(d)); ) if (!strcmp(e->d_name, want)) ino = e->d_ino;
	closedir(d);
	return ino;
}

static void make_all(int m)
{
	TRY("mkdir", mkdir(at(m, name[0]), 0750));
	TRY("a file in it", make(at(m, name[1]), 1, SIZE, 0640));
	TRY("a file", make(at(m, name[2]), 2, SIZE, 0604));
	TRY("symlink", symlink(text, at(m, name[3])));
}

static void remove_all(int m)
{
	TRY("unlink of the file in the directory", unlink(at(m, name[1])));
	TRY("rmdir", rmdir(at(m, name[0])));
	TRY("unlink of the file", unlink(at(m, name[2])));
	TRY("unlink of the link", unlink(at(m, name[3])));
}

static void look(int m, struct stat *st)
{
	char to[64];
	for (int i = 0; i < NAMES; i++)
		if (lstat(at(m, name[i]), &st[i])) { FAIL("%s: %s", at(m, name[i]), strerror(errno)); memset(&st[i], 0, sizeof st[i]); }
	if (!has(at(m, name[1]), 1)) FAIL("%s has not what was written to it", at(m, name[1]));
	if (!has(at(m, name[2]), 2)) FAIL("%s has not what was written to it", at(m, name[2]));
	ssize_t n = readlink(at(m, name[3]), to, sizeof to);
	if (n != (ssize_t)strlen(text) || memcmp(to, text, (size_t)n)) FAIL("%s leads elsewhere (%zd bytes)", at(m, name[3]), n);
	if (listed(at(m, ""), name[2]) != st[2].st_ino) FAIL("mount %d lists %s with another number", m, name[2]);
	if (listed(at(m, name[0]), "in") != st[1].st_ino) FAIL("%s lists in with another number", at(m, name[0]));
}

/* Many files, directories and links of another filesystem: they take the memory
 * that is free, and keep what they have. on 0: they go again. */
static void others(int on)
{
	char p[64];
	for (int i = 0; i < OTHERS; i++) {
		snprintf(p, sizeof p, BASE "/x/%d", i);
		int kind = i % 3, bad;
		if (on) bad = kind == 0 ? mkdir(p, 0711) : kind == 1 ? make(p, 0x5a, SIZE, 0600) : symlink("x", p);
		else if (kind == 1 && !has(p, 0x5a)) { FAIL("another filesystem's file %d has changed", i); return; }
		else bad = kind ? unlink(p) : rmdir(p);
		if (bad) { FAIL("another filesystem's file %d: %s", i, strerror(errno)); return; }
	}
}

static void mount_dev(int m) { TRY("mount", mount("none", at(m, ""), "devtmpfs", 0, NULL)); }

/* Seen through b too, b unmounted: a shows all as before. */
static void mount_goes(int a, int b)
{
	struct stat was[NAMES], is[NAMES];
	make_all(a);
	look(a, was);
	look(b, is);
	TRY("umount", umount(at(b, "")));
	others(1);
	look(a, is);
	for (int i = 0; i < NAMES; i++)
		if (was[i].st_ino != is[i].st_ino || was[i].st_mode != is[i].st_mode || was[i].st_size != is[i].st_size)
			FAIL("%s: number %lu mode %o size %ld became %lu %o %ld", name[i],
			     (unsigned long)was[i].st_ino, was[i].st_mode, (long)was[i].st_size,
			     (unsigned long)is[i].st_ino, is[i].st_mode, (long)is[i].st_size);
	remove_all(a);
	others(0);
	mount_dev(b);
}

/* Seen through b, removed or replaced through a. again: b looks for them after
 * that; else it is unmounted with what it remembers. */
static void names_go(int a, int b, int again)
{
	struct stat st[NAMES], o;
	make_all(a);
	look(b, st);
	int fd = open(at(b, name[2]), O_RDONLY);
	TRY("the file's follower", make(at(a, "tw.new"), 3, SIZE, 0600));
	TRY("rename over the file", rename(at(a, "tw.new"), at(a, name[2])));
	TRY("unlink of the file in the directory", unlink(at(a, name[1])));
	TRY("rmdir", rmdir(at(a, name[0])));
	TRY("unlink of the link", unlink(at(a, name[3])));
	others(1);
	if (!holds(fd, 2)) FAIL("a file open through mount %d lost its data with its name", b);
	if (again) {
		static const int gone[] = { 1, 0, 3 };
		for (int i = 0; i < 3; i++)
			if (!lstat(at(b, name[gone[i]]), &o) || errno != ENOENT) FAIL("%s is still found", at(b, name[gone[i]]));
		if (!has(at(b, name[2]), 3)) FAIL("%s has not what its follower has", at(b, name[2]));
		TRY("the directory made again", mkdir(at(b, name[0]), 0700));
		TRY("a file in it", make(at(b, name[1]), 4, SIZE, 0600));
		if (!has(at(a, name[1]), 4)) FAIL("%s is not the new one", at(a, name[1]));
		TRY("its removal", unlink(at(b, name[1])) || rmdir(at(b, name[0])));
	} else {
		TRY("umount", umount(at(b, "")));
		mount_dev(b);
	}
	others(0);
	if (!has(at(a, name[2]), 3)) FAIL("%s lost its data", at(a, name[2]));
	TRY("unlink of the file", unlink(at(a, name[2])));
}

/* 300 MB pass through a name both mounts see */
static void memory_back(int a, int b)
{
	struct sysinfo was, is;
	struct stat st;
	sysinfo(&was);
	for (int i = 0; i < 300 && !fails; i++) {
		TRY("a large file", make(at(a, "tw.big"), i, 1000000, 0600));
		TRY("a look at it", stat(at(b, "tw.big"), &st));
		TRY("its removal", unlink(at(a, "tw.big")));
		if (!stat(at(b, "tw.big"), &st)) FAIL("a removed file is found through the other mount");
	}
	sysinfo(&is);
	double lost = ((double)was.freeram - (double)is.freeram) * is.mem_unit / 1e6;
	if (lost > 100) FAIL("removed files keep %.0f MB", lost);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	mkdir("/tmp", 01777);
	mkdir(BASE, 0700); mkdir(BASE "/0", 0700); mkdir(BASE "/1", 0700); mkdir(BASE "/x", 0700);
	mount_dev(0);
	mount_dev(1);
	TRY("mount of tmpfs", mount("none", BASE "/x", "tmpfs", 0, NULL));
	if (fails) { puts("FAIL"); return 1; }
	for (int m = 0; m < 2; m++) {
		mount_goes(m, !m);
		names_go(m, !m, 1);
		names_go(m, !m, 0);
		memory_back(m, !m);
	}
	TRY("umount at the end", umount(BASE "/0") || umount(BASE "/1") || umount(BASE "/x"));
	TRY("rmdir at the end", rmdir(BASE "/0") || rmdir(BASE "/1") || rmdir(BASE "/x") || rmdir(BASE));
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
