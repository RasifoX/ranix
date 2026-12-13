/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The new mount API as Linux has it, in the order systemd 258+ uses it for a
 * service's credentials: fsopen("tmpfs"), fsconfig options, CMD_CREATE,
 * fsmount, files written through the detached mount's fd, "ro" and
 * CMD_RECONFIGURE, then move_mount onto a directory; open_tree CLONE moved
 * elsewhere; mount_setattr read-only and back; and the refusals (unknown type,
 * command, flags). Runs in a mount namespace of its own. Root. (Until 12-13
 * this test checked that the calls were ENOSYS: Ranix did not provide them.)
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define T1 "/tmp/newmount-a"
#define T2 "/tmp/newmount-b"
#define T3 "/tmp/newmount-c"
static int bad;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); bad = 1; } while (0)

static int fsopen_(const char *t, unsigned f) { return (int)syscall(430, t, f); }
static int fsconfig_(int fd, unsigned c, const char *k, const void *v, int a) { return (int)syscall(431, fd, c, k, v, a); }
static int fsmount_(int fd, unsigned f, unsigned a) { return (int)syscall(432, fd, f, a); }
static int move_mount_(int fd, const char *fp, int td, const char *tp, unsigned f) { return (int)syscall(429, fd, fp, td, tp, f); }
static int open_tree_(int d, const char *p, unsigned f) { return (int)syscall(428, d, p, f); }
static int mount_setattr_(int d, const char *p, unsigned f, void *a, size_t s) { return (int)syscall(442, d, p, f, a, s); }

