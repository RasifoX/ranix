/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A loop device on a loop device: a disk image inside a disk image, as
 * losetup and mount -o loop make them.
 *
 *   ends     the upper one's last close, its LOOP_CLR_FD and its
 *            LOOP_CHANGE_FD let the lower one go too, and none of them waits
 *            for itself
 *   refused  a device on itself, on one that stands on it, and on one
 *            without a file
 *   deep     many on top of each other: what is written on top is in the
 *            file, what the file has is read on top, and the last close
 *            takes them all down
 *   joined   two such stacks made one by LOOP_CHANGE_FD: the top reads what the
 *            other's file has, or the kernel refuses and the stack is as it was
 *
 * test_loopstack deep N: only the last part, N of them at most. Prints OK or
 * FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define IMG   "/tmp/loopstack.img"
#define IMG2  "/tmp/loopstack.im2"
#define SIZE  (4 << 20)
#define DEEP  40     /* asked for; a kernel may stop before, but not before ENOUGH */
#define ENOUGH 8

static int ctl;
static volatile int *fails, *most;   /* most: how many on each other the kernel said is the end, 0 if it did not */
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); ++*fails; } while (0)

static int image(const char *path)
{
	int f = open(path, O_CREAT | O_RDWR | O_TRUNC | O_CLOEXEC, 0600);
	if (f < 0 || ftruncate(f, SIZE)) { FAIL("%s: %s", path, strerror(errno)); exit(1); }
	return f;
}

/* A loop device without a file, open; its number in n. */
static int free_loop(int *n, int how)
{
	char dev[32];
	*n = ioctl(ctl, LOOP_CTL_GET_FREE);
	snprintf(dev, sizeof dev, "/dev/loop%d", *n);
	for (int i = 0; i < 100; i++) {
		int d = open(dev, how | O_CLOEXEC);
		if (d >= 0) return d;
		usleep(10000);   /* its node may come a moment later */
	}
	FAIL("open %s: %s", dev, strerror(errno));
	exit(1);
}

static int put_on(int d, int fd, unsigned flags)
{
	struct loop_config c;
	memset(&c, 0, sizeof c);
	c.fd = (unsigned)fd;
	c.info.lo_flags = flags;
	return ioctl(d, LOOP_CONFIGURE, &c);
}

/* The devices in n[] have no file any more, the first of them to begin with:
 * that one is what GET_FREE gives then, and asking so opens nothing (a look
 * through the node would be one more last close). Linux lets go a moment later. */
static void gone(const char *what, const int *n, int count)
{
	int k = -1;
	for (int i = 0; i < 300 && (k = ioctl(ctl, LOOP_CTL_GET_FREE)) != n[0]; i++) usleep(10000);
	if (k != n[0]) { FAIL("%s: loop%d still has its file", what, n[0]); return; }
	for (int j = 1; j < count; j++) {
		char dev[32];
		struct loop_info64 li;
		int bound = 1;
		snprintf(dev, sizeof dev, "/dev/loop%d", n[j]);
		for (int i = 0; i < 300 && bound; i++) {
			int d = open(dev, O_RDONLY | O_CLOEXEC);
			bound = d < 0 ? errno != ENXIO : !(ioctl(d, LOOP_GET_STATUS64, &li) < 0 && errno == ENXIO);
			if (d >= 0) close(d);
			if (bound) usleep(10000);
		}
		if (bound) FAIL("%s: %s still has its file", what, dev);
	}
}

/* What is written on top is in the file, and what the file has is read on top. */
static void data(const char *what, int top, int img)
{
	static char a[4096], b[4096];
	for (int i = 0; i < 4096; i++) a[i] = (char)(i * 7 + 3);
	if (pwrite(top, a, sizeof a, 1 << 20) != sizeof a) FAIL("%s: write: %s", what, strerror(errno));
	if (fsync(top)) FAIL("%s: fsync: %s", what, strerror(errno));
	if (pread(img, b, sizeof b, 1 << 20) != sizeof b || memcmp(a, b, sizeof a)) FAIL("%s: the file has not what was written on top", what);
	for (int i = 0; i < 4096; i++) a[i] = (char)(i * 13 + 1);
	if (pwrite(img, a, sizeof a, 2 << 20) != sizeof a) FAIL("%s: write to the file: %s", what, strerror(errno));
	if (pread(top, b, sizeof b, 2 << 20) != sizeof b || memcmp(a, b, sizeof a)) FAIL("%s: the top has not what the file has", what);
}

