/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* One name that two tasks change, or one changes and the other uses. A change is two
 * steps, the filesystem's and the name cache's; the test kernel (ranix.test_hooks,
 * PR_RANIX_TEST_HOOK) sleeps 200 ms between them, and the other task comes in there:
 *   removed   a file renamed to x and removed from there: x is gone for good
 *   made      a renamed to x: a is free at once, a new a is another file
 *   refused   a rmdir that fails leaves its directory fit to mount on
 *   gone      a directory being removed is not mounted on
 *   moved     a directory just renamed is mounted on under its new name
 *   killed    a task that waits for a name dies when killed
 *   raced     a mount that worked is there, however a rmdir of its place was timed
 * test_nameorder DIR...  Linux passes (there the first step and the second are one). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define HOOK    0x52580020
#define RENAMED 4            /* after a rename's filesystem answered */
#define REMOVE  16           /* before a remove's filesystem is asked */

static int bad, hooks;
static volatile int *begun;
static const char *top;
static char A[128], X[128], F[160];

#define CHECK(ok, ...) do { if (!(ok)) { printf("FAIL %s: ", top); printf(__VA_ARGS__); printf("\n"); bad++; } } while (0)

static long now_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int res(int r) { return r ? errno : 0; }

static int make(const char *p, const char *text)
{
	int fd = open(p, O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0) return errno;
	ssize_t n = write(fd, text, strlen(text));
	close(fd);
	return n == (ssize_t)strlen(text) ? 0 : EIO;
}

/* Does p sleep, or is it over? */
static int still(pid_t p)
{
	char b[256];
	snprintf(b, sizeof b, "/proc/%d/stat", p);
	int fd = open(b, O_RDONLY);
	ssize_t n = fd < 0 ? 0 : read(fd, b, sizeof b - 1);
	if (fd >= 0) close(fd);
	if (n <= 0) return 0;
	b[n] = 0;
	char *e = strrchr(b, ')');
	return e && e[1] && strchr("SDZ", e[2]);
}

/* what a task of its own does, slowed by the hook: its errno, 0 when it worked */
static pid_t slowly(int hook, int (*f)(void))
{
	*begun = 0;
	pid_t p = fork();
	if (p == 0) { prctl(HOOK, hook, 0, 0, 0); *begun = 1; _exit(f()); }
	/* asleep for 30 ms: it is between its two steps now, on a busy machine too */
	for (int n = 0; n < 6; usleep(5000)) n = *begun && still(p) ? n + 1 : 0;
	return p;
}

static int ended(pid_t p)
{
	int st;
	if (waitpid(p, &st, 0) != p) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : -WTERMSIG(st);
}

static int do_rename(void) { return res(rename(A, X)); }
static int do_rmdir(void)  { return res(rmdir(A)); }
static int do_stat(void)   { struct stat st; return res(stat(X, &st)); }

static const char *name(int e) { return e ? strerrorname_np(e) : "0"; }

static void removed(void)
{
	struct stat st;
	int r = make(A, "a");
	CHECK(!r, "removed: make: %s", name(r));
	pid_t p = slowly(RENAMED, do_rename);
	r = res(unlink(X));
	CHECK(!r, "removed: unlink of the new name: %s", name(r));
	r = ended(p);
	CHECK(!r, "removed: rename: %s", name(r));
	r = res(stat(X, &st));
	CHECK(r == ENOENT, "removed: the new name after its unlink: %s, not ENOENT", name(r));
	r = res(stat(A, &st));
	CHECK(r == ENOENT, "removed: the old name: %s, not ENOENT", name(r));
	r = make(X, "x");
	CHECK(!r, "removed: a new file under the name: %s", name(r));
	unlink(X);
}

static void made(void)
{
	struct stat a, x;
	int r = make(A, "old");
	CHECK(!r, "made: make: %s", name(r));
	pid_t p = slowly(RENAMED, do_rename);
	r = make(A, "newer");
	CHECK(!r, "made: a new file under the old name: %s", name(r));
	r = ended(p);
	CHECK(!r, "made: rename: %s", name(r));
	int ra = res(stat(A, &a)), rx = res(stat(X, &x));
	CHECK(!ra && !rx && a.st_ino != x.st_ino && a.st_size == 5 && x.st_size == 3,
	      "made: old name %s, %ld bytes, new name %s, %ld bytes", name(ra), ra ? 0 : (long)a.st_size, name(rx), rx ? 0 : (long)x.st_size);
	unlink(A); unlink(X);
}

