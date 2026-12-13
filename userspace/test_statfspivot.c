/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * statfs and fstatfs name the file system a path is on even after the mount
 * namespace was rebuilt the way systemd sandboxes a service: a recursive bind
 * of "/" at a staging directory, pivot_root(".", ".") into it and the old
 * root detached. /sys must still read as sysfs and /proc as proc (udev checks
 * that a device is on sysfs; it read as the root's ext4 there and udev
 * refused every input device). Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define SYSFS_MAGIC 0x62656572
#define PROC_MAGIC  0x9fa0

static int check(const char *where)
{
	int bad = 0;
	struct statfs s;
	if (statfs("/sys/devices", &s) || (unsigned long)s.f_type != SYSFS_MAGIC) { printf("FAIL %s: statfs /sys/devices type 0x%lx\n", where, (unsigned long)s.f_type); bad = 1; }
	if (statfs("/proc/self", &s) || (unsigned long)s.f_type != PROC_MAGIC) { printf("FAIL %s: statfs /proc/self type 0x%lx\n", where, (unsigned long)s.f_type); bad = 1; }
	int fd = open("/sys/devices", O_PATH | O_DIRECTORY);
	if (fd < 0 || fstatfs(fd, &s) || (unsigned long)s.f_type != SYSFS_MAGIC) { printf("FAIL %s: fstatfs O_PATH /sys/devices type 0x%lx\n", where, (unsigned long)s.f_type); bad = 1; }
	if (fd >= 0) close(fd);
	return bad;
}

int main(void)
{
	struct statfs s;
	if (statfs("/sys/devices", &s) || (unsigned long)s.f_type != SYSFS_MAGIC) {
		mount("sysfs", "/sys", "sysfs", 0, NULL);   /* the suite has it; a bare shell may not */
	}
	int bad = check("before");
	pid_t c = fork();
	if (c == 0) {
		if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { printf("FAIL unshare\n"); _exit(1); }
		mkdir("/tmp/stage-sfp", 0755);
		if (mount("/", "/tmp/stage-sfp", NULL, MS_BIND | MS_REC, NULL)) { printf("FAIL bind /: %s\n", strerror(errno)); _exit(1); }
		if (chdir("/tmp/stage-sfp") || syscall(SYS_pivot_root, ".", ".")) { printf("FAIL pivot_root: %s\n", strerror(errno)); _exit(1); }
		if (umount2(".", MNT_DETACH)) { printf("FAIL detach old root: %s\n", strerror(errno)); _exit(1); }
		if (chdir("/")) _exit(1);
		_exit(check("after pivot"));
	}
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) bad = 1;
	rmdir("/tmp/stage-sfp");
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
