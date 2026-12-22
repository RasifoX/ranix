/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A read-only mount protects its files, directories and links. A device, a FIFO
 * and a socket on it still open for writing (a service with a private /dev has
 * it read-only and writes to /dev/null), by open, O_CREAT, O_TRUNC, access,
 * io_uring and /proc/self/fd alike; nothing is made there and no mode or owner
 * changes. An open device does not keep the mount from going read-only. Run as
 * root. Prints OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/io_uring.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/un.h>
#include <unistd.h>

static int bad;

static void is(const char *what, long r, int want)
{
	int e = r < 0 ? errno : 0;
	if (e == want) return;
	printf("FAIL %s: %s, want %s\n", what, strerror(e), strerror(want));
	bad = 1;
}

static void opens(const char *path, int flags, int want)
{
	char what[80];
	snprintf(what, sizeof what, "open %s flags %#o", path, flags);
	int fd = open(path, flags | O_NONBLOCK, 0600);
	is(what, fd, want);
	if (fd >= 0) close(fd);
}

/* openat through a ring: 1 when there is no ring here, or none that opens */
static int ring_open(const char *path, int flags, int want)
{
	struct io_uring_params p;
	memset(&p, 0, sizeof p);
	int fd = syscall(SYS_io_uring_setup, 2, &p);
	if (fd < 0) return 1;
	size_t sl = p.sq_off.array + p.sq_entries * 4, cl = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
	char *sq = mmap(0, sl, PROT_READ | PROT_WRITE, MAP_SHARED, fd, IORING_OFF_SQ_RING);
	char *cq = mmap(0, cl, PROT_READ | PROT_WRITE, MAP_SHARED, fd, IORING_OFF_CQ_RING);
	struct io_uring_sqe *e = mmap(0, p.sq_entries * sizeof *e, PROT_READ | PROT_WRITE, MAP_SHARED, fd, IORING_OFF_SQES);
	if (sq == MAP_FAILED || cq == MAP_FAILED || e == MAP_FAILED) { perror("FAIL ring mmap"); bad = 1; close(fd); return 0; }
	memset(e, 0, sizeof *e);
	e->opcode = IORING_OP_OPENAT;
	e->fd = AT_FDCWD;
	e->addr = (unsigned long)path;
	e->open_flags = flags;
	*(unsigned *)(sq + p.sq_off.array) = 0;
	__atomic_store_n((unsigned *)(sq + p.sq_off.tail), 1, __ATOMIC_RELEASE);
	if (syscall(SYS_io_uring_enter, fd, 1, 1, IORING_ENTER_GETEVENTS, NULL, 0) != 1) { perror("FAIL ring enter"); bad = 1; }
	else {
		int r = ((struct io_uring_cqe *)(cq + p.cq_off.cqes))->res;
		if (r == -EINVAL) { close(fd); return 1; }
		errno = r < 0 ? -r : 0;
		char what[80];
		snprintf(what, sizeof what, "io_uring open %s", path);
		is(what, r < 0 ? -1 : 0, want);
		if (r >= 0) close(r);
	}
	close(fd);
	return 0;
}

