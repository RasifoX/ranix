/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The old root where pivot_root(2) put it is a mount like any other: mount(2) changes
 * its propagation and its flags, mount_setattr(2) finds it, mountinfo lists it there,
 * and umount2(2) takes it. Docker and Podman make it private before they detach it, for
 * every layer they unpack: that was EINVAL. What is done to it, MS_REC too, is not done
 * to the new root and its mounts. Then runc's way, pivot_root(".", ".") with the old
 * root as cwd, and systemd's, without. The namespace the caller came from sees nothing
 * of all this. Needs root. OK, or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef SYS_mount_setattr
#define SYS_mount_setattr 442
#endif
#define T "/tmp/pivotold"
static int bad;
static const char *how;
#define T0(c) do { errno = 0; if ((c) != 0) { printf("FAIL %s: %s: %s\n", how, #c, strerror(errno)); bad = 1; } } while (0)
#define ERR(c, e) do { errno = 0; if ((c) == 0 || errno != (e)) { printf("FAIL %s: %s: %s, not %s\n", how, #c, strerror(errno), #e); bad = 1; } } while (0)
#define YES(c) do { if (!(c)) { printf("FAIL %s: %s\n", how, #c); bad = 1; } } while (0)

static char info[65536];
static const char *slurp(const char *p)
{
	size_t n = 0; ssize_t r;
	int fd = open(p, O_RDONLY);
	while (fd >= 0 && (r = read(fd, info + n, sizeof info - 1 - n)) > 0) n += (size_t)r;
	close(fd);
	info[n] = 0;
	return info;
}

