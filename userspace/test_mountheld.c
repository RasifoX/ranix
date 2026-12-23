/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A mount that is still held by a file or a context after it was taken off its
 * place, and a tree shown by a second mount after the first is gone:
 *   1. a clone (open_tree) of a mount that fsmount made and nobody attached, put in
 *      place, keeps its files once the first is closed
 *   2. a mount picked (fspick) and then unmounted can be told its options again
 *   3. a bind of a tree another mount namespace shows, reached by /proc/PID/root,
 *      keeps the files it had once that namespace is gone
 *   4. asking a file whether it is a mount's root, cloning by it, statx of it and
 *      moving the mount by it, while another task mounts and unmounts lazily, for
 *      3 seconds
 * Runs in mount namespaces of its own. Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define D1 "/tmp/mheld-a"
#define D2 "/tmp/mheld-b"
#define EMPTY 0x1000   /* AT_EMPTY_PATH */
static volatile int bad, over;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); bad = 1; } while (0)

static int fsopen_(const char *t) { return (int)syscall(430, t, 1); }
static int fsconfig_(int fd, unsigned c, const char *k, const char *v) { return (int)syscall(431, fd, c, k, v, 0); }
static int open_tree_(int d, const char *p, unsigned f) { return (int)syscall(428, d, p, f | O_CLOEXEC); }

/* makes others reuse memory that was let go */
static void stir(void)
{
	char p[64];
	for (int i = 0; i < 300; i++) { snprintf(p, sizeof p, "/tmp/mheld-s%d", i); close(open(p, O_CREAT | O_RDWR, 0600)); }
	for (int i = 0; i < 300; i++) { snprintf(p, sizeof p, "/tmp/mheld-s%d", i); unlink(p); }
}

static void has_file(const char *what, const char *path, const char *want)
{
	char b[16] = "";
	int fd = open(path, O_RDONLY);
	if (fd < 0 || read(fd, b, sizeof b - 1) < 0 || strcmp(b, want)) FAILF("%s: \"%s\" (%s)\n", what, b, fd < 0 ? strerror(errno) : "read");
	if (fd >= 0) close(fd);
}

static void put_file(int dir, const char *name, const char *s)
{
	int fd = openat(dir, name, O_CREAT | O_WRONLY, 0600);
	if (fd < 0 || write(fd, s, strlen(s)) < 0) FAILF("write %s: %s\n", name, strerror(errno));
	if (fd >= 0) close(fd);
}

static void clone_outlives(void)
{
	int fs = fsopen_("tmpfs");
	if (fs < 0 || fsconfig_(fs, 6, NULL, NULL)) { FAILF("fsopen: %s\n", strerror(errno)); return; }
	int a = (int)syscall(432, fs, 1, 0);
	if (a < 0) { FAILF("fsmount: %s\n", strerror(errno)); return; }
	put_file(a, "f", "one");
	int b = open_tree_(a, "", 1 | EMPTY);
	if (b < 0) {   /* Linux before 6.15 clones no tree that is in no namespace */
		if (errno != EINVAL) FAILF("open_tree: %s\n", strerror(errno));
		close(a); close(fs);
		return;
	}
	if (syscall(429, b, "", AT_FDCWD, D1, 4)) FAILF("move_mount: %s\n", strerror(errno));
	close(b); close(a); close(fs);
	stir();
	has_file("a clone after its original", D1 "/f", "one");
	umount2(D1, MNT_DETACH);
}

static void picked_then_unmounted(void)
{
	if (mount("none", D1, "tmpfs", 0, "size=1m")) { FAILF("mount: %s\n", strerror(errno)); return; }
	int fs = (int)syscall(433, AT_FDCWD, D1, 1);
	if (fs < 0) { FAILF("fspick: %s\n", strerror(errno)); return; }
	if (umount2(D1, MNT_DETACH)) FAILF("umount: %s\n", strerror(errno));
	stir();
	if (fsconfig_(fs, 1, "size", "2097152")) FAILF("size: %s\n", strerror(errno));
	if (fsconfig_(fs, 7, NULL, NULL)) FAILF("reconfigure: %s\n", strerror(errno));
	close(fs);
}

