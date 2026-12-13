/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The mount steps systemd's executor takes for a sandboxed unit
 * (ProtectHostname=, ProtectKernelTunables=, InaccessiblePaths=), as systemd
 * 257 makes them when the new mount API is absent: a private namespace, the
 * root bound recursively at a staging directory, each path there bound onto
 * itself through /proc/self/fd/N (mount_nofollow), found in mountinfo under its
 * real path, remounted read-only with MS_BIND|MS_REMOUNT, an empty node bound
 * over a file, and the staging tree made the root with pivot_root.
 * First failure or OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef STATX_ATTR_MOUNT_ROOT
#define STATX_ATTR_MOUNT_ROOT 0x2000   /* Linux 5.8 */
#endif

#define STAGE "/tmp/svcns-root"
#define FINAL "/svcns-creds"

static int fail(const char *what)
{
	printf("FAIL %s: %s\n", what, strerror(errno));
	return 1;
}

/* mount(2) with the target (and a bind's source) as /proc/self/fd/N, as
 * systemd's mount_nofollow does */
static int mount_fd(const char *src, const char *dst, unsigned long flags)
{
	int t = open(dst, O_PATH | O_CLOEXEC | O_NOFOLLOW);
	if (t < 0) return -1;
	char tp[64], sp[64];
	snprintf(tp, sizeof tp, "/proc/self/fd/%d", t);
	int s = -1;
	if (src) {
		s = open(src, O_PATH | O_CLOEXEC | O_NOFOLLOW);
		if (s < 0) { close(t); return -1; }
		snprintf(sp, sizeof sp, "/proc/self/fd/%d", s);
	}
	int r = mount(src ? sp : NULL, tp, NULL, flags, NULL);
	int e = errno;
	close(t);
	if (s >= 0) close(s);
	errno = e;
	return r;
}

/* the mountinfo line whose mount point is path, its mount options in opts */
static int mountinfo_has(const char *path, char *opts, size_t n)
{
	FILE *f = fopen("/proc/self/mountinfo", "re");
	if (!f) return 0;
	char line[1024];
	int hit = 0;
	while (fgets(line, sizeof line, f)) {
		char mp[512], o[256];
		if (sscanf(line, "%*s %*s %*s %*s %511s %255s", mp, o) != 2) continue;
		if (strcmp(mp, path) == 0) {
			hit = 1;
			if (opts) snprintf(opts, n, "%s", o);
		}
	}
	fclose(f);
	return hit;
}

/* 1 a mount's root, 0 not, -1 statx cannot say */
static int mount_root(const char *path)
{
	struct statx sx;
	if (statx(AT_FDCWD, path, AT_SYMLINK_NOFOLLOW, STATX_TYPE, &sx)) return -1;
	if (!(sx.stx_attributes_mask & STATX_ATTR_MOUNT_ROOT)) return -1;
	return !!(sx.stx_attributes & STATX_ATTR_MOUNT_ROOT);
}

static void mountinfo_dump(void)
{
	FILE *f = fopen("/proc/self/mountinfo", "re");
	char line[1024];
	while (f && fgets(line, sizeof line, f)) fputs(line, stdout);
	if (f) fclose(f);
}

/* lines of the kernel log naming a bad free */
static int kfree_bad(void)
{
	static char log[1 << 19];
	int fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return 0;
	size_t have = 0;
	ssize_t r;
	while (have < sizeof(log) - 1 && (r = read(fd, log + have, sizeof(log) - 1 - have)) > 0)
		have += (size_t)r;
	close(fd);
	log[have] = 0;
	int n = 0;
	for (const char *p = log; (p = strstr(p, "kfree bad")); p++) n++;
	return n;
}

