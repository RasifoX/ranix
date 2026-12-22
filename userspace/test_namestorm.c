/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * Many tasks make, link, move, exchange, remove and mount on a few names at once, in
 * each directory given, for SECONDS (first argument). What each call answers is a
 * matter of luck; what must hold is not:
 *  - a filesystem mounted on one of the names shows at one name, which stays, until it
 *    is unmounted
 *  - afterwards a directory lists exactly the names that are found in it, each with the
 *    inode number it is found with, and an inode has as many links as names
 *  - every name goes when it is removed, and then the directory itself
 *  - every task comes back from its last call
 *  - removed names do not stay in memory (dentry-state, where the kernel has it)
 * Root. Usage: test_namestorm SECONDS DIR... ; FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DIRS  2
#define NAMES 6
#define EXCHANGE 2
static int bad;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); bad = 1; } while (0)
static char top[128], path[DIRS][NAMES][176], under[DIRS][160];
static struct { volatile int stop; volatile long done, mounts; int mounting; dev_t dev; } *all;

static unsigned next(unsigned *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }

/* How many names show another filesystem; *at: the last of them */
static int shown(const char **at)
{
	struct stat st;
	int n = 0;
	for (int i = 0; i < DIRS * NAMES; i++) {
		const char *p = path[i / NAMES][i % NAMES];
		if (!lstat(p, &st) && st.st_dev != all->dev) { *at = p; n++; }
	}
	return n;
}

/* A mount on p, by one task at a time: two on one name would unmount each other's.
 * The directory may have got another name since the call looked p up; the one it has
 * once mounted on stays. */
static void mount_there(const char *p)
{
	const char *at = NULL;
	int n;
	if (__atomic_exchange_n(&all->mounting, 1, __ATOMIC_ACQUIRE)) return;
	if (!mount("storm", p, "tmpfs", 0, "size=64k")) {
		__atomic_add_fetch(&all->mounts, 1, __ATOMIC_RELAXED);
		if ((n = shown(&at)) != 1) FAILF("%s: mounted on, and %d names show it", p, n);
		if (at && umount2(at, MNT_DETACH)) FAILF("%s: umount: %s", at, strerror(errno));
		if ((n = shown(&at)) != 0) FAILF("%s: unmounted, and %d names show it", at, n);
	}
	__atomic_store_n(&all->mounting, 0, __ATOMIC_RELEASE);
}

static void worker(int id, unsigned seed)
{
	struct stat st;
	char mine[176];
	unsigned s = seed + 7919u * (unsigned)(id + 1);
	snprintf(mine, sizeof mine, "%s/own%d", top, id);
	close(open(mine, O_CREAT | O_WRONLY, 0644));
	long n = 0;
	for (; !all->stop; n++) {
		const char *a = path[next(&s) % DIRS][next(&s) % NAMES], *b = path[next(&s) % DIRS][next(&s) % NAMES];
		switch (next(&s) % 14) {
		case 0: case 1: close(open(a, O_CREAT | O_EXCL | O_WRONLY, 0644)); break;
		case 2: if (link(mine, a)) { } break;
		case 3: if (link(a, b)) { } break;
		case 4: case 5: if (mkdir(a, 0755)) { } break;
		case 6: case 7: if (rename(a, b)) { } break;
		case 8: syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, EXCHANGE); break;
		case 9: if (symlink("none", a)) { } break;   /* one that leads to a name would take mounts there */
		case 10: if (unlink(a)) { } break;
		case 11: if (rmdir(a)) { } break;
		case 12: stat(a, &st); lstat(b, &st); break;
		case 13: mount_there(a); break;
		}
	}
	__atomic_add_fetch(&all->done, n, __ATOMIC_RELAXED);
	unlink(mine);
	_exit(bad);
}

/* What the directories hold now: what they list is what is found, and links add up */
static void settle(void)
{
	struct { ino_t ino; nlink_t links; unsigned names; } seen[DIRS * NAMES];
	struct stat st;
	int n = 0;
	for (int d = 0; d < DIRS; d++) {
		char listed[NAMES] = {0};
		DIR *dir = opendir(under[d]);
		if (!dir) { FAILF("%s: %s", under[d], strerror(errno)); continue; }
		for (struct dirent *e; (e = readdir(dir)); ) {
			if (e->d_name[0] == '.') continue;
			int i = atoi(e->d_name + 1);
			if (listed[i]++) FAILF("%s lists %s twice", under[d], e->d_name);
			if (lstat(path[d][i], &st)) FAILF("%s lists %s, and it is not found: %s", under[d], e->d_name, strerror(errno));
			else if (st.st_ino != e->d_ino) FAILF("%s: listed as inode %lu, found as %lu", path[d][i], (long)e->d_ino, (long)st.st_ino);
		}
		closedir(dir);
		for (int i = 0; i < NAMES; i++) {
			if (lstat(path[d][i], &st)) continue;
			if (!listed[i]) FAILF("%s is found, and its directory does not list it", path[d][i]);
			if (S_ISDIR(st.st_mode)) continue;
			int k = 0;
			while (k < n && seen[k].ino != st.st_ino) k++;
			if (k == n) { seen[n].ino = st.st_ino; seen[n].links = st.st_nlink; seen[n++].names = 0; }
			seen[k].names++;
		}
	}
	for (int k = 0; k < n; k++)
		if (seen[k].links != seen[k].names) FAILF("inode %lu has %lu links and %u names", (long)seen[k].ino, (long)seen[k].links, seen[k].names);
	for (int d = 0; d < DIRS; d++) {
		for (int i = 0; i < NAMES; i++) {
			if (lstat(path[d][i], &st)) continue;
			if (S_ISDIR(st.st_mode) ? rmdir(path[d][i]) : unlink(path[d][i])) FAILF("remove %s: %s", path[d][i], strerror(errno));
			if (!lstat(path[d][i], &st)) FAILF("%s is found after it was removed", path[d][i]);
		}
		if (rmdir(under[d])) FAILF("rmdir %s: %s", under[d], strerror(errno));
	}
}

