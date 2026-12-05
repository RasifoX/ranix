/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Cases from LTP that Ranix failed and Linux passes: epoll_ctl on files
 * without a poll method (epoll_ctl06), fchownat flag check (fchownat03), execve
 * with an empty argv (execve06), execveat flags and ELOOP (execveat02),
 * FS_IOC_FIEMAP (ioctl_fiemap01), and as root BLKROSET and the loop/ files in
 * sysfs (ioctl04, ioctl_loop01/02). Cases that need root or a feature the
 * running kernel lacks print a NOTE and are skipped. Prints OK last. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL: " __VA_ARGS__); puts(""); fails++; } while (0)
#define NOTE(...) do { printf("NOTE: " __VA_ARGS__); puts(""); } while (0)

static int epoll_add(int fd)
{
	int ep = epoll_create1(0);
	struct epoll_event ev = { .events = EPOLLIN };
	int r = epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
	int e = errno;
	close(ep);
	errno = e;
	return r;
}

static void test_epoll(void)
{
	int m = memfd_create("x", 0), z = open("/dev/zero", O_RDONLY);
	int ev = eventfd(0, 0), p[2], rf = open("/proc/self/exe", O_RDONLY);
	if (pipe(p)) { FAIL("pipe"); return; }
	if (m >= 0 && (epoll_add(m) == 0 || errno != EPERM)) FAIL("epoll_ctl on memfd: %d", errno);
	if (z >= 0 && (epoll_add(z) == 0 || errno != EPERM)) FAIL("epoll_ctl on /dev/zero: %d", errno);
	if (rf >= 0 && (epoll_add(rf) == 0 || errno != EPERM)) FAIL("epoll_ctl on a regular file: %d", errno);
	if (epoll_add(p[0]) != 0) FAIL("epoll_ctl on a pipe: %d", errno);
	if (epoll_add(ev) != 0) FAIL("epoll_ctl on an eventfd: %d", errno);
	close(m); close(z); close(ev); close(rf); close(p[0]); close(p[1]);
}

static void test_fchownat(void)
{
	char t[] = "/tmp/ltpsXXXXXX";
	int fd = mkstemp(t);
	if (fd < 0) { NOTE("no temp file"); return; }
	int d = open("/tmp", O_RDONLY | O_DIRECTORY);
	/* 65534: not our id; the flags must be refused before ownership is looked at */
	long r = syscall(SYS_fchownat, d, t + 5, 65534, 0, 9999);
	if (r != -1 || errno != EINVAL) FAIL("fchownat bad flags: %ld errno %d, wanted EINVAL", r, errno);
	close(fd); close(d); unlink(t);
}

static int kernel_before(int maj, int min)
{
	struct utsname u;
	int a = 0, b = 0;
	uname(&u);
	sscanf(u.release, "%d.%d", &a, &b);
	return a < maj || (a == maj && b < min);
}

static void test_execve(char *self)
{
	if (kernel_before(5, 18)) { NOTE("execve with empty argv: kernel before 5.18, skipped"); return; }
	pid_t c = fork();
	if (c == 0) {
		char *av[] = { NULL }, *ev[] = { "LTPSMALL_CHILD=1", NULL };
		execve(self, av, ev);
		_exit(120);
	}
	int st;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) FAIL("execve with empty argv: status 0x%x (child wants argc == 1)", st);
}

static void test_execveat(void)
{
	char d[] = "/tmp/ltpsdXXXXXX", ln[64];
	if (!mkdtemp(d)) { NOTE("no temp dir"); return; }
	snprintf(ln, sizeof(ln), "%s/lnk", d);
	if (symlink("/bin/true", ln)) { NOTE("no symlink"); return; }
	char *av[] = { "true", NULL }, *ev[] = { NULL };
	int dfd = open(d, O_RDONLY | O_DIRECTORY), ffd = open("/bin/true", O_RDONLY);
	long r;
	errno = 0; r = syscall(SYS_execveat, AT_FDCWD, ln, av, ev, AT_SYMLINK_NOFOLLOW);
	if (r != -1 || errno != ELOOP) FAIL("execveat NOFOLLOW symlink: %ld errno %d, wanted ELOOP", r, errno);
	errno = 0; r = syscall(SYS_execveat, AT_FDCWD, "/bin/true", av, ev, 9999);
	if (r != -1 || errno != EINVAL) FAIL("execveat bad flags: errno %d, wanted EINVAL", errno);
	errno = 0; r = syscall(SYS_execveat, 1234, "lnk", av, ev, 0);
	if (r != -1 || errno != EBADF) FAIL("execveat bad dirfd: errno %d, wanted EBADF", errno);
	errno = 0; r = syscall(SYS_execveat, ffd, "lnk", av, ev, 0);
	if (r != -1 || errno != ENOTDIR) FAIL("execveat file dirfd: errno %d, wanted ENOTDIR", errno);
	close(dfd); close(ffd); unlink(ln); rmdir(d);
}

