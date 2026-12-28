/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * A directory of /proc or /sys is the same one however often it is looked up:
 * st_ino stays, a listing gives the same number, and ".." of one that was
 * reached name by name is the directory it was reached from. udev's write to
 * ATTR{../uevent} of a sound card went to the card itself for ever without it.
 * What took over a pid or a device's name is another directory.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/dm-ioctl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

#define STEP (O_PATH | O_NOFOLLOW | O_CLOEXEC)

static int bad, shown, dirs, ents;
#define FAIL(...) do { bad++; if (shown++ < 12) { printf("FAIL " __VA_ARGS__); putchar('\n'); } } while (0)

static int same(const struct stat *a, const struct stat *b) { return a->st_ino == b->st_ino && a->st_dev == b->st_dev; }

/* name in the directory at: its number twice, and ".." of it */
static int step(int at, const char *name, const char *path)
{
	struct stat here, a, b, up;
	int fd = openat(at, name, STEP);
	if (fd < 0) return -1;
	if (fstat(at, &here) || fstat(fd, &a)) { FAIL("%s: fstat: %s", path, strerror(errno)); return fd; }
	if (!S_ISDIR(a.st_mode)) return fd;
	if (fstatat(at, name, &b, AT_SYMLINK_NOFOLLOW) || !same(&a, &b))
		FAIL("%s: number %llx, then %llx", path, (long long)a.st_ino, (long long)b.st_ino);
	int u = openat(fd, "..", STEP | O_DIRECTORY);
	if (u < 0 || fstat(u, &up)) FAIL("%s: ..: %s", path, strerror(errno));
	else if (!same(&up, &here)) FAIL("%s: .. is %s", path, same(&up, &a) ? "the directory itself" : "another directory");
	if (u >= 0) close(u);
	dirs++;
	return fd;
}

/* to path, one name at a time, and up again by ".." */
static void walk(const char *path)
{
	char name[256];
	struct stat st[24], up;
	int n = 0, fd = open("/", O_PATH | O_DIRECTORY);
	fstat(fd, &st[0]);
	for (const char *p = path; *p; ) {
		int k = 0;
		while (*p == '/') p++;
		while (*p && *p != '/') name[k++] = *p++;
		name[k] = 0;
		int c = step(fd, name, path);
		if (c < 0) { FAIL("%s: %s: %s", path, name, strerror(errno)); close(fd); return; }
		close(fd);
		fstat(fd = c, &st[++n]);
	}
	while (n--) {
		int u = openat(fd, "..", STEP | O_DIRECTORY);
		if (u < 0 || fstat(u, &up) || !same(&up, &st[n])) { FAIL("%s: the way up ends %d below /", path, n + 1); if (u >= 0) close(u); break; }
		close(fd);
		fd = u;
	}
	close(fd);
}

