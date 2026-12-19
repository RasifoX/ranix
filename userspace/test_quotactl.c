// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* quotactl(2) and quotactl_fd(2) where quota accounting is off, as Linux
 * answers them. cmd is QCMD(subcommand, type); a type past PRJQUOTA is
 * EINVAL. quotactl: no device is ENODEV but for Q_SYNC (0, every
 * filesystem); a missing device ENOENT, a file that is no block device
 * ENOTBLK. On an ext2/3/4 filesystem: Q_GETINFO, Q_GETFMT, Q_GETQUOTA,
 * Q_GETNEXTQUOTA, Q_SETQUOTA, Q_SETINFO and Q_XGETQUOTA find no quota
 * (ESRCH), id -1 maps to no id (EINVAL), a bad argument pointer is EFAULT,
 * Q_SYNC, Q_QUOTAOFF and Q_XQUOTASYNC succeed, Q_XGETQSTAT is ENOSYS (none
 * enabled), Q_QUOTAON is EINVAL on ext3/4 not mounted with quota options and
 * through quotactl_fd (which has no quota file path), an unknown subcommand
 * EINVAL; quotactl_fd's changing subcommands on a read-only mount are EROFS
 * before anything else. Without CAP_SYS_ADMIN: queries and one's own quota are open, others'
 * quotas and changes EPERM. A filesystem with no quota support (procfs) is
 * ENOSYS. Both calls were ENOSYS. argv[1] names a directory on the
 * filesystem to use, "/" if none. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_quotactl_fd
#define SYS_quotactl_fd 443
#endif
#define QCMD(c, t)      (((c) << 8) | (t))
#define Q_SYNC          0x800001
#define Q_QUOTAON       0x800002
#define Q_QUOTAOFF      0x800003
#define Q_GETFMT        0x800004
#define Q_GETINFO       0x800005
#define Q_SETINFO       0x800006
#define Q_GETQUOTA      0x800007
#define Q_SETQUOTA      0x800008
#define Q_GETNEXTQUOTA  0x800009
#define Q_XGETQUOTA     0x5803
#define Q_XGETQSTAT     0x5805
#define Q_XQUOTASYNC    0x5807
#define QFMT_VFS_V1     4

static int bad;
#define CHECK(what, got, want) do { long g_ = (got); if (g_ != (want)) { \
	printf("FAIL %s: %ld, want %ld\n", what, g_, (long)(want)); bad = 1; } } while (0)

static long qc(unsigned cmd, const char *dev, unsigned id, void *addr)
{
	return syscall(SYS_quotactl, cmd, dev, id, addr) < 0 ? -errno : 0;
}

static long qfd(int fd, unsigned cmd, unsigned id, void *addr)
{
	return syscall(SYS_quotactl_fd, fd, cmd, id, addr) < 0 ? -errno : 0;
}

/* the mount of the filesystem dir is on, from /proc/self/mountinfo: its
 * type and its source (the device) */
static int mount_of(const char *dir, char *type, char *src, size_t n)
{
	struct stat st;
	if (stat(dir, &st)) return -1;
	FILE *m = fopen("/proc/self/mountinfo", "r");
	if (!m) return -1;
	char line[1024];
	int found = -1;
	while (fgets(line, sizeof line, m)) {
		unsigned ma, mi;
		if (sscanf(line, "%*s %*s %u:%u", &ma, &mi) != 2 || makedev(ma, mi) != st.st_dev) continue;
		char *dash = strstr(line, " - ");
		if (!dash || sscanf(dash + 3, "%31s %255s", type, src) != 2) continue;
		(void)n;
		found = 0;
	}
	fclose(m);
	return found;
}

/* the checks on an ext filesystem with no quota on, through device dev and
 * the directory fd d */