/* The mountinfo line of the mount at, its options and optional fields; how many lines */
static int line(const char *at, char *out)
{
	int n = 0;
	*out = 0;
	slurp("/proc/self/mountinfo");
	for (char *s, *l = strtok_r(info, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) {
		char mp[256], rest[512];
		if (sscanf(l, "%*d %*d %*s %*s %255s %511[^\n]", mp, rest) != 2 || strcmp(mp, at)) continue;
		char *e = strstr(rest, " - ");
		if (e) *e = 0;
		strcpy(out, rest);
		n++;
	}
	return n;
}
static int has(const char *at, const char *what) { char o[512]; return line(at, o) > 0 && strstr(o, what) != NULL; }

/* the ID of the mount at at, or its parent's */
static int id(const char *at, int parent)
{
	slurp("/proc/self/mountinfo");
	for (char *s, *l = strtok_r(info, "\n", &s); l; l = strtok_r(NULL, "\n", &s)) {
		char mp[256];
		int i, p;
		if (sscanf(l, "%d %d %*s %*s %255s", &i, &p, mp) == 3 && !strcmp(mp, at)) return parent ? p : i;
	}
	return -1;
}

/* a namespace of its own, and the new root: a tmpfs, or a directory bound onto itself */
static const char *new_root(int bind)
{
	const char *r = bind ? T "/dir" : T;
	T0(unshare(CLONE_NEWNS));
	T0(mount("", "/", "", MS_SLAVE | MS_REC, ""));
	T0(mount("t", T, "tmpfs", 0, ""));
	T0(mount("", T, "", MS_PRIVATE, ""));
	if (bind) {
		T0(mkdir(r, 0755));
		T0(mount(r, r, "", MS_BIND | MS_REC, ""));
		T0(mount("", r, "", MS_PRIVATE | MS_REC, ""));
	}
	T0(chdir(r));
	T0(mkdir("proc", 0755));
	T0(mkdir("sub", 0755));
	T0(mkdir("plain", 0755));
	T0(mkdir(".old", 0700));
	T0(mkdir("new", 0755));
	T0(mount("p", "proc", "proc", 0, ""));
	T0(mount("s", "sub", "tmpfs", 0, ""));
	return r;
}

static void docker(int bind)
{
	const char *r = new_root(bind);
	char old[64];
	snprintf(old, sizeof old, "%s/.old", r);
	T0(syscall(SYS_pivot_root, r, old));
	T0(chdir("/"));
	T0(mount("", "/sub", "", MS_SHARED, ""));
	char o[512];
	YES(line("/.old", o) == 1);
	YES(id("/.old", 1) == id("/", 0) && id("/", 1) != id("/.old", 0));
	T0(mount("", "/.old", "", MS_SLAVE | MS_REC, ""));
	T0(mount("", "/.old", "", MS_SHARED, ""));
	YES(has("/.old", "shared:"));
	YES(!has("/", "shared:"));
	T0(mount("", "/.old", "", MS_PRIVATE | MS_REC, ""));
	YES(!has("/.old", "shared:") && !has("/.old", "master:"));
	YES(has("/sub", "shared:"));                /* not below the old root */
	struct { uint64_t set, clr, prop, userns; } at = { .prop = MS_SHARED };
	T0(syscall(SYS_mount_setattr, AT_FDCWD, "/.old", 0, &at, sizeof at));
	YES(has("/.old", "shared:"));
	T0(mount("", "/", "", MS_PRIVATE | MS_REC, ""));   /* the old root is below the new */
	YES(!has("/.old", "shared:") && !has("/sub", "shared:"));
	T0(mount("", "/.old", "", MS_REMOUNT | MS_BIND | MS_RDONLY, ""));
	YES(has("/.old", "ro"));
	T0(mkdir("/written", 0755));                /* the new root is not read-only */
	ERR(mount("", "/plain", "", MS_PRIVATE, ""), EINVAL);
	ERR(umount2("/plain", MNT_DETACH), EINVAL);
	T0(umount2("/.old", MNT_DETACH));
	YES(line("/.old", o) == 0);
	ERR(mount("", "/.old", "", MS_PRIVATE | MS_REC, ""), EINVAL);
	ERR(umount2("/.old", MNT_DETACH), EINVAL);
	T0(rmdir("/.old"));
	T0(access("/new", F_OK));
}

static void dot(int bind, int cwd_old)
{
	new_root(bind);
	int oldfd = open("/", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
	T0(syscall(SYS_pivot_root, ".", "."));
	if (cwd_old) {
		T0(fchdir(oldfd));
		T0(mount("", ".", "", MS_SLAVE | MS_REC, ""));
		T0(mount("", ".", "", MS_PRIVATE | MS_REC, ""));
	}
	close(oldfd);
	T0(umount2(".", MNT_DETACH));
	T0(chdir("/"));
	T0(access("/new", F_OK));
	YES(access("/tmp/pivotold", F_OK) != 0);
	char o[512];
	YES(line("/", o) == 1);
	T0(mount("", "/", "", MS_SHARED, ""));
	YES(has("/", "shared:"));
	T0(mount("", "/", "", MS_PRIVATE | MS_REC, ""));
	YES(!has("/", "shared:"));
}

/* the first option of the mount at at */
static int ro(const char *at) { char o[512]; return line(at, o) > 0 && !strncmp(o, "ro", 2); }

struct attr { uint64_t set, clr, prop, userns; };
static int all_ro(const char *at)
{
	struct attr a = { .set = 1 };   /* MOUNT_ATTR_RDONLY */
	return (int)syscall(SYS_mount_setattr, AT_FDCWD, at, 0x8000 /* AT_RECURSIVE */, &a, sizeof a);
}

/* mount_setattr(AT_RECURSIVE) on the old root, or on the new one, which has it below */
static void recursive(int new)
{
	new_root(0);
	T0(syscall(SYS_pivot_root, ".", ".old"));
	T0(chdir("/"));
	T0(all_ro(new ? "/" : "/.old"));
	YES(ro("/.old") && ro("/") == new && ro("/sub") == new && ro("/proc") == new);
}

/* a chroot away from it does not see it; a copy of the namespace has it and drops it */
static void seen(void)
{
	new_root(0);
	T0(mkdir("new/proc", 0755));
	T0(mount("p", "new/proc", "proc", 0, ""));
	T0(syscall(SYS_pivot_root, ".", ".old"));
	T0(chdir("/"));
	char o[512];
	if (fork() == 0) {
		bad = 0;
		T0(unshare(CLONE_NEWNS));
		YES(line("/.old", o) == 1 && id("/.old", 1) == id("/", 0));
		T0(mount("", "/.old", "", MS_PRIVATE | MS_REC, ""));
		T0(umount2("/.old", MNT_DETACH));
		YES(line("/.old", o) == 0);
		fflush(stdout);
		_exit(bad);
	}
	int st = -1, n = 0;
	wait(&st);
	YES(st == 0);
	YES(line("/.old", o) == 1);
	T0(chroot("/new"));
	T0(chdir("/"));
	for (const char *p = slurp("/proc/self/mountinfo"); *p; p++) n += *p == '\n';
	YES(n == 1 && line("/proc", o) == 1);
}

/* put_old on a mount of the new root, and the new root on a mount of the old one */
static void between(void)
{
	T0(unshare(CLONE_NEWNS));
	T0(mount("", "/", "", MS_PRIVATE | MS_REC, ""));
	T0(mount("c", T, "tmpfs", 0, ""));
	T0(mkdir(T "/b", 0755));
	T0(mount("t", T "/b", "tmpfs", 0, ""));
	int under = open(T, O_DIRECTORY | O_RDONLY);
	T0(chdir(T "/b"));
	T0(mkdir("proc", 0755));
	T0(mkdir("sub", 0755));
	T0(mount("p", "proc", "proc", 0, ""));
	T0(mount("s", "sub", "tmpfs", 0, ""));
	T0(mkdir("sub/.old", 0755));
	T0(syscall(SYS_pivot_root, ".", "sub/.old"));
	T0(chdir("/"));
	T0(mount("", "/", "", MS_SHARED | MS_REC, ""));
	YES(has("/sub/.old", "shared:"));
	T0(mount("", "/sub/.old", "", MS_PRIVATE | MS_REC, ""));
	YES(!has("/sub/.old", "shared:") && has("/", "shared:") && has("/sub", "shared:") && has("/proc", "shared:"));
	T0(all_ro("/sub/.old"));
	YES(ro("/sub/.old") && !ro("/") && !ro("/sub") && !ro("/proc"));
	ERR(mkdirat(under, "w", 0755), EROFS);
	T0(all_ro("/sub"));
	YES(ro("/sub") && !ro("/") && !ro("/proc"));
	close(under);
}

int main(void)
{
	if (geteuid() != 0) { puts("OK (not root)"); return 0; }
	mkdir(T, 0755);
	char *before = strdup(slurp("/proc/self/mountinfo"));
	static const char *const name[] = { "tmpfs", "bind", "runc, tmpfs", "runc, bind", "systemd, tmpfs", "systemd, bind",
	                                    "recursive on the old", "recursive on the new", "seen", "between" };
	for (int i = 0; i < 10; i++) {
		fflush(stdout);
		pid_t c = fork();
		if (c == 0) {
			how = name[i];
			if (i < 2) docker(i);
			else if (i < 6) dot(i & 1, i < 4);
			else if (i < 8) recursive(i & 1);
			else if (i == 8) seen();
			else between();
			fflush(stdout);
			_exit(bad);
		}
		int st = -1;
		waitpid(c, &st, 0);
		if (st) bad = 1;
		if (st && !WIFEXITED(st)) printf("FAIL %s: status %x\n", name[i], st);
		how = "the caller's namespace";
		YES(strcmp(before, slurp("/proc/self/mountinfo")) == 0);
	}
	rmdir(T);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
