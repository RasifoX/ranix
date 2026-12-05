/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Cases from LTP that Ranix failed and Linux passes: alarm's rounded return
 * (alarm05, alarm06), "." in a directory the caller cannot search (realpath01),
 * umount and mount errors (umount02, umount2_02, mount02), FS_IOC_GETFLAGS and
 * the immutable/append-only flags (setxattr03, unlink09), BLKRAGET/BLKRASET
 * (ioctl06), the random device's ioctls (ioctl07) and /proc/sys/kernel/keys
&, a block device or a feature the running
 * kernel lacks print a NOTE and are skipped. Prints OK last. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/random.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

/* <linux/fs.h> clashes with <sys/mount.h>: the numbers by hand */
#define FS_IOC_GETFLAGS _IOR('f', 1, long)
#define FS_IOC_SETFLAGS _IOW('f', 2, long)
#define FS_IMMUTABLE_FL 0x10
#define FS_APPEND_FL    0x20
#define BLKRASET        _IO(0x12, 98)
#define BLKRAGET        _IO(0x12, 99)

static int fails;

#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
	printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static void test_alarm(void)
{
	/* the remaining time rounds to the nearest second, never to 0 while any is left */
	alarm(10);
	unsigned r = alarm(1);
	CHECK(r == 10, "alarm(1) after alarm(10) gave %u", r);
	alarm(2);
	r = alarm(0);
	CHECK(r == 2, "alarm(0) after alarm(2) gave %u", r);
	alarm(1);
	usleep(600000);
	r = alarm(0);
	CHECK(r == 1, "0.4 s left gave %u", r);
	alarm(1);
	usleep(300000);
	r = alarm(0);
	CHECK(r == 1, "0.7 s left gave %u", r);
}

/* "." walks through the cwd's search permission as any other name does */
static void test_dot_search(void)
{
	if (geteuid() == 0) { puts("NOTE: dot search needs a non-root user, skipped"); return; }
	char tmpl[] = "/tmp/ltps2.XXXXXX";
	char *d = mkdtemp(tmpl);
	CHECK(d != NULL, "mkdtemp");
	if (!d) return;
	char old[256];
	CHECK(getcwd(old, sizeof old) != NULL, "getcwd");
	if (chdir(d)) { CHECK(0, "chdir"); return; }
	chmod(d, 0);
	int fd = open(".", O_PATH | O_CLOEXEC);
	CHECK(fd < 0 && errno == EACCES, "open(\".\") in an unsearchable cwd: %d errno %d", fd, errno);
	if (fd >= 0) close(fd);
	struct stat st;
	CHECK(stat(".", &st) < 0 && errno == EACCES, "stat(\".\") errno %d", errno);
	chmod(d, 0700);
	fd = open(".", O_PATH | O_CLOEXEC);
	CHECK(fd >= 0, "open(\".\") once searchable again: errno %d", errno);
	if (fd >= 0) close(fd);
	if (chdir(old)) fails++;
	rmdir(d);
}

static void test_mount(void)
{
	if (geteuid() != 0) { puts("NOTE: mount/umount cases need root, skipped"); return; }
	char tmpl[] = "/tmp/ltps2m.XXXXXX";
	char *d = mkdtemp(tmpl);
	CHECK(d != NULL, "mkdtemp");
	if (!d) return;
	CHECK(umount2("/tmp/ltps2m.nonexistent/x", 0) < 0 && errno == ENOENT, "umount of nothing: errno %d", errno);
	CHECK(umount2(d, 0) < 0 && errno == EINVAL, "umount of a plain directory: errno %d", errno);
	CHECK(mount("none", "/tmp/ltps2m.nonexistent", "tmpfs", 0, NULL) < 0 && errno == ENOENT,
	      "mount on nothing: errno %d", errno);
	if (mount("none", d, "tmpfs", 0, NULL)) { printf("NOTE: no tmpfs mount (%d), skipped\n", errno); rmdir(d); return; }
	CHECK(umount2(d, MNT_EXPIRE | MNT_FORCE) < 0 && errno == EINVAL, "EXPIRE|FORCE: errno %d", errno);
	CHECK(umount2(d, MNT_EXPIRE | MNT_DETACH) < 0 && errno == EINVAL, "EXPIRE|DETACH: errno %d", errno);
	CHECK(umount2(d, MNT_EXPIRE) < 0 && errno == EAGAIN, "first EXPIRE: errno %d", errno);
	CHECK(umount2(d, MNT_EXPIRE) == 0, "second EXPIRE: errno %d", errno);
	CHECK(umount2(d, 0) < 0 && errno == EINVAL, "umount once gone: errno %d", errno);
	rmdir(d);
}

/* a new name: create it (the directory cases) */
static int create_one(const char *p)
{
	int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0644);
	if (fd < 0) return -1;
	int r = write(fd, "x", 1);
	close(fd);
	return r;
}

static int write_all(const char *p, const char *s)
{
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	int r = write(fd, s, strlen(s));
	close(fd);
	return r;
}