enum { CLOSE, CLEAR, CHANGE };

static void ends(const char *what, int how)
{
	int img = image(IMG), n[2];
	int low = free_loop(&n[0], O_RDWR);
	if (put_on(low, img, LO_FLAGS_AUTOCLEAR)) { FAIL("%s: a file: %s", what, strerror(errno)); return; }
	int top = free_loop(&n[1], O_RDWR);
	if (put_on(top, low, (how == CLOSE ? LO_FLAGS_AUTOCLEAR : 0) | (how == CHANGE ? LO_FLAGS_READ_ONLY : 0))) {
		FAIL("%s: a loop device: %s", what, strerror(errno));
		return;
	}
	close(low);   /* the upper one's file is the only one that holds it now */
	if (how != CHANGE) data(what, top, img);
	if (how == CLEAR && ioctl(top, LOOP_CLR_FD, 0)) FAIL("%s: LOOP_CLR_FD: %s", what, strerror(errno));
	if (how == CHANGE) {
		int img2 = image(IMG2);
		if (ioctl(top, LOOP_CHANGE_FD, img2)) FAIL("%s: a file for a loop device: %s", what, strerror(errno));
		gone(what, n, 1);
		low = free_loop(&n[0], O_RDWR);
		if (put_on(low, img2, LO_FLAGS_AUTOCLEAR)) FAIL("%s: a file: %s", what, strerror(errno));
		if (ioctl(top, LOOP_CHANGE_FD, low)) FAIL("%s: a loop device for a file: %s", what, strerror(errno));
		close(low);
		close(img2);
		ioctl(top, LOOP_CLR_FD, 0);
	}
	close(top);
	gone(what, n, 2);
	close(img);
}

static void ends_close(void)  { ends("last close", CLOSE); }
static void ends_clear(void)  { ends("LOOP_CLR_FD", CLEAR); }
static void ends_change(void) { ends("LOOP_CHANGE_FD", CHANGE); }

static void want(const char *what, int r, int err)
{
	int e = errno;
	if (r == 0) FAIL("%s: taken", what);
	else if (e != err) FAIL("%s: %s, want %s", what, strerror(e), strerror(err));
}

static void refused(void)
{
	int img = image(IMG), n[2];
	int low = free_loop(&n[0], O_RDWR);
	want("a device on itself", put_on(low, low, 0), EBADF);
	want("no such descriptor", put_on(low, 999, 0), EBADF);
	want("another file for one without a file", ioctl(low, LOOP_CHANGE_FD, img), ENXIO);
	if (put_on(low, img, LO_FLAGS_READ_ONLY)) { FAIL("refused: a file: %s", strerror(errno)); return; }
	int top = free_loop(&n[1], O_RDWR);
	want("a second file", put_on(low, top, 0), EBUSY);
	want("no such descriptor for one with a file", put_on(low, 999, 0), EBADF);
	if (put_on(top, low, 0)) FAIL("refused: a loop device: %s", strerror(errno));
	want("a device on the one that stands on it", ioctl(low, LOOP_CHANGE_FD, top), EBADF);
	if (ioctl(top, LOOP_CLR_FD, 0)) FAIL("refused: LOOP_CLR_FD: %s", strerror(errno));
	if (ioctl(low, LOOP_CLR_FD, 0)) FAIL("refused: LOOP_CLR_FD: %s", strerror(errno));
	want("a device on one without a file", put_on(top, low, 0), EINVAL);
	close(top);
	close(low);
	close(img);
}

static int deepest = DEEP;