int main(void)
{
	char d[] = "/tmp/rodevXXXXXX", src[40], ro[40], link[64];
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) || !mkdtemp(d)) { perror("FAIL setup"); return 1; }
	snprintf(src, sizeof src, "%s/src", d);
	snprintf(ro, sizeof ro, "%s/ro", d);
	mkdir(src, 0755);
	mkdir(ro, 0755);
	is("tmpfs", mount("none", src, "tmpfs", 0, ""), 0);
	if (chdir(src)) { perror("FAIL chdir"); return 1; }
	int fd = open("file", O_CREAT | O_WRONLY, 0644);
	is("write", write(fd, "keep", 4), 0);
	close(fd);
	is("mknod", mknod("null", S_IFCHR | 0666, makedev(1, 3)), 0);
	is("mkfifo", mkfifo("fifo", 0666), 0);
	is("symlink", symlink("null", "to-null"), 0);
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	strcpy(a.sun_path, "sock");
	is("bind", bind(s, (void *)&a, sizeof a), 0);
	is("listen", listen(s, 1), 0);
	is("bind mount", mount(src, ro, NULL, MS_BIND, NULL), 0);
	if (chdir(ro)) { perror("FAIL chdir"); return 1; }
	int held = open("null", O_WRONLY);
	is("read-only with a device open for writing", mount(NULL, ro, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY, NULL), 0);
	is("write to it", write(held, "x", 1), 0);
	close(held);

	for (int whole = 0; whole < 2; whole++) {   /* this mount read-only, then the filesystem too */
		if (whole) is("the filesystem read-only", mount(NULL, src, NULL, MS_REMOUNT | MS_RDONLY, NULL), 0);
		opens("null", O_WRONLY, 0);
		opens("null", O_RDWR, 0);
		opens("to-null", O_WRONLY | O_CREAT | O_TRUNC, 0);   /* the shell's > */
		opens("null", O_RDONLY | O_TRUNC, 0);
		opens("null", O_WRONLY | O_CREAT | O_EXCL, EEXIST);
		opens("fifo", O_RDWR, 0);
		opens("file", O_RDONLY, 0);
		opens("file", O_WRONLY, EROFS);
		opens("file", O_RDWR, EROFS);
		opens("file", O_RDONLY | O_TRUNC, EROFS);
		opens("file", O_RDONLY | O_CREAT, 0);                /* it is there: nothing to make */
		opens("file", O_WRONLY | O_CREAT | O_EXCL, EEXIST);
		opens("new", O_RDONLY | O_CREAT, EROFS);
		opens("new", O_WRONLY | O_CREAT | O_EXCL, EROFS);
		opens("new", O_WRONLY, ENOENT);
		opens("no/new", O_WRONLY | O_CREAT, ENOENT);
		opens(".", O_RDWR | O_TMPFILE, EROFS);
		opens(".", O_WRONLY, EISDIR);
		is("access null", access("null", W_OK), 0);
		is("access fifo", access("fifo", W_OK), 0);
		is("access sock", access("sock", W_OK), 0);
		is("access file", access("file", W_OK), EROFS);
		is("access .", access(".", W_OK), EROFS);
		is("faccessat link", faccessat(AT_FDCWD, "to-null", W_OK, AT_SYMLINK_NOFOLLOW), EROFS);
		is("truncate file", truncate("file", 0), EROFS);
		is("truncate null", truncate("null", 0), EINVAL);
		is("truncate .", truncate(".", 0), EISDIR);
		is("chmod null", chmod("null", 0600), EROFS);
		is("chown null", chown("null", 1, 1), EROFS);
		is("mknod there", mknod("new", S_IFIFO | 0600, 0), EROFS);
		if (ring_open("null", O_WRONLY, 0)) puts("no openat through io_uring here, not checked");
		else ring_open("file", O_WRONLY, EROFS);
		int c = socket(AF_UNIX, SOCK_STREAM, 0);
		if (!whole) is("connect", connect(c, (void *)&a, sizeof a), 0);
		close(c);
		static const char *const again[] = { "null", "fifo", "file" };
		for (int i = 0; i < 3; i++) {
			fd = open(again[i], O_RDONLY | O_NONBLOCK);
			snprintf(link, sizeof link, "/proc/self/fd/%d", fd);
			opens(link, i == 1 ? O_RDWR : O_WRONLY, i == 2 ? EROFS : 0);
			close(fd);
		}
	}
	struct stat st;
	if (stat("file", &st) || st.st_size != 4) { puts("FAIL the file changed"); bad = 1; }
	if (chdir("/")) bad = 1;
	umount2(ro, MNT_DETACH);
	umount2(src, MNT_DETACH);
	rmdir(ro);
	rmdir(src);
	rmdir(d);
	if (!bad) puts("OK");
	return bad;
}