/* One line of /proc/PID/file */
static const char *proc_line(pid_t p, const char *file)
{
	static char b[4][200];
	static int at;
	char *l = b[at++ % 4];
	snprintf(l, sizeof b[0], "/proc/%d/%s", p, file);
	int fd = open(l, O_RDONLY);
	ssize_t n = fd < 0 ? 0 : read(fd, l, sizeof b[0] - 1);
	if (fd >= 0) close(fd);
	l[n > 0 ? n : 0] = 0;
	l[strcspn(l, "\n")] = 0;
	return l;
}

/* All tasks end, 20 s after they were told to at the latest */
static void gather(pid_t *task, int n)
{
	int left = n, st;
	for (double end = now() + 20; left && now() < end; ) {
		pid_t p = waitpid(-1, &st, WNOHANG);
		if (p <= 0) { usleep(5000); continue; }
		left--;
		if (st) bad = 1;
		for (int i = 0; i < n; i++) if (task[i] == p) task[i] = 0;
	}
	if (left) FAILF("%s: %d of %d tasks did not come back", top, left, n);
	for (int i = 0; i < n && left; i++)
		if (task[i]) printf("%.60s | in %.60s | %.40s\n", proc_line(task[i], "stat"), proc_line(task[i], "syscall"), proc_line(task[i], "wchan"));
	for (int i = 0; i < n; i++) if (task[i]) kill(task[i], SIGKILL);
	while (wait(&st) > 0) { }
}

static long dentries(void)
{
	char b[64] = "";
	int fd = open("/proc/sys/fs/dentry-state", O_RDONLY);
	if (fd < 0) return -1;
	if (read(fd, b, sizeof b - 1) < 0) b[0] = 0;
	close(fd);
	return atol(b);
}

static void storm(const char *dir, double secs, unsigned seed)
{
	int cpus = (int)sysconf(_SC_NPROCESSORS_ONLN), tasks = cpus < 4 ? 8 : 2 * cpus;
	snprintf(top, sizeof top, "%s/namestorm", dir);
	struct stat st;
	mkdir(top, 0755);
	if (stat(top, &st)) { FAILF("%s: %s", top, strerror(errno)); return; }
	all->dev = st.st_dev;
	for (int d = 0; d < DIRS; d++) {
		snprintf(under[d], sizeof under[d], "%s/d%d", top, d);
		if (mkdir(under[d], 0755)) { FAILF("mkdir %s: %s", under[d], strerror(errno)); return; }
		for (int i = 0; i < NAMES; i++) snprintf(path[d][i], sizeof path[d][i], "%.160s/n%d", under[d], i);
	}
	all->stop = 0; all->done = all->mounts = 0; all->mounting = 0;
	long before = dentries();
	fflush(stdout);
	pid_t task[tasks];
	for (int i = 0; i < tasks; i++) if (!(task[i] = fork())) worker(i, seed);
	double end = now() + secs;
	while (now() < end) usleep(20000);
	all->stop = 1;
	gather(task, tasks);
	settle();
	if (rmdir(top)) FAILF("rmdir %s: %s", top, strerror(errno));
	long after = dentries();
	printf("%s: %ld calls by %d tasks, %ld mounts, names in memory %ld then %ld, seed %u\n", top, all->done, tasks, all->mounts, before, after, seed);
	/* Linux keeps the names of what is not there; a kernel that does not has no reason to grow */
	if (before > 0 && after > before + 2000) FAILF("%s: %ld names stayed in memory", top, after - before);
}

int main(int argc, char **argv)
{
	double secs = argc > 1 ? atof(argv[1]) : 0;
	if (secs <= 0 || argc < 3) { puts("usage: test_namestorm SECONDS DIR..."); return 2; }
	unsigned seed = getenv("SEED") ? (unsigned)atoi(getenv("SEED")) : (unsigned)time(NULL) ^ (unsigned)getpid() << 8;
	all = mmap(NULL, sizeof *all, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL)) { perror("FAIL setup"); return 1; }
	for (int i = 2; i < argc; i++) storm(argv[i], secs, seed | 1);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