static void ext_checks(const char *dev, int d, const char *type)
{
	/* quotactl_fd's changing subcommands need the mount writable (EROFS) */
	struct statvfs sv;
	long want_rw = fstatvfs(d, &sv) == 0 && (sv.f_flag & ST_RDONLY) ? -EROFS : 0;
	char info[24] = { 0 }, blk[72] = { 0 };
	unsigned fmt = 0;
	CHECK("Q_SYNC", qc(QCMD(Q_SYNC, 0), dev, 0, NULL), 0);
	CHECK("Q_GETINFO", qc(QCMD(Q_GETINFO, 0), dev, 0, info), -ESRCH);
	CHECK("Q_GETFMT", qc(QCMD(Q_GETFMT, 1), dev, 0, &fmt), -ESRCH);
	CHECK("Q_GETQUOTA", qc(QCMD(Q_GETQUOTA, 0), dev, 0, blk), -ESRCH);
	CHECK("Q_GETQUOTA id -1", qc(QCMD(Q_GETQUOTA, 0), dev, -1u, blk), -EINVAL);
	CHECK("Q_GETNEXTQUOTA", qc(QCMD(Q_GETNEXTQUOTA, 1), dev, 0, blk), -ESRCH);
	CHECK("Q_SETQUOTA", qc(QCMD(Q_SETQUOTA, 0), dev, 1000, blk), -ESRCH);
	CHECK("Q_SETQUOTA bad pointer", qc(QCMD(Q_SETQUOTA, 0), dev, 1000, (void *)8), -EFAULT);
	CHECK("Q_SETINFO", qc(QCMD(Q_SETINFO, 0), dev, 0, info), -ESRCH);
	CHECK("Q_XGETQUOTA", qc(QCMD(Q_XGETQUOTA, 0), dev, 0, blk), -ESRCH);
	CHECK("Q_XGETQSTAT", qc(QCMD(Q_XGETQSTAT, 0), dev, 0, blk), -ENOSYS);
	CHECK("Q_XQUOTASYNC", qc(QCMD(Q_XQUOTASYNC, 0), dev, 0, NULL), 0);
	CHECK("Q_QUOTAOFF", qc(QCMD(Q_QUOTAOFF, 0), dev, 0, NULL), 0);
	CHECK("an unknown subcommand", qc(QCMD(0x800100, 0), dev, 0, NULL), -EINVAL);
	if (strcmp(type, "ext2")) {
		CHECK("Q_QUOTAON", qc(QCMD(Q_QUOTAON, 0), dev, QFMT_VFS_V1, "/"), -EINVAL);
		CHECK("Q_GETINFO of project quota", qc(QCMD(Q_GETINFO, 2), dev, 0, info), -ESRCH);
	}
	CHECK("quotactl_fd Q_GETINFO", qfd(d, QCMD(Q_GETINFO, 0), 0, info), -ESRCH);
	CHECK("quotactl_fd Q_QUOTAON", qfd(d, QCMD(Q_QUOTAON, 0), QFMT_VFS_V1, NULL), want_rw ? want_rw : -EINVAL);
	CHECK("quotactl_fd Q_SYNC", qfd(d, QCMD(Q_SYNC, 1), 0, NULL), 0);
	CHECK("quotactl_fd type 3", qfd(d, QCMD(Q_GETINFO, 3), 0, info), -EINVAL);

	pid_t c = fork();                          /* without CAP_SYS_ADMIN */
	if (c == 0) {
		if (setgid(65534) || setuid(65534)) _exit(2);
		int e = 0;
		if (qc(QCMD(Q_GETINFO, 0), dev, 0, info) != -ESRCH) e |= 4;
		if (qc(QCMD(Q_GETQUOTA, 0), dev, 65534, blk) != -ESRCH) e |= 8;
		if (qc(QCMD(Q_GETQUOTA, 0), dev, 0, blk) != -EPERM) e |= 16;
		if (qc(QCMD(Q_SETQUOTA, 0), dev, 65534, blk) != -EPERM) e |= 32;
		if (qfd(d, QCMD(Q_QUOTAOFF, 0), 0, NULL) != (want_rw ? want_rw : -EPERM)) e |= 64;
		_exit(e);
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) { printf("FAIL without CAP_SYS_ADMIN: %x\n", st); bad = 1; }
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/";
	char info[24];
	CHECK("Q_SYNC of every filesystem", qc(QCMD(Q_SYNC, 0), NULL, 0, NULL), 0);
	CHECK("no device", qc(QCMD(Q_GETINFO, 0), NULL, 0, info), -ENODEV);
	CHECK("type 3", qc(QCMD(Q_GETINFO, 3), "/dev/null", 0, info), -EINVAL);
	CHECK("a missing device", qc(QCMD(Q_GETINFO, 0), "/nonexistent-dev", 0, info), -ENOENT);
	CHECK("a character device", qc(QCMD(Q_GETINFO, 0), "/dev/null", 0, info), -ENOTBLK);
	CHECK("quotactl_fd: a closed fd", qfd(-1, QCMD(Q_GETINFO, 0), 0, info), -EBADF);
	int p = open("/proc", O_RDONLY | O_DIRECTORY);
	CHECK("quotactl_fd on procfs", qfd(p, QCMD(Q_GETINFO, 0), 0, info), -ENOSYS);
	close(p);

	char type[32] = "", src[256] = "";
	int d = open(dir, O_RDONLY | O_DIRECTORY);
	if (d < 0 || mount_of(dir, type, src, sizeof src)) {
		printf("FAIL no mount found for %s\n", dir);
		return 1;
	}
	struct stat bs;
	if (strncmp(type, "ext", 3) || stat(src, &bs) || !S_ISBLK(bs.st_mode)) {
		printf("quota: %s is %s on %s, not an ext disk: its checks left out\n", dir, type, src);
	} else if (qc(QCMD(Q_GETINFO, 0), src, 0, info) == 0) {
		printf("quota: user quota is on for %s: its checks left out\n", src);
	} else {
		ext_checks(src, d, type);
	}
	close(d);
	if (!bad) printf("OK\n");
	return bad;
}
