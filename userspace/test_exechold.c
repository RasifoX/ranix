/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* execve runs the file its path named, from its checks to its last byte, whatever
 * happens to descriptors and names meanwhile (Linux's bprm->file).
 *	table	another thread puts a second program at every low descriptor number and
 *		takes it away again while execve runs: the first one runs, every time
 *	name	the path is a link that leads now to a program, now to one on a noexec
 *		mount: the first runs or execve says EACCES, the second never runs
 * The programs are copies of this one, each with its own mark, which is its exit
 * status. test_exechold [seconds a stage]. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } while (0)

/* the mark: the last byte of this, 0 in the test itself */
static volatile const char mark[] = "exechold's mark:\1\2\3\4\5\6\7\0";
#define MARK (sizeof mark - 2)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* a copy of this program at to, marked m */
static int copy_marked(const char *to, char m)
{
	static char *img;
	static size_t len, at;
	if (!img) {
		int in = open("/proc/self/exe", O_RDONLY);
		struct stat st;
		if (in < 0 || fstat(in, &st)) return -1;
		img = malloc((size_t)st.st_size);
		for (ssize_t n; img && (n = read(in, img + len, (size_t)st.st_size - len)) > 0; ) len += (size_t)n;
		close(in);
		char *f = img ? memmem(img, len, (const char *)mark, sizeof mark - 1) : NULL;
		if (!f) return -1;
		at = (size_t)(f - img) + MARK;
	}
	img[at] = m;
	int out = open(to, O_CREAT | O_WRONLY | O_TRUNC, 0755);
	if (out < 0) return -1;
	int ok = write(out, img, len) == (ssize_t)len;
	return close(out) || !ok ? -1 : 0;
}

/* ── table ── */
static volatile int spinning;
static void *swapper(void *arg)
{
	int other = *(int *)arg;
	for (;;) {
		for (int fd = 3; fd < 7; fd++) dup2(other, fd);
		spinning = 1;
		for (int fd = 3; fd < 7; fd++) close(fd);
	}
	return NULL;
}

/* the exit status of path run in a child, 100 + errno if execve failed. other: the
 * program a thread of the child plays with the descriptors of, or NULL */
static int run(const char *path, const char *other)
{
	pid_t c = fork();
	if (c == 0) {
		int o = other ? open(other, O_RDONLY) : -1, high = 60;
		pthread_t t;
		if (other) {
			if (o < 0 || dup2(o, high) != high) _exit(90);
			for (int fd = 3; fd < high; fd++) close(fd);
			if (pthread_create(&t, NULL, swapper, &high)) _exit(91);
			while (!spinning) sched_yield();
		}
		execl(path, path, "--image", (char *)NULL);
		_exit(100 + errno);
	}
	int st = 0;
	if (c < 0 || waitpid(c, &st, 0) != c) return -1;
	return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}

static void table(const char *dir, double secs)
{
	char a[128], b[128];
	snprintf(a, sizeof a, "%s/a", dir); snprintf(b, sizeof b, "%s/b", dir);
	if (copy_marked(a, 11) || copy_marked(b, 12)) { FAIL("table: no copies: %s", strerror(errno)); return; }
	int r = run(b, NULL);
	if (r != 12) { FAIL("table: the second program alone gives %d", r); return; }
	int n = 0, wrong = 0, last = 0;
	for (double end = now() + secs; now() < end; n++)
		if ((r = run(a, b)) != 11) { wrong++; last = r; }
	if (wrong) FAIL("table: %d of %d runs were not the program named (last: %d, want 11)", wrong, n, last);
	printf("table: %d runs\n", n);
	unlink(a); unlink(b);
}

/* ── name ── */
static void name(const char *dir, double secs)
{
	char a[128], no[128], b[160], link[128], tmp[128];
	snprintf(a, sizeof a, "%s/a", dir); snprintf(no, sizeof no, "%s/no", dir);
	snprintf(b, sizeof b, "%s/b", no); snprintf(link, sizeof link, "%s/link", dir); snprintf(tmp, sizeof tmp, "%s/tmp", dir);
	mkdir(no, 0755);
	if (geteuid() && unshare(CLONE_NEWUSER | CLONE_NEWNS)) { printf("name: skipped, not root\n"); return; }
	if (mount("none", no, "tmpfs", MS_NOEXEC, NULL)) { printf("name: skipped, no mount: %s\n", strerror(errno)); return; }
	if (copy_marked(a, 21) || copy_marked(b, 22) || symlink(a, link)) { FAIL("name: no copies: %s", strerror(errno)); return; }
	int r = run(b, NULL);
	if (r != 100 + EACCES) FAIL("name: a program on a noexec mount gives %d, want %d", r, 100 + EACCES);
	pid_t f = fork();
	if (f == 0)
		for (;;) {
			if (!symlink(b, tmp)) rename(tmp, link);
			if (!symlink(a, tmp)) rename(tmp, link);
		}
	int n = 0, ran = 0, wrong = 0, last = 0;
	for (double end = now() + secs; now() < end; n++) {
		r = run(link, NULL);
		if (r == 21) ran++;
		else if (r != 100 + EACCES) { wrong++; last = r; }
	}
	kill(f, SIGKILL); waitpid(f, NULL, 0);
	if (wrong) FAIL("name: %d of %d runs were neither the program nor EACCES (last: %d)", wrong, n, last);
	if (!ran) FAIL("name: the program never ran");
	printf("name: %d runs, %d of them refused\n", n, n - ran - wrong);
	umount(no); rmdir(no); unlink(link); unlink(tmp); unlink(a);
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "--image")) return mark[MARK];
	double secs = argc > 1 && atof(argv[1]) > 0 ? atof(argv[1]) : 3;
	char dir[] = "/tmp/exechold.XXXXXX";
	if (!mkdtemp(dir)) { printf("FAIL %s: %s\n", dir, strerror(errno)); return 1; }
	table(dir, secs);
	fflush(stdout);
	name(dir, secs);
	rmdir(dir);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