/* chattr +i / +a through the ioctl and what they refuse; needs a filesystem
 * that has the flags and CAP_LINUX_IMMUTABLE (root) */
static void test_inode_flags(void)
{
	char name[] = "ltps2.flags.XXXXXX";
	int fd = mkstemp(name);
	CHECK(fd >= 0, "mkstemp");
	if (fd < 0) return;
	int fl = -1;
	if (ioctl(fd, FS_IOC_GETFLAGS, &fl) < 0) {
		printf("NOTE: FS_IOC_GETFLAGS: errno %d, filesystem has no flags, skipped\n", errno);
		close(fd); unlink(name); return;
	}
	CHECK(fl >= 0 && !(fl & (FS_IMMUTABLE_FL | FS_APPEND_FL)), "fresh file has flags %#x", fl);
	int want = fl | FS_IMMUTABLE_FL;
	if (geteuid() != 0) {
		CHECK(ioctl(fd, FS_IOC_SETFLAGS, &want) < 0 && errno == EPERM, "SETFLAGS immutable as non-root: errno %d", errno);
		puts("NOTE: immutable/append enforcement needs root, skipped");
		close(fd); unlink(name); return;
	}
	if (ioctl(fd, FS_IOC_SETFLAGS, &want) < 0) { printf("NOTE: SETFLAGS: errno %d, skipped\n", errno); close(fd); unlink(name); return; }
	fl = 0;
	CHECK(ioctl(fd, FS_IOC_GETFLAGS, &fl) == 0 && (fl & FS_IMMUTABLE_FL), "immutable not read back");
	CHECK(write(fd, "x", 1) < 0 && errno == EPERM, "write to immutable: errno %d", errno);
	CHECK(open(name, O_WRONLY) < 0 && errno == EPERM, "open immutable for write: errno %d", errno);
	CHECK(truncate(name, 0) < 0 && errno == EPERM, "truncate immutable: errno %d", errno);
	CHECK(unlink(name) < 0 && errno == EPERM, "unlink immutable: errno %d", errno);
	CHECK(rename(name, "ltps2.renamed") < 0 && errno == EPERM, "rename immutable: errno %d", errno);
	CHECK(link(name, "ltps2.link") < 0 && errno == EPERM, "link immutable: errno %d", errno);
	CHECK(chmod(name, 0600) < 0 && errno == EPERM, "chmod immutable: errno %d", errno);
	CHECK(chown(name, 0, 0) < 0 && errno == EPERM, "chown immutable: errno %d", errno);
	CHECK(setxattr(name, "user.t", "v", 1, 0) < 0 && errno == EPERM, "setxattr immutable: errno %d", errno);
	CHECK(open(name, O_RDONLY) >= 0, "open immutable for reading: errno %d", errno);
	want = FS_APPEND_FL;
	CHECK(ioctl(fd, FS_IOC_SETFLAGS, &want) == 0, "immutable to append: errno %d", errno);
	CHECK(write_all(name, "x") < 0 && errno == EPERM, "open append-only without O_APPEND: errno %d", errno);
	int afd = open(name, O_WRONLY | O_APPEND);
	CHECK(afd >= 0 && write(afd, "x", 1) == 1, "O_APPEND write: errno %d", errno);
	if (afd >= 0) close(afd);
	CHECK(open(name, O_WRONLY | O_APPEND | O_TRUNC) < 0 && errno == EPERM, "O_TRUNC on append-only: errno %d", errno);
	CHECK(unlink(name) < 0 && errno == EPERM, "unlink append-only: errno %d", errno);
	want = 0;
	CHECK(ioctl(fd, FS_IOC_SETFLAGS, &want) == 0, "clear flags: errno %d", errno);
	CHECK(unlink(name) == 0, "unlink after clear: errno %d", errno);
	close(fd);
}

/* the same flags on a directory: immutable takes no new name and drops none,
 * append-only takes names but drops none (Linux may_create, may_delete) */
static void test_dir_flags(void)
{
	char dname[] = "ltps2.dflags.XXXXXX";
	if (geteuid() != 0 || !mkdtemp(dname)) return;
	int dfd = open(dname, O_RDONLY | O_DIRECTORY);
	char f1[64], f2[64];
	snprintf(f1, sizeof f1, "%s/a", dname);
	snprintf(f2, sizeof f2, "%s/b", dname);
	int fl = FS_IMMUTABLE_FL;
	CHECK(create_one(f1) == 1, "create in plain dir: errno %d", errno);
	if (dfd < 0 || ioctl(dfd, FS_IOC_SETFLAGS, &fl) < 0) goto done;
	CHECK(create_one(f2) < 0 && errno == EPERM, "create in immutable dir: errno %d", errno);
	CHECK(mkdir(f2, 0755) < 0 && errno == EPERM, "mkdir in immutable dir: errno %d", errno);
	CHECK(unlink(f1) < 0 && errno == EPERM, "unlink in immutable dir: errno %d", errno);
	CHECK(rename(f1, f2) < 0 && errno == EPERM, "rename in immutable dir: errno %d", errno);
	fl = FS_APPEND_FL;
	CHECK(ioctl(dfd, FS_IOC_SETFLAGS, &fl) == 0, "immutable dir to append: errno %d", errno);
	CHECK(unlink(f1) < 0 && errno == EPERM, "unlink in append-only dir: errno %d", errno);
	CHECK(create_one(f2) == 1, "create in append-only dir: errno %d", errno);
	fl = 0;
	CHECK(ioctl(dfd, FS_IOC_SETFLAGS, &fl) == 0, "clear dir flags: errno %d", errno);
	unlink(f2);
done:
	unlink(f1);
	if (dfd >= 0) close(dfd);
	rmdir(dname);
}