static void test_fiemap(void)
{
	const char *dir = getenv("LTPSMALL_DIR");
	char path[128];
	snprintf(path, sizeof(path), "%s/ltps_fm.%d", dir ? dir : "/var/tmp", (int)getpid());
	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
	if (fd < 0) { NOTE("fiemap: cannot create %s", path); return; }
	static char buf[8192];
	memset(buf, 'a', sizeof(buf));
	if (write(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) { FAIL("fiemap: write"); goto out; }
	fsync(fd);
	struct { struct fiemap fm; struct fiemap_extent ex[4]; } q;
	memset(&q, 0, sizeof(q));
	q.fm.fm_length = ~0ULL;
	q.fm.fm_flags = FIEMAP_FLAG_SYNC;
	q.fm.fm_extent_count = 4;
	if (ioctl(fd, FS_IOC_FIEMAP, &q) != 0) { NOTE("fiemap: %s on %s, skipped", strerror(errno), path); goto out; }
	if (q.fm.fm_mapped_extents < 1) { NOTE("fiemap: no extents (filesystem without allocation here)"); goto out; }
	struct fiemap_extent *e = &q.ex[q.fm.fm_mapped_extents - 1];
	if (q.ex[0].fe_logical != 0) FAIL("fiemap: first logical %llu", (unsigned long long)q.ex[0].fe_logical);
	if (q.ex[0].fe_physical <= 1) FAIL("fiemap: physical %llu", (unsigned long long)q.ex[0].fe_physical);
	if (q.ex[0].fe_length == 0 || (q.ex[0].fe_length & 511)) FAIL("fiemap: length %llu", (unsigned long long)q.ex[0].fe_length);
	if (!(e->fe_flags & FIEMAP_EXTENT_LAST)) FAIL("fiemap: the final extent lacks LAST");
	uint64_t sum = 0;
	for (unsigned i = 0; i < q.fm.fm_mapped_extents; i++) sum += q.ex[i].fe_length;
	if (sum < sizeof(buf)) FAIL("fiemap: %llu bytes mapped of %zu", (unsigned long long)sum, sizeof(buf));
	/* count 0 asks only how many */
	memset(&q, 0, sizeof(q));
	q.fm.fm_length = ~0ULL;
	if (ioctl(fd, FS_IOC_FIEMAP, &q) != 0 || q.fm.fm_mapped_extents < 1) FAIL("fiemap: count query");
out:
	close(fd);
	unlink(path);
}

static int sysfs_read(const char *dev, const char *attr, char *out, size_t n)
{
	char p[128];
	snprintf(p, sizeof(p), "/sys/block/%s/loop/%s", dev, attr);
	int fd = open(p, O_RDONLY);
	if (fd < 0) return -1;
	ssize_t r = read(fd, out, n - 1);
	close(fd);
	out[r > 0 ? r : 0] = 0;
	return (int)r;
}

static void test_loop(void)
{
	if (geteuid()) { NOTE("loop/BLKROSET: not root, skipped"); return; }
	int ctl = open("/dev/loop-control", O_RDWR);
	if (ctl < 0) { NOTE("loop: no /dev/loop-control, skipped"); return; }
	int n = ioctl(ctl, LOOP_CTL_GET_FREE);
	close(ctl);
	char dev[32], node[48], img[] = "/tmp/ltpsimgXXXXXX", v[256];
	snprintf(dev, sizeof(dev), "loop%d", n);
	snprintf(node, sizeof(node), "/dev/%s", dev);
	int ifd = mkstemp(img);
	if (n < 0 || ifd < 0 || ftruncate(ifd, 1 << 20)) { NOTE("loop: setup failed"); return; }
	int lfd = open(node, O_RDWR);
	if (lfd < 0 || ioctl(lfd, LOOP_SET_FD, ifd)) { NOTE("loop: cannot bind"); return; }
	if (sysfs_read(dev, "partscan", v, sizeof(v)) < 0) FAIL("no %s/loop/partscan", dev);
	else if (strcmp(v, "0\n")) FAIL("partscan reads %s", v);
	if (sysfs_read(dev, "backing_file", v, sizeof(v)) < 0) FAIL("no %s/loop/backing_file", dev);
	else if (strcmp(v, strcat(strcpy(node, img), "\n"))) FAIL("backing_file reads %s", v);
	if (sysfs_read(dev, "offset", v, sizeof(v)) < 0 || strcmp(v, "0\n")) FAIL("offset");
	/* BLKROSET: set, read back, clear */
	int one = 1, zero = 0, got = 7;
	if (ioctl(lfd, BLKROSET, &one) || ioctl(lfd, BLKROGET, &got) || got != 1) FAIL("BLKROSET 1: errno %d", errno);
	if (ioctl(lfd, BLKROSET, &zero) || ioctl(lfd, BLKROGET, &got) || got != 0) FAIL("BLKROSET 0: errno %d", errno);
	ioctl(lfd, LOOP_CLR_FD, 0);
	if (sysfs_read(dev, "partscan", v, sizeof(v)) >= 0) FAIL("loop/ still there once unbound");
	close(lfd); close(ifd); unlink(img);
}

int main(int argc, char **argv)
{
	if (getenv("LTPSMALL_CHILD")) return !(argc == 1 && argv[0] && argv[0][0] == 0);
	test_epoll();
	test_fchownat();
	char self[4096];
	test_execve(realpath(argv[0], self) ? self : "/bin/test_ltpsmall");
	test_execveat();
	test_fiemap();
	test_loop();
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
