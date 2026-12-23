/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A task shares its working directory, its files and its signal table with one
 * that is about to end, and takes its own copy at that moment (unshare, exec),
 * over and over. Whoever looks at it in /proc meanwhile sees what it has had all
 * the time: the same directory, the same file, the same ignored signal. Root.
 * "test_placeswitch SECONDS" stays that long at each part. Prints FAIL lines,
 * then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define READERS 3
#define DIR_ "/tmp/placeswitch"
#define FD 9   /* the file it holds open */

static struct shared {
	volatile int stop, over, ready, fails;   /* stop: the readers; over: the task they look at, once they have gone */
	volatile pid_t who;
	volatile long switched, looked;
	double secs;
} *sh;

#define FAIL(...) do { \
	if (__atomic_fetch_add(&sh->fails, 1, __ATOMIC_RELAXED) < 10) { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); } \
	sh->stop = 1; } while (0)

static void spin(long n) { for (volatile long i = 0; i < n; i++) ; }

static char stack[16384] __attribute__((aligned(16)));

static int short_life(void *arg)
{
	spin((long)arg);
	_exit(0);
}

/* A task that shares what with us and ends a moment later; the two delays go
 * through each other from round to round */
static pid_t sharer(int what, long round)
{
	return clone(short_life, stack + sizeof stack, CLONE_VM | what | SIGCHLD, (void *)(round % 37 * 20));
}

static void changer(int what)
{
	sh->who = getpid();
	sh->ready = 1;
	for (long n = 0; !sh->over; n++) {
		pid_t k = sharer(what, n);
		if (k < 0) { if (errno != EAGAIN && errno != ENOMEM) FAIL("clone: %s", strerror(errno)); continue; }
		spin(n % 101 * 20);
		if (unshare(what)) FAIL("unshare: %s", strerror(errno));
		waitpid(k, NULL, 0);
		sh->switched++;
	}
	_exit(0);
}

/* The same by exec, for the signal table: "test_placeswitch exec ROUND" */
static void changer_exec(long n)
{
	sh->who = getpid();
	sh->ready = 1;
	if (sh->over) _exit(0);
	while (waitpid(-1, NULL, WNOHANG) > 0) ;
	if (sharer(CLONE_SIGHAND, n) > 0) sh->switched++;
	spin(n % 101 * 20);
	char num[24];
	snprintf(num, sizeof num, "%ld", n + 1);
	execl("/proc/self/exe", "test_placeswitch", "exec", num, (char *)NULL);
	FAIL("exec: %s", strerror(errno));
	_exit(0);
}

static void link_is(const char *what, const char *want)
{
	char p[64], b[200];
	snprintf(p, sizeof p, "/proc/%d/%s", (int)sh->who, what);
	ssize_t n = readlink(p, b, sizeof b - 1);
	if (n < 0) { FAIL("%s: %s", what, strerror(errno)); return; }
	b[n] = 0;
	if (strcmp(b, want)) FAIL("%s reads \"%.80s\"", what, b);
}

static void look_place(void) { link_is("cwd", DIR_ "/here"); link_is("root", "/"); }
static void look_files(void) { link_is("fd/9", DIR_ "/shared"); }

static void look_signals(void)
{
	char p[64], b[4096];
	snprintf(p, sizeof p, "/proc/%d/status", (int)sh->who);
	int fd = open(p, O_RDONLY | O_CLOEXEC);
	if (fd < 0) { FAIL("status: %s", strerror(errno)); return; }
	ssize_t n = read(fd, b, sizeof b - 1);
	close(fd);
	b[n > 0 ? n : 0] = 0;
	unsigned long long ign = 0, cgt = 0;
	char *i = strstr(b, "SigIgn:"), *c = strstr(b, "SigCgt:");
	if (!i || !c || sscanf(i, "SigIgn: %llx", &ign) != 1 || sscanf(c, "SigCgt: %llx", &cgt) != 1)
		FAIL("status has no signal lines (%zd bytes)", n);
	else if (ign != 1ull << (SIGUSR1 - 1) || cgt) FAIL("status reads SigIgn %llx, SigCgt %llx", ign, cgt);
}

static void part(const char *name, int what, void (*look)(void))
{
	pid_t kid[1 + READERS];
	sh->stop = sh->over = sh->ready = 0;
	sh->switched = sh->looked = 0;
	if ((kid[0] = fork()) == 0) { if (what) changer(what); else changer_exec(0); }
	for (int r = 0; r < READERS; r++)
		if ((kid[1 + r] = fork()) == 0) {
			while (!sh->ready && !sh->stop) sched_yield();
			while (!sh->stop) { look(); __atomic_fetch_add(&sh->looked, 1, __ATOMIC_RELAXED); }
			_exit(0);
		}
	struct timespec t = { 0, 50000000 };
	for (double s = 0; s < sh->secs && !sh->stop; s += 0.05) nanosleep(&t, NULL);
	/* the readers first: one that has ended has no files and no directory to show */
	int st = 0;
	sh->stop = 1;
	for (int i = READERS; i >= 0; i--) {
		if (i == 0) sh->over = 1;
		waitpid(kid[i], &st, 0);
		if (st) FAIL("%s: a task ended with %#x", name, st);
	}
	printf("%s: %ld copies, %ld looks\n", name, sh->switched, sh->looked);
	fflush(stdout);
}

int main(int argc, char **argv)
{
	int again = argc > 2 && !strcmp(argv[1], "exec");
	mkdir("/tmp", 01777);
	mkdir(DIR_, 0700);
	mkdir(DIR_ "/here", 0700);
	int fd = open(DIR_ "/shared", O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0 || ftruncate(fd, 4096)) { printf("FAIL setup: %s\nFAIL\n", strerror(errno)); return 1; }
	sh = mmap(NULL, sizeof *sh, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (sh == MAP_FAILED) { printf("FAIL mmap: %s\nFAIL\n", strerror(errno)); return 1; }
	if (fd != FD && dup2(fd, FD) != FD) { printf("FAIL dup2\nFAIL\n"); return 1; }
	if (fd != FD) close(fd);
	if (again) changer_exec(atol(argv[2]));
	memset(sh, 0, sizeof *sh);
	sh->secs = argc > 1 ? atof(argv[1]) : 1.5;
	if (chdir(DIR_ "/here")) { printf("FAIL chdir: %s\nFAIL\n", strerror(errno)); return 1; }
	signal(SIGUSR1, SIG_IGN);
	part("place", CLONE_FS, look_place);
	part("files", CLONE_FILES, look_files);
	part("signals", 0, look_signals);
	int bad = sh->fails;
	if (chdir("/") || unlink(DIR_ "/shared") || rmdir(DIR_ "/here") || rmdir(DIR_)) perror(DIR_);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad ? 1 : 0;
}