static void deep(void)
{
	int img = image(IMG), under = img, fd[64], n[64], k = 0, why = 0;
	for (; k < deepest; k++) {
		fd[k] = free_loop(&n[k], O_RDWR);
		if (put_on(fd[k], under, LO_FLAGS_AUTOCLEAR)) { why = errno; close(fd[k]); break; }
		under = fd[k];
	}
	printf("deep: %d on each other%s%s\n", k, why ? ", then " : "", why ? strerror(why) : "");
	fflush(stdout);
	if (k < (deepest < ENOUGH ? deepest : ENOUGH)) { FAIL("deep: only %d", k); return; }
	if (why == ELOOP) *most = k;
	for (int i = 0; i < k - 1; i++) close(fd[i]);
	data("deep", under, img);
	close(under);
	gone("deep", n, k);
	close(img);
}

/* The lowest of up devices is put on the top of low others. */
static void join(int up, int low)
{
	int img[2] = { image(IMG), image(IMG2) }, fd[32], n[32], all = up + low;
	char what[32], b[4096];
	snprintf(what, sizeof what, "%d on %d", up, low);
	for (int i = 0; i < 2; i++) {
		memset(b, 'a' + i, sizeof b);
		if (pwrite(img[i], b, sizeof b, 1 << 20) != sizeof b) FAIL("%s: write: %s", what, strerror(errno));
	}
	for (int k = 0; k < all; k++) {
		fd[k] = free_loop(&n[k], O_RDONLY);
		if (put_on(fd[k], k == 0 ? img[0] : k == up ? img[1] : fd[k - 1], LO_FLAGS_READ_ONLY | LO_FLAGS_AUTOCLEAR)) {
			FAIL("%s: device %d: %s", what, k, strerror(errno));
			return;
		}
	}
	int no = ioctl(fd[0], LOOP_CHANGE_FD, fd[all - 1]) ? errno : 0;
	printf("joined: %s: %s\n", what, no ? strerror(no) : "one stack");
	fflush(stdout);
	if (no && (no != ELOOP || all <= ENOUGH)) FAIL("%s: %s", what, strerror(no));
	if (!no && *most && all > *most) FAIL("%s: taken, though %d is the end", what, *most);
	char is = no ? 'a' : 'b';
	if (pread(fd[up - 1], b, sizeof b, 1 << 20) != sizeof b || b[0] != is || b[4095] != is) FAIL("%s: read on top: not what %s has", what, no ? IMG : IMG2);
	for (int k = 0; k < all; k++) if (k != up - 1) close(fd[k]);
	close(fd[up - 1]);
	gone(what, n, all);
	close(img[0]);
	close(img[1]);
}

static void joined(void) { join(4, 4); join(5, 4); join(1, 8); join(8, 1); join(8, 7); join(8, 8); }

/* A part that never ends is a task nothing can kill: it is left where it is. */
static int part(const char *name, void (*f)(void))
{
	pid_t k = fork();
	if (k == 0) { f(); exit(0); }
	for (int i = 0; i < 2000; i++) {
		int st;
		if (waitpid(k, &st, WNOHANG) == k) {
			if (st) FAIL("%s: ended with %#x", name, st);
			return 0;
		}
		usleep(10000);
	}
	kill(k, SIGKILL);
	FAIL("%s: still at it after 20 s", name);
	return -1;
}

int main(int argc, char **argv)
{
	fails = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	most = fails + 1;
	ctl = open("/dev/loop-control", O_RDWR | O_CLOEXEC);
	if (ctl < 0) { printf("FAIL /dev/loop-control: %s\n", strerror(errno)); return 1; }
	if (argc == 3 && !strcmp(argv[1], "deep")) {
		deepest = atoi(argv[2]);
		if (deepest < 1 || deepest > 64) { printf("usage: test_loopstack [deep 1..64]\n"); return 2; }
		part("deep", deep);
	} else if (part("last close", ends_close) == 0 && part("LOOP_CLR_FD", ends_clear) == 0 &&
	           part("LOOP_CHANGE_FD", ends_change) == 0 && part("refused", refused) == 0 &&
	           part("deep", deep) == 0) {
		part("joined", joined);
	}
	unlink(IMG);
	unlink(IMG2);
	printf("%s\n", *fails ? "FAIL" : "OK");
	return *fails != 0;
}