static void other_namespaces_tree(void)
{
	int up[2], down[2];
	char c, p[64];
	if (pipe(up) || pipe(down)) return;
	pid_t k = fork();
	if (!k) {
		close(up[0]); close(down[1]);
		if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL) || mount("none", D1, "tmpfs", 0, NULL)) _exit(1);
		put_file(AT_FDCWD, D1 "/f", "two");
		if (write(up[1], "x", 1) != 1 || read(down[0], &c, 1) < 0) _exit(1);
		_exit(0);
	}
	close(up[1]); close(down[0]);
	if (read(up[0], &c, 1) != 1) FAILF("the other namespace\n");
	snprintf(p, sizeof p, "/proc/%d/root" D1, k);
	/* Linux binds only what its own namespace shows: EINVAL */
	int r = mount(p, D2, NULL, MS_BIND, NULL), e = errno, there = !r && access(D2 "/f", F_OK) == 0;
	close(down[1]); close(up[0]);
	waitpid(k, NULL, 0);
	stir();
	if (r && e != EINVAL) FAILF("bind of another namespace's: %s\n", strerror(e));
	if (there) has_file("a bind after the other namespace", D2 "/f", "two");
	if (!r) umount2(D2, MNT_DETACH);
}

static volatile int shared = -1;

static void *mounter(void *a)
{
	(void)a;
	while (!over) {
		if (mount("none", D1, "tmpfs", 0, NULL)) continue;
		int fd = open(D1, O_RDONLY | O_DIRECTORY), old = __atomic_exchange_n(&shared, fd, __ATOMIC_ACQ_REL);
		umount2(D1, MNT_DETACH);
		umount2(D2, MNT_DETACH);   /* moved there first, by the mover */
		if (old >= 0) close(old);
	}
	return NULL;
}

static void *mover(void *a)
{
	(void)a;
	while (!over)
		if (shared >= 0) syscall(429, shared, "", AT_FDCWD, D2, 4);
	return NULL;
}

static void *asker(void *a)
{
	struct statx st;
	(void)a;
	while (!over) {
		int fd = shared;
		if (fd < 0) continue;
		statx(fd, "", EMPTY, STATX_BASIC_STATS, &st);
		int t = open_tree_(fd, "", EMPTY);
		if (t >= 0) close(t);
		t = open_tree_(fd, "", 1 | EMPTY);
		if (t >= 0) { fstat(t, (struct stat[1]){ 0 }); close(t); }
	}
	return NULL;
}

static void child(void)
{
	mkdir(D1, 0755); mkdir(D2, 0755);
	clone_outlives();
	picked_then_unmounted();
	other_namespaces_tree();
	void *(*role[])(void *) = { mounter, asker, asker, mover, mover };
	pthread_t t[5];
	for (int i = 0; i < 5; i++) pthread_create(&t[i], NULL, role[i], NULL);
	sleep(3);
	over = 1;
	for (int i = 0; i < 5; i++) pthread_join(t[i], NULL);
	umount2(D2, MNT_DETACH);
	rmdir(D1); rmdir(D2);
}

int main(void)
{
	pid_t p = fork();
	int st = 0;
	if (!p) {
		alarm(60);
		if (unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL)) { printf("FAIL unshare: %s\n", strerror(errno)); fflush(stdout); _exit(1); }
		child();
		fflush(stdout);
		_exit(bad);
	}
	waitpid(p, &st, 0);
	if (WIFSIGNALED(st)) printf("FAIL signal %d\n", WTERMSIG(st));
	printf("%s\n", st ? "FAIL" : "OK");
	return st != 0;
}