static int child(void)
{
	if (unshare(CLONE_NEWNS)) return fail("unshare");
	if (mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL)) return fail("MS_SLAVE|MS_REC on /");

	/* /run as systemd mounts it: size= in percent of RAM, so the inaccessible
	 * nodes and the units' runtime directories fit */
	mkdir(FINAL, 0700);
	if (mount("tmpfs", FINAL, "tmpfs", MS_NOSUID | MS_NODEV | MS_STRICTATIME,
	          "mode=0755,size=20%,nr_inodes=800k"))
		return fail("tmpfs size=20%");
	int r20 = open(FINAL "/f", O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
	if (r20 < 0 || write(r20, "0123456789abcdef", 16) != 16) return fail("write to the size=20% tmpfs");
	close(r20);
	if (umount(FINAL)) return fail("umount the size=20% tmpfs");

	/* LoadCredential=: a tmpfs over a mount point that has one already (systemd
	 * uses /dev/shm), filled, made read-only through the fd path, moved to the
	 * unit's credentials directory */
	int w = open("/tmp", O_PATH | O_CLOEXEC | O_NOFOLLOW);
	char wp[64];
	snprintf(wp, sizeof wp, "/proc/self/fd/%d", w);
	if (w < 0 || mount("tmpfs", wp, "tmpfs", MS_NODEV | MS_NOSUID | MS_NOEXEC, "mode=0700"))
		return fail("tmpfs over /tmp");
	close(w);
	int c = open("/tmp/cred", O_CREAT | O_WRONLY | O_CLOEXEC, 0400);
	if (c < 0 || write(c, "x", 1) != 1) return fail("credential file");
	close(c);
	if (mount_fd(NULL, "/tmp", MS_BIND | MS_REMOUNT | MS_NODEV | MS_NOSUID | MS_NOEXEC | MS_RDONLY))
		return fail("MS_BIND|MS_REMOUNT|MS_RDONLY on the stacked tmpfs");
	if (mount_fd("/tmp", FINAL, MS_MOVE)) return fail("MS_MOVE to the credentials directory");
	struct stat cst;
	if (stat(FINAL "/cred", &cst) || access("/tmp/cred", F_OK) == 0) {
		printf("FAIL credentials not moved\n");
		return 1;
	}
	if (open(FINAL "/x", O_CREAT | O_WRONLY | O_CLOEXEC, 0600) >= 0 || errno != EROFS) {
		printf("FAIL credentials directory writable: errno %d\n", errno);
		return 1;
	}
	mkdir(STAGE, 0755);
	if (mount("/", STAGE, NULL, MS_BIND | MS_REC, NULL)) return fail("rbind / at stage");

	/* is it a mount point: systemd asks statx (STATX_ATTR_MOUNT_ROOT) before it
	 * mounts a private /run there; a wrong no covers the host's /run */
	if (mount_root(STAGE "/proc") != 1) { printf("FAIL %s/proc not a mount root\n", STAGE); return 1; }
	if (mount_root(STAGE "/proc/sys") != 0) { printf("FAIL %s/proc/sys a mount root\n", STAGE); return 1; }
	if (mount_root(STAGE) != 1) { printf("FAIL the stage not a mount root\n"); return 1; }

	/* ProtectProc=: a proc of its own over the stage's, its fixed names walked,
	 * then gone with the namespace (its cached /proc/sys must not take the
	 * names every proc shares with it) */
	const char *sp = STAGE "/proc";
	if (mount("proc", sp, "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL)) return fail("second proc");
	struct stat pst;
	if (stat(STAGE "/proc/sys/kernel/hostname", &pst) || stat(STAGE "/proc/sysrq-trigger", &pst))
		return fail("names in the second proc");
	if (umount(sp)) return fail("umount the second proc");

	/* ProtectHostname=: the file bound onto itself, then read-only */
	const char *dn = STAGE "/proc/sys/kernel/domainname";
	if (access(dn, F_OK)) return fail("domainname under the stage");
	if (mount_fd(dn, dn, MS_BIND | MS_REC)) return fail("bind domainname onto itself via fd");
	char opts[256];
	if (!mountinfo_has(dn, opts, sizeof opts)) {
		mountinfo_dump();
		printf("FAIL %s not in mountinfo\n", dn);
		return 1;
	}
	if (mount_fd(NULL, dn, MS_BIND | MS_REMOUNT | MS_RDONLY))
		return fail("MS_BIND|MS_REMOUNT|MS_RDONLY on domainname");
	if (!mountinfo_has(dn, opts, sizeof opts) || strncmp(opts, "ro", 2) != 0) {
		printf("FAIL domainname options after the remount: %s\n", opts);
		return 1;
	}
	int fd = open(dn, O_WRONLY);
	if (fd >= 0 || errno != EROFS) {
		printf("FAIL write open of the read-only domainname: fd %d errno %d\n", fd, errno);
		return 1;
	}

	/* ProtectKernelTunables=: /proc/sys read-only, the rest of /proc not */
	const char *ps = STAGE "/proc/sys";
	if (mount(ps, ps, NULL, MS_BIND | MS_REC, NULL)) return fail("bind /proc/sys onto itself");
	if (!mountinfo_has(ps, NULL, 0)) { mountinfo_dump(); printf("FAIL %s not in mountinfo\n", ps); return 1; }
	if (mount(NULL, ps, NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL)) return fail("remount /proc/sys ro");
	struct statvfs sv;
	if (statvfs(STAGE "/proc/sys/kernel", &sv) || !(sv.f_flag & ST_RDONLY)) {
		printf("FAIL /proc/sys/kernel not read-only\n");
		return 1;
	}
	if (statvfs(STAGE "/proc/self", &sv) || (sv.f_flag & ST_RDONLY)) {
		printf("FAIL /proc made read-only with /proc/sys\n");
		return 1;
	}

	/* InaccessiblePaths=: an empty file node bound over a file */
	const char *empty = "/tmp/svcns-inaccessible";
	int e = open(empty, O_CREAT | O_WRONLY | O_CLOEXEC, 0);
	if (e < 0) return fail("create empty node");
	close(e);
	const char *sr = STAGE "/proc/sysrq-trigger";
	if (mount_fd(empty, sr, MS_BIND)) return fail("bind empty node over /proc/sysrq-trigger");
	struct stat st;
	if (stat(sr, &st) || (st.st_mode & 07777) != 0 || !S_ISREG(st.st_mode)) {
		printf("FAIL sysrq-trigger after the bind: mode %o\n", st.st_mode);
		return 1;
	}
	/* a directory onto a file is ENOTDIR, as Linux */
	errno = 0;
	if (mount("/tmp", sr, NULL, MS_BIND, NULL) == 0 || errno != ENOTDIR) {
		printf("FAIL dir onto file: errno %d\n", errno);
		return 1;
	}

	/* the stage becomes the root, as mount_switch_root does */
	if (chdir(STAGE)) return fail("chdir stage");
	if (syscall(SYS_pivot_root, ".", ".")) return fail("pivot_root . .");
	if (umount2(".", MNT_DETACH)) return fail("umount2 . MNT_DETACH");
	if (chdir("/")) return fail("chdir /");
	fd = open("/proc/sys/kernel/domainname", O_WRONLY);
	if (fd >= 0 || errno != EROFS) {
		printf("FAIL domainname writable in the new root: fd %d errno %d\n", fd, errno);
		return 1;
	}
	fd = open("/proc/sys/kernel/domainname", O_RDONLY);
	if (fd < 0) return fail("read domainname in the new root");
	close(fd);
	return 0;
}

int main(void)
{
	if (geteuid() != 0) { puts("SKIP not root"); return 0; }
	int bad = kfree_bad();
	pid_t p = fork();
	if (p < 0) return fail("fork");
	if (p == 0) _exit(child());
	int st;
	if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st)) {
		if (!WIFEXITED(st)) puts("FAIL child died");
		return 1;
	}
	/* the caller's namespace has none of it */
	char opts[256];
	if (mountinfo_has("/proc/sys/kernel/domainname", opts, sizeof opts)) {
		puts("FAIL the bind leaked into the parent namespace");
		return 1;
	}
	int fd = open("/proc/sys/kernel/domainname", O_WRONLY);
	if (fd < 0) { printf("FAIL domainname read-only outside: errno %d\n", errno); return 1; }
	close(fd);
	struct stat hst;
	for (int i = 0; i < 4; i++)
		if (stat("/proc/sys/kernel/hostname", &hst)) { puts("FAIL /proc/sys after the second proc"); return 1; }
	if (kfree_bad() != bad) { puts("FAIL the kernel freed memory it does not own"); return 1; }
	unlink("/tmp/svcns-inaccessible");
	rmdir(STAGE);
	rmdir(FINAL);
	puts("OK");
	return 0;
}