/* in dir (where the flags are tried), then back where it was */
static void test_flags_in(const char *dir)
{
	int back = open(".", O_RDONLY | O_DIRECTORY);
	if (chdir(dir) < 0) { printf("NOTE: no %s, flag tests skipped\n", dir); goto out; }
	test_inode_flags();
	test_dir_flags();
out:
	if (back >= 0) {
		if (fchdir(back) < 0) puts("NOTE: cannot return to the start directory");
		close(back);
	}
}

static void test_blkra(void)
{
	static const char *const cand[] = { "/dev/loop0", "/dev/vda", "/dev/sda", "/dev/nvme0n1", "/dev/ram0", NULL };
	int fd = -1;
	for (int i = 0; cand[i] && fd < 0; i++) fd = open(cand[i], O_RDONLY);
	if (fd < 0) { puts("NOTE: no readable block device, BLKRAGET skipped"); return; }
	long ra = -1;
	CHECK(ioctl(fd, BLKRAGET, &ra) == 0 && ra >= 0, "BLKRAGET: errno %d", errno);
	CHECK(ioctl(fd, BLKRAGET, 0) < 0 && errno == EINVAL, "BLKRAGET NULL: errno %d", errno);
	if (geteuid() == 0) {
		long old = ra, v = 256, got = 0;
		CHECK(ioctl(fd, BLKRASET, v) == 0, "BLKRASET: errno %d", errno);
		CHECK(ioctl(fd, BLKRAGET, &got) == 0 && got == v, "BLKRAGET after set gave %ld", got);
		ioctl(fd, BLKRASET, old);
	}
	close(fd);
}

static void test_random(void)
{
	int fd = open("/dev/urandom", O_RDONLY);
	CHECK(fd >= 0, "open urandom");
	if (fd < 0) return;
	int n = -1;
	CHECK(ioctl(fd, RNDGETENTCNT, &n) == 0 && n >= 0 && n <= 4096, "RNDGETENTCNT: errno %d n %d", errno, n);
	if (geteuid() != 0) {
		int one = 1;
		CHECK(ioctl(fd, RNDADDTOENTCNT, &one) < 0 && errno == EPERM, "RNDADDTOENTCNT: errno %d", errno);
		CHECK(ioctl(fd, RNDZAPENTCNT) < 0 && errno == EPERM, "RNDZAPENTCNT: errno %d", errno);
		CHECK(ioctl(fd, RNDCLEARPOOL) < 0 && errno == EPERM, "RNDCLEARPOOL: errno %d", errno);
		CHECK(ioctl(fd, RNDRESEEDCRNG) < 0 && errno == EPERM, "RNDRESEEDCRNG: errno %d", errno);
	}
	close(fd);
}

static void test_keys_sysctl(void)
{
	static const char *const names[] = { "maxkeys", "maxbytes", "root_maxkeys", "root_maxbytes",
	                                     "gc_delay", "persistent_keyring_expiry" };
	char path[128], buf[32];
	for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++) {
		snprintf(path, sizeof path, "/proc/sys/kernel/keys/%s", names[i]);
		int fd = open(path, O_RDONLY);
		if (fd < 0) {
			if (errno == ENOENT && i == 0) { puts("NOTE: no /proc/sys/kernel/keys here, skipped"); return; }
			CHECK(0, "open %s: errno %d", path, errno);
			continue;
		}
		ssize_t n = read(fd, buf, sizeof buf - 1);
		close(fd);
		CHECK(n > 0, "read %s", path);
		if (n <= 0) continue;
		buf[n] = '\0';
		CHECK(atol(buf) > 0 && buf[n - 1] == '\n', "%s reads '%s'", path, buf);
		if (geteuid() != 0)
			CHECK(write_all(path, "5\n") < 0 && (errno == EACCES || errno == EPERM), "write %s as non-root: errno %d", path, errno);
	}
}

int main(int argc, char **argv)
{
	test_alarm();
	test_dot_search();
	test_mount();
	test_flags_in(argc > 1 ? argv[1] : ".");
	test_blkra();
	test_random();
	test_keys_sysctl();
	if (fails) { printf("%d failed\n", fails); return 1; }
	puts("OK");
	return 0;
}