/* everything below the directory fd, which it closes */
static void tree(int at, const char *path, dev_t dev, int depth)
{
	int l = openat(at, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	DIR *d = l < 0 ? NULL : fdopendir(l);
	if (!d) { if (l >= 0) close(l); close(at); return; }
	for (struct dirent *e; (e = readdir(d)); ) {
		char sub[1024];
		struct stat st;
		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
		if (fstatat(at, e->d_name, &st, AT_SYMLINK_NOFOLLOW) || st.st_dev != dev) continue;
		snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
		ents++;
		if (st.st_ino != e->d_ino) FAIL("%s: listed as %llx, is %llx", sub, (long long)e->d_ino, (long long)st.st_ino);
		if (!S_ISDIR(st.st_mode)) continue;
		int fd = step(at, e->d_name, sub);
		if (fd >= 0 && depth) tree(fd, sub, dev, depth - 1);
		else if (fd >= 0) close(fd);
	}
	closedir(d);
	close(at);
}

static void all_of(const char *path, int depth)
{
	struct stat st;
	int fd = open(path, O_PATH | O_DIRECTORY);
	if (fd < 0 || fstat(fd, &st)) { FAIL("%s: %s", path, strerror(errno)); return; }
	tree(fd, path, st.st_dev, depth);
}

static pid_t idle_child(void)
{
	pid_t p = fork();
	if (!p) { pause(); _exit(0); }
	return p;
}

static const char *path_of(pid_t p)
{
	static char path[32];
	snprintf(path, sizeof path, "/proc/%d", p);
	return path;
}

/* a pid given to another process */
static void reused(void)
{
	static const char *const in[] = { "", "/fd", "/task", "/ns", "/fdinfo", "/task/%d", "/task/%d/fd" };
	enum { N = sizeof in / sizeof in[0] };
	struct stat was[N], now, up, st;
	int fd[N];
	char f[64], path[96];
	pid_t p = idle_child(), q = 0;
	while (p > 0 && p < 400) {   /* the pids below 300 are not given again */
		kill(p, SIGKILL);
		waitpid(p, NULL, 0);
		p = idle_child();
	}
	for (int i = 0; i < N; i++) {
		snprintf(f, sizeof f, "/proc/%d%s", p, in[i]);
		snprintf(path, sizeof path, f, p);
		fd[i] = open(path, O_PATH | O_DIRECTORY);
		if (fd[i] < 0 || fstat(fd[i], &was[i])) FAIL("%s: %s", path, strerror(errno));
	}
	int held = open(path_of(p), O_RDONLY | O_DIRECTORY);
	if (syscall(SYS_pidfd_send_signal, held, 0, NULL, 0)) FAIL("a directory does not stand for its task: %s", strerror(errno));
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
	if (syscall(SYS_pidfd_send_signal, held, 0, NULL, 0) != -1 || errno != ESRCH) FAIL("the task has ended, and its directory stands for one");
	for (long i = 0; i < 5000000 && q != p; i++) {
		q = vfork();
		if (!q) { if (getpid() != p) _exit(0); execl("/proc/self/exe", "idle", (char *)0); _exit(1); }
		if (q < 0) break;
		if (q != p) waitpid(q, NULL, 0);
	}
	if (q != p) { FAIL("pid %d was not given again", p); return; }
	snprintf(path, sizeof path, "/proc/%d", p);
	stat(path, &now);
	for (int i = 0; i < N; i++) {
		snprintf(f, sizeof f, "/proc/%d%s", p, in[i]);
		snprintf(path, sizeof path, f, p);
		if (stat(path, &st)) FAIL("%s: %s", path, strerror(errno));
		else if (same(&st, &was[i])) FAIL("%s: the number of the process before", path);
		int u = openat(fd[i], "..", STEP | O_DIRECTORY);
		if (u >= 0 && !fstat(u, &up) && same(&up, &now)) FAIL("%s of the process before: .. leads into the new one", path);
		if (u >= 0) close(u);
	}
	int now_fd = open(path_of(p), O_RDONLY | O_DIRECTORY);
	if (syscall(SYS_pidfd_send_signal, held, 0, NULL, 0) != -1 || errno != ESRCH) FAIL("the directory of the process before is taken for the new one");
	if (syscall(SYS_pidfd_send_signal, now_fd, 0, NULL, 0)) FAIL("the directory of the new process: %s", strerror(errno));
	close(now_fd);
	close(held);
	int c = openat(fd[0], "fd", O_PATH | O_DIRECTORY);
	if (c >= 0) FAIL("/proc/%d of the process before shows the new one's fd", p);
	kill(q, SIGKILL);
	waitpid(q, NULL, 0);
	for (int i = 0; i < N; i++) close(fd[i]);
	printf("pid %d given again\n", p);
}

static int dm(int fd, unsigned long req, struct dm_ioctl *d)
{
	memset(d, 0, sizeof *d);
	d->version[0] = DM_VERSION_MAJOR;
	d->data_size = sizeof *d;
	strcpy(d->name, "dirident");
	return ioctl(fd, req, d);
}

/* a disk of 8 sectors that fail; Linux shows it once it has a table */
static int dm_make(int fd, struct dm_ioctl *d)
{
	struct { struct dm_ioctl d; struct dm_target_spec t; char none[8]; } l;
	if (dm(fd, DM_DEV_CREATE, d)) return -1;
	memset(&l, 0, sizeof l);
	l.d.version[0] = DM_VERSION_MAJOR;
	strcpy(l.d.name, d->name);
	l.d.data_size = sizeof l;
	l.d.data_start = sizeof l.d;
	l.d.target_count = 1;
	l.t.length = 8;
	strcpy(l.t.target_type, "error");
	return ioctl(fd, DM_TABLE_LOAD, &l);
}

/* a disk that left, and another of its name */
static void removed(void)
{
	char dir[96], queue[112];
	struct stat a, b, c, up;
	struct dm_ioctl t;
	int m = open("/m/dm-mod.ko", O_RDONLY);
	if (m >= 0) { if (syscall(SYS_finit_module, m, "", 0)) perror("dm-mod.ko"); close(m); }
	int ctl = open("/dev/mapper/control", O_RDWR);
	if (ctl < 0 || dm_make(ctl, &t)) { printf("no disk to remove: %s\n", strerror(errno)); return; }
	snprintf(dir, sizeof dir, "/sys/devices/virtual/block/dm-%u", minor(t.dev));
	snprintf(queue, sizeof queue, "%s/queue", dir);
	walk(queue);
	int d = open(dir, O_PATH), q = open(queue, O_PATH);
	if (d < 0 || q < 0 || fstat(d, &a) || fstat(q, &b)) { FAIL("%s: %s", queue, strerror(errno)); return; }
	if (dm(ctl, DM_DEV_REMOVE, &t)) FAIL("remove: %s", strerror(errno));
	if (!stat(dir, &c)) FAIL("%s is still there", dir);
	if (dm_make(ctl, &t)) FAIL("create again: %s", strerror(errno));
	if (stat(dir, &c)) FAIL("%s again: %s", dir, strerror(errno));
	else if (same(&c, &a)) FAIL("%s: the number of the disk before", dir);
	int u = openat(q, "..", STEP | O_DIRECTORY);
	if (u >= 0 && !fstat(u, &up) && same(&up, &c)) FAIL("queue of the disk before: .. leads into the new one");
	if (!stat(queue, &c) && same(&c, &b)) FAIL("%s: the number of the disk before", queue);
	walk(queue);
	dm(ctl, DM_DEV_REMOVE, &t);
	printf("%s removed and made again\n", strrchr(dir, '/') + 1);
}

/* ".." ends at the task's root */
static void rooted(const char *to, const char *const *way)
{
	struct stat root, st;
	pid_t p = fork();
	if (!p) {
		int fd = -1;
		if (chroot(to) || chdir("/") || stat("/", &root) || (fd = open("/", O_PATH)) < 0) _exit(1);
		while (*way) if ((fd = openat(fd, *way++, STEP)) < 0) _exit(2);
		for (int i = 0; i < 8; i++) if ((fd = openat(fd, "..", STEP | O_DIRECTORY)) < 0) _exit(3);
		_exit(fstat(fd, &st) || !same(&st, &root) ? 4 : 0);
	}
	int w = -1;
	waitpid(p, &w, 0);
	if (w) FAIL("in a chroot to %s: %x", to, w);
}

int main(int argc, char **argv)
{
	char path[96];
	if (argc > 0 && !strcmp(argv[0], "idle")) { pause(); return 0; }
	if (geteuid()) { puts("skip: needs root"); return 0; }
	setvbuf(stdout, NULL, _IOLBF, 0);
	static const char *const own[] = { "", "/fd", "/fdinfo", "/ns", "/task", "/task/%d", "/task/%d/fd" };
	pid_t p = idle_child();
	for (unsigned i = 0; i < sizeof own / sizeof own[0]; i++) {
		char f[64];
		snprintf(f, sizeof f, "/proc/%d%s", p, own[i]);
		snprintf(path, sizeof path, f, p);
		walk(path);
	}
	snprintf(path, sizeof path, "/proc/%d", p);
	all_of(path, 0);
	strcat(path, "/fd");
	all_of(path, 0);
	snprintf(path, sizeof path, "/proc/%d/task", p);
	all_of(path, 1);
	kill(p, SIGKILL);
	waitpid(p, NULL, 0);
	all_of("/proc/sys", 8);
	walk("/sys/devices/system/cpu/cpu0");
	walk("/sys/devices/virtual/net/lo/statistics");
	printf("proc: %d directories, %d entries\n", dirs, ents);
	all_of("/sys", 24);
	printf("all: %d directories, %d entries\n", dirs, ents);
	reused();
	removed();
	rooted("/sys", (const char *const[]){ "devices", "virtual", "net", "lo", "statistics", NULL });
	rooted("/proc", (const char *const[]){ "1", "task", "1", "fd", NULL });
	if (bad > shown || bad > 12) printf("%d in all\n", bad);
	puts(bad ? "dirident FAIL" : "dirident OK");
	return !!bad;
}
