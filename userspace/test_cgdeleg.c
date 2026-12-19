// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* cgroup v2 delegation as Linux's: a chown of cgroup.procs stays (its inode is
 * made afresh at each lookup), the new owner may open it for writing, and a
 * migration is checked with the opener's credentials: an fd nobody opened,
 * written by root, cannot move a task past a common ancestor nobody may not
 * write (EACCES; Linux 1756d7994ad8, CVE-2021-4197; LTP cgroup_core01), while
 * root's own fd can. Root, own cgroup2 mount; Ranix only. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define M "/tmp/cgdt"
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); goto out; } while (0)

static int put_fd(int fd, const char *v) { return write(fd, v, strlen(v)) < 0 ? -errno : 0; }

int main(void)
{
	int rc = 1, mounted = 0, fd = -1;
	struct stat st;
	mkdir(M, 0755);
	if (mount("none", M, "cgroup2", 0, NULL)) { printf("FAIL mount cgroup2: %s\n", strerror(errno)); return 1; }
	mounted = 1;
	if (mkdir(M "/a", 0755) || mkdir(M "/b", 0755)) FAIL("mkdir: %s", strerror(errno));
	fd = open(M "/a/cgroup.procs", O_WRONLY);
	if (fd < 0 || put_fd(fd, "0")) FAIL("moving self into a");
	close(fd); fd = -1;
	if (chown(M "/a/cgroup.procs", 65534, -1) || chown(M "/b/cgroup.procs", 65534, -1)) FAIL("chown: %s", strerror(errno));
	if (stat(M "/b/cgroup.procs", &st) || st.st_uid != 65534) FAIL("the chown did not stay: uid %u", (unsigned)st.st_uid);
	if (chmod(M "/b/cgroup.procs", 0664) || stat(M "/b/cgroup.procs", &st) || (st.st_mode & 0777) != 0664) FAIL("the chmod did not stay: %o", (unsigned)(st.st_mode & 0777));
	if (seteuid(65534)) FAIL("seteuid nobody");
	fd = open(M "/b/cgroup.procs", O_RDWR);
	int oe = errno;
	if (seteuid(0)) FAIL("seteuid back");
	if (fd < 0) FAIL("nobody opening the cgroup.procs it owns: %s", strerror(oe));
	int e = put_fd(fd, "0");
	close(fd); fd = -1;
	if (e != -EACCES) FAIL("root writing an fd nobody opened moved a task past the root cgroup (%s), Linux EACCES", e ? strerror(-e) : "success");
	fd = open(M "/b/cgroup.procs", O_WRONLY);
	if (fd < 0 || (e = put_fd(fd, "0"))) FAIL("root's own fd: %s", strerror(fd < 0 ? errno : -e));
	close(fd); fd = -1;
	/* a cgroup nobody makes under the directory delegated to it is nobody's,
	 * directory and files, as Linux cgroup_kn_set_ugid (systemd --user scopes) */
	if (chown(M "/a", 65534, 65534)) FAIL("chown a: %s", strerror(errno));
	if (setegid(65534) || seteuid(65534)) FAIL("seteuid nobody (2)");
	oe = mkdir(M "/a/u", 0750) ? errno : 0;
	if (seteuid(0) || setegid(0)) FAIL("seteuid back (2)");
	if (oe) FAIL("nobody making a cgroup in the one it was delegated: %s", strerror(oe));
	if (stat(M "/a/u", &st) || st.st_uid != 65534 || st.st_gid != 65534 || (st.st_mode & 07777) != 0750)
		FAIL("the new cgroup is %u:%u %o, Linux 65534:65534 750", (unsigned)st.st_uid, (unsigned)st.st_gid, (unsigned)(st.st_mode & 07777));
	if (stat(M "/a/u/cgroup.procs", &st) || st.st_uid != 65534 || (st.st_mode & 0777) != 0644)
		FAIL("its cgroup.procs is uid %u %o, Linux 65534 644", (unsigned)st.st_uid, (unsigned)(st.st_mode & 0777));
	if (mkdir(M "/b/r", 0755) || stat(M "/b/r/cgroup.procs", &st) || st.st_uid != 0) FAIL("root's own new cgroup is not root's");
	rmdir(M "/b/r");
	rmdir(M "/a/u");
	rc = 0;
	puts("OK");
out:
	if (fd >= 0) close(fd);
	if (mounted) {
		int r = open(M "/cgroup.procs", O_WRONLY);
		if (r >= 0) { put_fd(r, "0"); close(r); }
		rmdir(M "/a"); rmdir(M "/b");
		umount(M);
	}
	rmdir(M);
	return rc;
}