static int writes_ok(int dfd, const char *name)
{
	int fd = openat(dfd, name, O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
	if (fd < 0) return -errno;
	int r = write(fd, "x", 1) == 1 ? 0 : -errno;
	close(fd);
	return r;
}

static void child(void)
{
	mkdir(T1, 0755); mkdir(T2, 0755); mkdir(T3, 0755);
	/* 1. a tmpfs made and mounted detached */
	int fs = fsopen_("tmpfs", 1);
	if (fs < 0) { FAILF("fsopen tmpfs: %s\n", strerror(errno)); return; }
	if (fsconfig_(fs, 1, "nr_inodes", "1024", 0)) FAILF("nr_inodes: %s\n", strerror(errno));
	if (fsconfig_(fs, 1, "size", "1048576", 0)) FAILF("size: %s\n", strerror(errno));
	if (fsconfig_(fs, 0, "noswap", NULL, 0) && errno != EINVAL) FAILF("noswap: %s\n", strerror(errno));
	errno = 0;
	if (fsmount_(fs, 1, 0) >= 0 || errno != EINVAL) FAILF("fsmount before create: %s\n", strerror(errno));
	if (fsconfig_(fs, 6, NULL, NULL, 0)) { FAILF("CMD_CREATE: %s\n", strerror(errno)); return; }
	int mfd = fsmount_(fs, 1, 0x2 | 0x4 | 0x8);
	if (mfd < 0) { FAILF("fsmount: %s\n", strerror(errno)); return; }
	int dfd = openat(mfd, ".", O_DIRECTORY | O_CLOEXEC);
	if (dfd < 0) FAILF("reopen the detached root: %s\n", strerror(errno));
	else if (writes_ok(dfd, "cred")) FAILF("write into the detached mount: %s\n", strerror(errno));
	/* attributes set through the fd change that mount, not the caller's root:
	 * systemd marks its credentials mount noexec this way */
	uint64_t nx[4] = { 0x8 /* NOEXEC */, 0, 0, 0 };
	if (mount_setattr_(mfd, "", AT_EMPTY_PATH, nx, sizeof nx)) FAILF("mount_setattr on the fd: %s\n", strerror(errno));
	pid_t e = fork();
	if (e == 0) { execl("/bin/true", "true", (char *)NULL); _exit(127); }
	int es = 0;
	waitpid(e, &es, 0);
	if (!WIFEXITED(es) || WEXITSTATUS(es)) FAILF("a program no longer runs from / after mount_setattr on the fd\n");
	/* 2. read-only, then into place */
	if (fsconfig_(fs, 0, "ro", NULL, 0) || fsconfig_(fs, 7, NULL, NULL, 0)) FAILF("ro reconfigure: %s\n", strerror(errno));
	if (dfd >= 0 && writes_ok(dfd, "late") != -EROFS) FAILF("write after ro: not EROFS\n");
	if (move_mount_(mfd, "", AT_FDCWD, T1, 4)) FAILF("move_mount: %s\n", strerror(errno));
	struct stat st;
	struct statfs sf;
	if (stat(T1 "/cred", &st) || st.st_size != 1) FAILF("the file through the mount point\n");
	if (statfs(T1, &sf) || sf.f_type != 0x01021994) FAILF("statfs type %lx\n", (unsigned long)sf.f_type);
	int w = open(T1 "/new", O_CREAT | O_WRONLY, 0600);
	if (w >= 0 || errno != EROFS) FAILF("write on the read-only mount: %s\n", w >= 0 ? "allowed" : strerror(errno));
	if (w >= 0) close(w);
	/* the fd still names the mount: moving it again moves it */
	if (move_mount_(mfd, "", AT_FDCWD, T2, 4)) FAILF("move the attached mount by its fd: %s\n", strerror(errno));
	else if (stat(T2 "/cred", &st) || stat(T1 "/cred", &st) == 0) FAILF("the mount did not move to " T2 "\n");
	close(dfd); close(mfd); close(fs);
	/* 3. open_tree CLONE of it, elsewhere */
	int tfd = open_tree_(AT_FDCWD, T2, 1 | O_CLOEXEC);
	if (tfd < 0) FAILF("open_tree clone: %s\n", strerror(errno));
	else {
		if (move_mount_(tfd, "", AT_FDCWD, T1, 4)) FAILF("move_mount the clone: %s\n", strerror(errno));
		else if (stat(T1 "/cred", &st)) FAILF("the clone shows the file\n");
		close(tfd);
	}
	umount2(T2, MNT_DETACH);
	umount2(T1, MNT_DETACH);
	/* 4. mount_setattr on a mount(2) mount */
	if (mount("tmpfs", T3, "tmpfs", 0, NULL)) FAILF("mount tmpfs: %s\n", strerror(errno));
	uint64_t attr[4] = { 0x1, 0, 0, 0 };
	if (mount_setattr_(AT_FDCWD, T3, 0, attr, sizeof attr)) FAILF("mount_setattr ro: %s\n", strerror(errno));
	w = open(T3 "/f", O_CREAT | O_WRONLY, 0600);
	if (w >= 0 || errno != EROFS) FAILF("mount_setattr ro not kept\n");
	if (w >= 0) close(w);
	uint64_t back[4] = { 0, 0x1, 0, 0 };
	if (mount_setattr_(AT_FDCWD, T3, 0, back, sizeof back)) FAILF("mount_setattr rw: %s\n", strerror(errno));
	w = open(T3 "/f", O_CREAT | O_WRONLY, 0600);
	if (w < 0) FAILF("rw again: %s\n", strerror(errno)); else close(w);
	umount2(T3, 0);
	/* 5. refusals, as Linux */
	errno = 0;
	if (fsopen_("nosuchfs", 0) >= 0 || errno != ENODEV) FAILF("fsopen unknown: %s\n", strerror(errno));
	fs = fsopen_("tmpfs", 1);
	errno = 0;
	if (fsconfig_(fs, 99, NULL, NULL, 0) == 0 || errno != EOPNOTSUPP) FAILF("fsconfig bad cmd: %s\n", strerror(errno));
	errno = 0;
	if (fsconfig_(fs, 0, "ro", "x", 0) == 0 || errno != EINVAL) FAILF("SET_FLAG with a value: %s\n", strerror(errno));
	errno = 0;
	if (move_mount_(AT_FDCWD, T1, AT_FDCWD, T2, 0x80000000u) == 0 || errno != EINVAL) FAILF("move_mount bad flags: %s\n", strerror(errno));
	errno = 0;
	if (open_tree_(AT_FDCWD, "/", 0x8000) >= 0 || errno != EINVAL) FAILF("open_tree AT_RECURSIVE without clone: %s\n", strerror(errno));
	close(fs);
	rmdir(T1); rmdir(T2); rmdir(T3);
}

int main(void)
{
	pid_t p = fork();
	if (p == 0) {
		if (unshare(CLONE_NEWNS)) { printf("FAIL unshare\n"); _exit(1); }
		mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
		child();
		fflush(stdout);
		_exit(bad);
	}
	int st = 0;
	waitpid(p, &st, 0);
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	printf(ok ? "OK\n" : "FAIL\n");
	return !ok;
}