static void refused(void)
{
	mkdir(A, 0755);
	snprintf(F, sizeof F, "%s/f", A);
	make(F, "f");
	pid_t p = slowly(REMOVE, do_rmdir);
	int r = res(mount("order", A, "tmpfs", 0, NULL));
	CHECK(!r, "refused: mount on a directory whose rmdir fails: %s", name(r));
	int e = ended(p);
	CHECK(e == ENOTEMPTY || e == EBUSY, "refused: rmdir of a full directory: %s", name(e));
	if (!r) CHECK(!umount(A), "refused: umount: %s", strerror(errno));
	CHECK(!unlink(F), "refused: unlink of its file: %s", strerror(errno));
	CHECK(!rmdir(A), "refused: rmdir at the end: %s", strerror(errno));
}

static void gone(void)
{
	struct stat st;
	mkdir(A, 0755);
	pid_t p = slowly(REMOVE, do_rmdir);
	int r = res(mount("order", A, "tmpfs", 0, NULL));
	CHECK(r == ENOENT, "gone: mount on a directory being removed: %s, not ENOENT", name(r));
	if (!r) umount(A);
	r = ended(p);
	CHECK(!r, "gone: rmdir: %s", name(r));
	r = res(stat(A, &st));
	CHECK(r == ENOENT, "gone: afterwards: %s, not ENOENT", name(r));
	rmdir(A);
}

static void moved(void)
{
	mkdir(A, 0755);
	pid_t p = slowly(RENAMED, do_rename);
	int r = res(mount("order", X, "tmpfs", 0, NULL));
	CHECK(!r, "moved: mount on the new name: %s", name(r));
	int e = ended(p);
	CHECK(!e, "moved: rename: %s", name(e));
	if (!r) CHECK(!umount(X), "moved: umount: %s", strerror(errno));
	CHECK(!rmdir(X), "moved: rmdir: %s", strerror(errno));
}

static void killed(void)
{
	/* it must be gone while the change is still between its steps; a busy machine
	 * may be too slow to show that at the first try */
	int first = 0;
	for (int i = 0; i < 10 && !first; i++) {
		siginfo_t over = {0};
		make(A, "a");
		pid_t p = slowly(RENAMED, do_rename), w = slowly(0, do_stat);
		kill(w, SIGKILL);
		ended(w);
		waitid(P_PID, (id_t)p, &over, WEXITED | WNOHANG | WNOWAIT);
		first = !hooks || !over.si_pid;
		int r = ended(p);
		CHECK(!r, "killed: rename: %s", name(r));
		unlink(X);
	}
	CHECK(first, "killed: a task that waits for a name died only after the change was over");
}

static void raced(void)
{
	int mounts = 0, lost = 0;
	pid_t p = fork();
	if (p == 0) for (;;) rmdir(A);
	for (long end = now_ms() + 700; !lost && now_ms() < end; ) {
		struct stat a, t;
		mkdir(A, 0755);
		if (mount("order", A, "tmpfs", 0, NULL)) continue;   /* the rmdir was first */
		mounts++;
		lost = stat(top, &t) || stat(A, &a) || a.st_dev == t.st_dev;
		if (!lost) umount(A);
	}
	kill(p, SIGKILL);
	ended(p);
	CHECK(!lost, "raced: mount %d worked, and is not there", mounts);
	CHECK(mounts, "raced: no mount worked");
	if (lost) umount2(A, MNT_DETACH);
	rmdir(A);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	begun = mmap(NULL, sizeof *begun, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	hooks = !prctl(HOOK, 0, 0, 0, 0);
	if (!hooks) puts("no test hooks: the changes take no longer than they do");
	for (int i = 1; i < argc; i++) {
		top = argv[i];
		snprintf(A, sizeof A, "%s/order-a", top);
		snprintf(X, sizeof X, "%s/order-x", top);
		removed(); made(); refused(); gone(); moved(); killed(); raced();
	}
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
