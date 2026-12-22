/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The new mount API's arguments and states as Linux 6.1 has them, beside what
 * test_newmount does with a good caller:
 *  args    fsconfig checks its arguments before the fd, a negative fd is
 *          EINVAL; the flags every filesystem has (ro, sync) take any value kind
 *  states  a made context takes no parameter (EBUSY) until fsmount, then it
 *          takes them for a reconfigure, which changes a tmpfs's size; a failed
 *          command leaves a context that refuses all
 *  paths   AT_EMPTY_PATH and its likes with a path that is not empty mean the
 *          path (it was ignored: the fd's own mount was changed instead); ""
 *          with AT_FDCWD is the cwd; what is not there is ENOENT, no mount's
 *          root EINVAL; links are followed only when asked
 *  detached  nothing is mounted inside a detached mount
 *  remount   mount -o remount,size= changes a tmpfs, not below what it holds
 * Root, in a mount namespace of its own. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define A "/tmp/mapiargs-a"
#define B "/tmp/mapiargs-b"
#define L "/tmp/mapiargs-l"
enum { FLAG, STRING, BINARY, PATH, PATH_EMPTY, FD, CREATE, RECONF };

static int bad;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; } while (0)
/* e: the errno wanted, 0 for success */
#define WANT(call, e) do { errno = 0; long r_ = (call); int g_ = r_ < 0 ? errno : 0; \
	if (g_ != (e)) FAILF("line %d: %s: %s, want %s", __LINE__, #call, strerror(g_), strerror(e)); } while (0)

static int fsopen_(const char *t) { return (int)syscall(430, t, 1); }
static int cfg(int fd, unsigned c, const char *k, const void *v, int a) { return (int)syscall(431, fd, c, k, v, a); }
static int fsmount_(int fd) { return (int)syscall(432, fd, 1, 0); }
static int fspick_(int d, const char *p, unsigned f) { return (int)syscall(433, d, p, f); }
static int move_(int fd, const char *fp, int td, const char *tp, unsigned f) { return (int)syscall(429, fd, fp, td, tp, f); }
static int tree_(int d, const char *p, unsigned f) { return (int)syscall(428, d, p, f); }
static int setattr_(int d, const char *p, unsigned f, uint64_t set)
{
	uint64_t a[4] = { set, 0, 0, 0 };
	return (int)syscall(442, d, p, f, a, sizeof a);
}
static unsigned long fl(const char *p) { struct statvfs v; return statvfs(p, &v) ? ~0UL : v.f_flag; }
static long kb(const char *p) { struct statfs s; return statfs(p, &s) ? -1 : (long)(s.f_blocks * (s.f_bsize / 1024)); }

static void args(void)
{
	int fs = fsopen_("tmpfs"), nul = open("/dev/null", O_RDONLY);
	if (fs < 0) { FAILF("fsopen: %s", strerror(errno)); return; }
	WANT(cfg(-1, FLAG, "ro", NULL, 0), EINVAL);
	WANT(cfg(-1, 100, "ro", NULL, 0), EINVAL);
	WANT(cfg(999, FLAG, "ro", "x", 0), EINVAL);
	WANT(cfg(999, FLAG, "ro", NULL, 0), EBADF);
	WANT(cfg(nul, FLAG, "ro", NULL, 0), EINVAL);
	WANT(cfg(fs, 100, NULL, NULL, 0), EOPNOTSUPP);
	WANT(cfg(fs, BINARY, "sync", "x", 0), EINVAL);
	WANT(cfg(fs, BINARY, "sync", "x", 1024 * 1024 + 1), EINVAL);
	WANT(cfg(fs, PATH, "sync", "/dev/null", -1), EINVAL);
	WANT(cfg(fs, FD, "sync", "x", nul), EINVAL);
	WANT(cfg(fs, FD, "sync", NULL, 999), EBADF);
	WANT(cfg(fs, FLAG, (char *)8, NULL, 0), EFAULT);
	WANT(cfg(fs, STRING, "sync", (char *)8, 0), EFAULT);
	WANT(cfg(fs, PATH, "sync", "", AT_FDCWD), ENOENT);
	/* flags of every filesystem: any kind of value */
	WANT(cfg(fs, STRING, "sync", "false", 0), 0);
	WANT(cfg(fs, BINARY, "sync", "x", 1), 0);
	WANT(cfg(fs, PATH, "sync", "/no/such", AT_FDCWD), 0);
	WANT(cfg(fs, PATH_EMPTY, "sync", "", AT_FDCWD), 0);
	WANT(cfg(fs, FD, "sync", NULL, nul), 0);
	/* one source, a string */
	WANT(cfg(fs, FLAG, "source", NULL, 0), EINVAL);
	WANT(cfg(fs, STRING, "source", "one", 0), 0);
	WANT(cfg(fs, STRING, "source", "two", 0), EINVAL);
	close(nul);
	close(fs);
}

static void states(void)
{
	int fs = fsopen_("tmpfs");
	WANT(cfg(fs, RECONF, NULL, NULL, 0), EBUSY);
	WANT(cfg(fs, STRING, "size", "1048576", 0), 0);
	WANT(cfg(fs, CREATE, NULL, NULL, 0), 0);
	WANT(cfg(fs, CREATE, NULL, NULL, 0), EBUSY);
	WANT(cfg(fs, FLAG, "ro", NULL, 0), EBUSY);
	WANT(cfg(fs, STRING, "size", "2097152", 0), EBUSY);
	int m = fsmount_(fs);
	if (m < 0) { FAILF("fsmount: %s", strerror(errno)); return; }
	WANT(fsmount_(fs), EBUSY);
	WANT(cfg(fs, CREATE, NULL, NULL, 0), EBUSY);
	WANT(move_(m, "", AT_FDCWD, A, 4), 0);
	if (kb(A) != 1024) FAILF("size made: %ld KB", kb(A));
	WANT(cfg(fs, STRING, "size", "2097152", 0), 0);
	WANT(cfg(fs, RECONF, NULL, NULL, 0), 0);
	if (kb(A) != 2048) FAILF("size after the reconfigure: %ld KB", kb(A));
	WANT(cfg(fs, FLAG, "ro", NULL, 0), 0);
	WANT(cfg(fs, RECONF, NULL, NULL, 0), 0);
	if (!(fl(A) & ST_RDONLY)) FAILF("ro after the reconfigure");
	WANT(cfg(fs, FLAG, "rw", NULL, 0), 0);
	WANT(cfg(fs, RECONF, NULL, NULL, 0), 0);
	WANT(cfg(fs, RECONF, NULL, NULL, 0), 0);
	if (fl(A) & ST_RDONLY) FAILF("rw after the reconfigure");
	/* a size below what is in use fails, and the context with it */
	char page[4096] = "x";
	int fd = open(A "/f", O_CREAT | O_WRONLY, 0600);
	for (int i = 0; i < 100; i++) if (write(fd, page, sizeof page) != sizeof page) { FAILF("write"); break; }
	close(fd);
	WANT(cfg(fs, STRING, "size", "65536", 0), 0);
	WANT(cfg(fs, RECONF, NULL, NULL, 0), EINVAL);
	WANT(cfg(fs, FLAG, "ro", NULL, 0), EBUSY);
	WANT(cfg(fs, RECONF, NULL, NULL, 0), EBUSY);
	if (kb(A) != 2048) FAILF("size after the refused reconfigure: %ld KB", kb(A));
	close(fs);
	/* the same by mount(2) */
	WANT(mount("x", A, "tmpfs", MS_REMOUNT, "size=4096k"), 0);
	if (kb(A) != 4096) FAILF("size after mount -o remount,size=: %ld KB", kb(A));
	WANT(mount("x", A, "tmpfs", MS_REMOUNT, "size=64k"), EINVAL);
	close(m);
	umount(A);
	fs = fsopen_("ext4");
	if (fs >= 0) {
		WANT(cfg(fs, CREATE, NULL, NULL, 0), EINVAL);
		WANT(cfg(fs, STRING, "source", "/dev/null", 0), EBUSY);
		WANT(fsmount_(fs), EINVAL);
		close(fs);
	}
	fs = fsopen_("ext4");
	if (fs >= 0) {
		WANT(cfg(fs, STRING, "source", "/dev/no-such-disk", 0), 0);
		WANT(cfg(fs, CREATE, NULL, NULL, 0), ENOENT);
		close(fs);
	}
}

static void paths(void)
{
	if (mount("t", A, "tmpfs", 0, NULL) || mount("t", B, "tmpfs", 0, NULL)) { FAILF("mount: %s", strerror(errno)); return; }
	mkdir(A "/sub", 0755);
	int a = open(A, O_PATH | O_CLOEXEC), tmp = open("/tmp", O_PATH | O_CLOEXEC);
	symlink(A, L);
	/* the path counts where there is one, whatever the fd is */
	WANT(setattr_(a, B, AT_EMPTY_PATH, 2 /* NOSUID */), 0);
	if ((fl(A) & ST_NOSUID) || !(fl(B) & ST_NOSUID)) FAILF("mount_setattr with a path changed the fd's mount");
	WANT(setattr_(-1, B, AT_EMPTY_PATH, 4 /* NODEV */), 0);
	WANT(setattr_(tmp, "mapiargs-a", AT_EMPTY_PATH, 8 /* NOEXEC */), 0);
	if (!(fl(A) & ST_NOEXEC)) FAILF("mount_setattr by a name below the fd");
	WANT(setattr_(a, "", AT_EMPTY_PATH, 4), 0);
	if (!(fl(A) & ST_NODEV)) FAILF("mount_setattr by the fd");
	WANT(setattr_(tmp, "", AT_EMPTY_PATH, 1), EINVAL);
	WANT(setattr_(AT_FDCWD, "", 0, 1), ENOENT);
	WANT(setattr_(AT_FDCWD, A "/sub", 0, 1), EINVAL);
	WANT(setattr_(AT_FDCWD, A "/none", 0, 1), ENOENT);
	WANT(setattr_(AT_FDCWD, A "/none", 0, 0), 0);   /* nothing asked: nothing looked up */
	WANT(setattr_(AT_FDCWD, L, AT_SYMLINK_NOFOLLOW, 1), EINVAL);
	WANT(setattr_(AT_FDCWD, L, 0, 0x80 /* NODIRATIME */), 0);
	if (!(fl(A) & ST_NODIRATIME)) FAILF("mount_setattr through a link");
	if (chdir(A) == 0) {
		WANT(setattr_(AT_FDCWD, "", AT_EMPTY_PATH, 2), 0);
		if (!(fl(A) & ST_NOSUID)) FAILF("mount_setattr of the cwd");
		if (chdir("/")) FAILF("chdir");
	}
	WANT(fspick_(AT_FDCWD, A "/none", 0), ENOENT);
	WANT(fspick_(AT_FDCWD, A "/sub", 0), EINVAL);
	WANT(fspick_(-1, "x", 0), EBADF);
	WANT(fspick_(AT_FDCWD, L, 2 /* SYMLINK_NOFOLLOW */), EINVAL);
	int p = fspick_(AT_FDCWD, A, 8 /* EMPTY_PATH */);
	if (p < 0) FAILF("fspick with EMPTY_PATH and a path: %s", strerror(errno));
	WANT(fsmount_(p), p < 0 ? EBADF : EBUSY);
	close(p);
	int t = tree_(AT_FDCWD, B, AT_EMPTY_PATH | 1 /* CLONE */);
	if (t < 0) FAILF("open_tree with AT_EMPTY_PATH and a path: %s", strerror(errno));
	/* move_mount: from, then to */
	WANT(move_(t, "none", AT_FDCWD, A "/sub", 4), ENOENT);
	WANT(move_(-1, "", AT_FDCWD, A "/sub", 4), EBADF);
	WANT(move_(t, "", -1, "x", 4), EBADF);
	WANT(move_(t, "", AT_FDCWD, A "/none", 4), ENOENT);
	WANT(move_(AT_FDCWD, A "/sub", AT_FDCWD, B, 0), EINVAL);
	WANT(move_(t, "", a, "sub", 4 | 0x40 /* T_EMPTY_PATH */), 0);
	close(t);
	if (!(fl(A "/sub") & ST_NOSUID) || umount(A "/sub")) FAILF("the clone on " A "/sub: %s", strerror(errno));
	close(a);
	close(tmp);
	umount(A);
	umount(B);
	unlink(L);
}

/* a shared tree bound below itself: listed, in its peer group, and its own type changed alone */
static int listed(const char *where, const char *what)
{
	char l[600], at[256], opt[256];
	int n = 0;
	FILE *f = fopen("/proc/self/mountinfo", "r");
	while (f && fgets(l, sizeof l, f))
		if (sscanf(l, "%*d %*d %*s %*s %255s %*s %255s", at, opt) == 2 && !strcmp(at, where) && strstr(opt, what)) n++;
	if (f) fclose(f);
	return n;
}

static void bound_below_itself(void)
{
	struct { uint64_t set, clr, prop, ns; } at = { .prop = MS_SHARED };
	mount("t", A, "tmpfs", 0, NULL);
	mkdir(A "/s", 0755); mkdir(A "/u", 0755);
	WANT(syscall(442, -1, A, 0, &at, sizeof at), 0);
	WANT(mount(A, A "/s", NULL, MS_BIND, NULL), 0);
	WANT(mount(A, A "/u", NULL, MS_BIND, NULL), 0);
	if (listed(A "/s", "shared:") != 1 || listed(A "/u", "shared:") != 1) FAILF("a bind of a tree below itself is not listed");
	at.prop = MS_SLAVE;
	WANT(syscall(442, -1, A "/s", 0, &at, sizeof at), 0);
	if (listed(A "/s", "master:") != 1 || listed(A "/s", "shared:") || listed(A, "shared:") != 1) FAILF("the slave below its master");
	umount2(A "/u", MNT_DETACH); umount2(A "/s", MNT_DETACH); umount2(A, MNT_DETACH);
}

static void detached(void)
{
	int fs = fsopen_("tmpfs");
	cfg(fs, CREATE, NULL, NULL, 0);
	int m = fsmount_(fs), fs2 = fsopen_("tmpfs");
	cfg(fs2, CREATE, NULL, NULL, 0);
	int m2 = fsmount_(fs2);
	if (m < 0 || m2 < 0 || mkdirat(m, "d", 0755)) { FAILF("two detached: %s", strerror(errno)); return; }
	WANT(move_(m2, "", m, "d", 4), EINVAL);
	WANT(move_(m, "d", AT_FDCWD, A, 4), EINVAL);
	char p[64];
	snprintf(p, sizeof p, "/proc/self/fd/%d/d", m);
	if (mount("t", p, "tmpfs", 0, NULL) == 0) FAILF("mount(2) inside a detached mount");
	if (mount("/tmp", p, NULL, MS_BIND, NULL) == 0) FAILF("a bind inside a detached mount");
	close(m2); close(fs2); close(m); close(fs);
}

int main(void)
{
	pid_t p = fork();
	if (p == 0) {
		if (unshare(CLONE_NEWNS)) { printf("FAIL unshare\n"); _exit(1); }
		mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
		mkdir("/tmp", 01777); mkdir(A, 0755); mkdir(B, 0755);
		args();
		states();
		paths();
		detached();
		bound_below_itself();
		rmdir(A); rmdir(B);
		fflush(stdout);
		_exit(bad);
	}
	int st = 0;
	waitpid(p, &st, 0);
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	printf(ok ? "OK\n" : "FAIL\n");
	return !ok;
}
