// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A disk driver that can run outside the kernel and in it (drivers/block/disk.c,
 * docs/DOMAINS.md), under load. Threads write files, fsync them, give them their
 * names, read others back from the disk and compare every byte; meanwhile the
 * driver is moved out and in, and on a test kernel (ranix.test_hooks) ended in
 * every way it can end: by a stray write, at an instruction an interrupt picks,
 * by an answer that is none, by saying it was never asked, by silence, and with starts that fail. No call may
 * fail, every thread must go on, and at the end every file must hold what was
 * last promised. Prints how long the threads stood still.
 *   test_diskmove [DIR]          on the disk DIR (/tmp) is on
 *   test_diskmove check DIR      the files a run left there, after another mount
 * and two on a disk nobody uses, which tests/diskslowboot.sh makes for them:
 *   test_diskmove slow DEV       one that takes 20 s for every request is read all the same
 *   test_diskmove dead DEV       one whose driver starts no more fails once after a wait, then at once, until it is back
 * "OK" where the kernel has no domains or the disk's driver cannot move. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>

#define PR_RANIX_DOMAIN_TEST 0x52580021
enum { NAMED = 1002, N_BREAK = 0, N_INTERRUPT, N_LIE, N_FAIL_STARTS };   /* include/uapi/domain.h, DOMT_* */

#define THREADS  4
#define FILES    24               /* names a thread writes again and again */
#define WORDS    (64 * 1024)      /* the longest file: half a megabyte */
#define PATIENCE 60000            /* ms for every thread to finish two files more */

static char dir[256] = "/tmp", dev[32];
static int fails;
static volatile int over;
static struct job {
	pthread_t t;
	int id;
	volatile unsigned long files;
	volatile double still, last;
	uint64_t gen[FILES];          /* what each name holds, by the last fsync that returned; 0: nothing yet */
} job[THREADS];
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fails++; } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static void ms_sleep(int ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&t, NULL); }

/* What file `name` of thread `id` holds in generation gen: its words, and how many */
static uint64_t word(int id, int name, uint64_t gen, size_t i)
{
	uint64_t x = gen * 0x9e3779b97f4a7c15ULL ^ (uint64_t)id << 56 ^ (uint64_t)name << 40 ^ i;
	x ^= x >> 30; x *= 0xbf58476d1ce4e5b9ULL; x ^= x >> 27; x *= 0x94d049bb133111ebULL;
	return x ^ x >> 31;
}
static size_t words(int id, int name, uint64_t gen) { return 1 + word(id, name, gen, ~0u) % (gen % 4 ? 2048 : WORDS); }

static void path(char *p, size_t n, int id, int name, const char *end) { snprintf(p, n, "%s/dm.%d.%d%s", dir, id, name, end); }

/* The file against what it was last promised to hold, from the disk where the kernel lets go of its pages */
static int same(int id, int name, uint64_t gen)
{
	static __thread uint64_t b[WORDS + 1];
	char p[300];
	path(p, sizeof p, id, name, "");
	int f = open(p, O_RDONLY);
	if (f < 0) { BAD("%s: %s", p, strerror(errno)); return 0; }
	posix_fadvise(f, 0, 0, POSIX_FADV_DONTNEED);
	size_t want = words(id, name, gen), got = 0;
	ssize_t r;
	while (got < sizeof b && (r = read(f, (char *)b + got, sizeof b - got)) > 0) got += (size_t)r;
	int e = r < 0 ? errno : 0;
	close(f);
	if (e) { BAD("read of %s: %s", p, strerror(e)); return 0; }
	if (got != want * 8) { BAD("%s: %zu bytes, not %zu", p, got, want * 8); return 0; }
	for (size_t i = 0; i < want; i++)
		if (b[i] != word(id, name, gen, i)) { BAD("%s: word %zu of %zu is not what was written", p, i, want); return 0; }
	return 1;
}

/* Written beside, fsynced, and only then under its name: 0, or what failed */
static const char *put(int id, int name, uint64_t gen)
{
	static __thread uint64_t b[WORDS];
	char p[300], to[300];
	size_t n = words(id, name, gen) * 8;
	path(p, sizeof p, id, name, ".new");
	path(to, sizeof to, id, name, "");
	for (size_t i = 0; i < n / 8; i++) b[i] = word(id, name, gen, i);
	int f = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (f < 0) return "open";
	for (size_t o = 0; o < n; ) {
		ssize_t r = write(f, (char *)b + o, n - o);
		if (r <= 0) return "write";
		o += (size_t)r;
	}
	if (fsync(f)) return "fsync";
	if (close(f)) return "close";
	if (rename(p, to)) return "rename";
	int d = open(dir, O_RDONLY | O_DIRECTORY);
	if (d < 0 || fsync(d)) return "fsync of the directory";
	close(d);
	return NULL;
}

static void *work(void *arg)
{
	struct job *j = arg;
	uint64_t gen = 0;
	for (j->last = now(); !over; ) {
		int name = (int)(++gen % FILES), other = (int)(word(j->id, 0, gen, 7) % FILES);
		const char *bad = put(j->id, name, gen);
		if (bad) { BAD("%s, thread %d, file %lu: %s", bad, j->id, (unsigned long)gen, strerror(errno)); return NULL; }
		j->gen[name] = gen;
		if (j->gen[other] && !same(j->id, other, j->gen[other])) return NULL;
		double t = now();
		if (t - j->last > j->still) j->still = t - j->last;
		j->last = t;
		j->files++;
	}
	return NULL;
}

/* A line of /proc/domains about the disk's driver, or all of it for a person to read */
static char *report(void)
{
	static char b[8192];
	int f = open("/proc/domains", O_RDONLY);
	ssize_t n = f < 0 ? 0 : read(f, b, sizeof b - 1);
	if (f >= 0) close(f);
	b[n > 0 ? n : 0] = 0;
	return b;
}

/* The number after `what=` in the line about dev */
static long count(const char *what)
{
	char want[48];
	snprintf(want, sizeof want, "%s runs=", dev);
	char *at = strstr(report(), want);
	at = at ? strstr(at, what) : NULL;
	return at ? atol(at + strlen(what)) : -1;
}

static int is(const char *what)
{
	char want[48];
	snprintf(want, sizeof want, "%s runs=", dev);
	char *at = strstr(report(), want), *end = at ? strchr(at, '\n') : NULL;
	if (end) *end = 0;
	return at && strstr(at, what) != NULL;
}

/* Every thread goes on; prints the longest one of them took for one file since
 * the last time this was asked. */
static void goes_on(const char *what)
{
	unsigned long from[THREADS];
	double t0 = now(), worst = 0;
	for (int i = 0; i < THREADS; i++) from[i] = job[i].files;
	for (int i = 0; i < THREADS; i++) {
		while (job[i].files - from[i] < 2 && now() - t0 < PATIENCE && !fails) ms_sleep(1);
		if (job[i].files - from[i] < 2) { BAD("%s: thread %d stands still", what, i); printf("%s", report()); exit(1); }
	}
	for (int i = 0; i < THREADS; i++) { if (job[i].still > worst) worst = job[i].still; job[i].still = 0; }
	printf("%-46s longest file %7.1f ms\n", what, worst);
}

/* Is there a line about dev in the kernel's log that says this? */
static int logged(const char *what)
{
	static char b[1 << 18];
	int n = klogctl(3, b, sizeof b - 1), found = 0;
	b[n > 0 ? n : 0] = 0;
	for (char *l = strtok(b, "\n"); l; l = strtok(NULL, "\n")) found |= strstr(l, dev) && strstr(l, what);
	return found;
}

static int command(const char *what)
{
	char b[48];
	int n = snprintf(b, sizeof b, "%s %s\n", dev, what), f = open("/proc/domains", O_WRONLY);
	if (f < 0) return -errno;
	int r = write(f, b, (size_t)n) == n ? 0 : -errno;
	close(f);
	return r;
}

static int hook_now(uint32_t what, uint32_t n)
{
	struct { char name[24]; uint32_t what, n; } t = { "", what, n };
	memcpy(t.name, dev, sizeof t.name - 1);
	return prctl(PR_RANIX_DOMAIN_TEST, NAMED, &t, 0, 0) == 0 ? 0 : -errno;
}

/* Once it runs again: what the last hook broke may still be on its way back */
static int hook(uint32_t what, uint32_t n)
{
	for (double t0 = now(); !is(" state=running") && now() - t0 < PATIENCE; ) ms_sleep(1);
	return hook_now(what, n);
}

/* Every way it can end where it runs now */
static void endings(const char *where)
{
	char s[80];
	int r;
	for (int i = 0; i < 20; i++) {
		if ((r = hook(N_BREAK, 0)) != -EFAULT) BAD("ending it %s: %s", where, strerror(-r));
		ms_sleep(i % 10);
	}
	snprintf(s, sizeof s, "ended twenty times %s", where);
	goes_on(s);
	int hit = 0;
	for (int i = 0; i < 20 && (r = hook(N_INTERRUPT, 0)) != -EINVAL; i++) {
		if (r && r != -EAGAIN) BAD("interrupting it %s: %s", where, strerror(-r));
		hit += !r;                         /* else no interrupt found anybody inside for a second */
	}
	if (r != -EINVAL) { snprintf(s, sizeof s, "ended at %d instructions %s", hit, where); goes_on(s); }
	int lies = 0;
	while (lies < 100 && (r = hook(N_LIE, (uint32_t)lies)) != -EINVAL) {
		if (r) BAD("lie %d %s: %s", lies, where, strerror(-r));
		snprintf(s, sizeof s, "lie %d %s", lies++, where);
		goes_on(s);
	}
	if (lies < 3) BAD("it knows %d lies", lies);
	hook(N_FAIL_STARTS, 7);
	hook(N_BREAK, 0);
	snprintf(s, sizeof s, "seven starts that fail %s", where);
	goes_on(s);
}

/* A block of the disk itself, past every cache: 0 or what failed; the ms it took in *ms */
static int block(int writes, double *ms)
{
	static char b[4096] __attribute__((aligned(4096)));
	char p[48];
	snprintf(p, sizeof p, "/dev/%s", dev);
	int f = open(p, O_RDWR | O_DIRECT);
	if (f < 0) return errno;
	double t0 = now();
	ssize_t n = writes ? pwrite(f, b, sizeof b, 8192) : pread(f, b, sizeof b, 8192);
	int e = n == (ssize_t)sizeof b ? 0 : errno ? errno : EIO;
	*ms = now() - t0;
	close(f);
	return e;
}

static void expect(const char *what, int writes, int want, double least, double most)
{
	double ms;
	int e = block(writes, &ms);
	printf("%-46s %s after %.1f ms\n", what, e ? strerror(e) : "done", ms);
	if (e != want || ms < least || ms > most) BAD("%s: wanted %s after %.0f to %.0f ms", what, want ? strerror(want) : "no error", least, most);
}

static int slow(void)
{
	static const char *const at[] = { "out", "in" };
	expect("before it moved", 0, 0, 19000, 30000);
	for (int i = 0; i < 2; i++) {
		int r = command(at[i]);
		if (r) BAD("%s %s: %s", dev, at[i], strerror(-r));
		expect(at[i], 0, 0, 19000, 110000);
		expect("... once it is known", 0, 0, 19000, 30000);
		expect("... written", 1, 0, 19000, 30000);
		if (!i && (r = hook(N_LIE, 1))) BAD("lie 1: %s", strerror(-r));
		if (!i) expect("... from a driver that went silent", 0, 0, 60000, 110000);
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}

static int dead(void)
{
	int r = command("out");
	if (r) BAD("%s out: %s", dev, strerror(-r));
	expect("alive", 0, 0, 0, 1000);
	hook_now(N_FAIL_STARTS, 1u << 30);
	hook_now(N_BREAK, 0);
	expect("no driver starts", 0, EIO, 110000, 140000);
	expect("... the next", 0, EIO, 0, 100);
	expect("... and a write", 1, EIO, 0, 100);
	hook_now(N_FAIL_STARTS, 0);
	double ms, t0 = now();
	while (block(0, &ms) && now() - t0 < 150000) ms_sleep(20);
	printf("it answers again after %.0f ms\n", now() - t0);
	expect("back", 1, 0, 0, 1000);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}

/* The whole disk that dir is on, into dev. 0: on none. */
static int find_disk(void)
{
	struct stat st;
	char l[64], b[512];
	if (stat(dir, &st)) return 0;
	snprintf(l, sizeof l, "/sys/dev/block/%u:%u", major(st.st_dev), minor(st.st_dev));
	ssize_t n = readlink(l, b, sizeof b - 1);
	if (n <= 0) return 0;
	b[n] = 0;
	char part[300];
	snprintf(part, sizeof part, "%s/partition", l);
	char *s = strrchr(b, '/');
	if (s && access(part, F_OK) == 0) { *s = 0; s = strrchr(b, '/'); }
	if (!s) return 0;
	snprintf(dev, sizeof dev, "%.31s", s + 1);
	return 1;
}

/* What each name holds goes into one more file, for a check after another mount */
static void promised(int writes)
{
	char p[300];
	snprintf(p, sizeof p, "%s/dm.promised", dir);
	int f = open(p, writes ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0600);
	for (int i = 0; i < THREADS && f >= 0; i++) {
		ssize_t n = writes ? write(f, job[i].gen, sizeof job[i].gen) : read(f, job[i].gen, sizeof job[i].gen);
		if (n != (ssize_t)sizeof job[i].gen) { BAD("%s: %s", p, strerror(errno)); break; }
	}
	if (f < 0 || (writes && fsync(f)) || close(f)) BAD("%s: %s", p, strerror(errno));
}

static int check(void)
{
	int n = 0;
	for (int i = 0; i < THREADS; i++)
		for (int k = 0; k < FILES; k++)
			if (job[i].gen[k]) n += same(i, k, job[i].gen[k]);
	printf("%d files hold what was promised\n", n);
	if (!n) BAD("no file");
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[argc - 1]);
	if (argc > 2) {
		snprintf(dev, sizeof dev, "%.31s", argv[2]);
		if (!strcmp(argv[1], "slow")) return slow();
		if (!strcmp(argv[1], "dead")) return dead();
		promised(0);
		return check();
	}
	if (!find_disk()) { printf("skip: %s is on no disk\n", dir); puts("OK"); return 0; }
	int r = command("in");
	if (r) { printf("skip: %s cannot move here (%s)\n", dev, strerror(-r)); puts("OK"); return 0; }
	for (int i = 0; i < THREADS; i++) { job[i].id = i; pthread_create(&job[i].t, NULL, work, &job[i]); }
	goes_on("before");
	if ((r = command("out"))) { printf("FAIL %s out: %s\n", dev, strerror(-r)); return 1; }
	goes_on("moved out");
	int hooks = hook(N_FAIL_STARTS, 0) == 0;
	if (hooks) endings("outside");
	if (hooks) {
		/* it stays outside, and for that takes no memory: there may be none while this disk stands */
		long spaces = count(" spaces=");
		hook(N_FAIL_STARTS, 100);
		r = command("in");
		hook_now(N_FAIL_STARTS, 0);
		if (r == 0 || !is(" runs=outside")) BAD("a move in whose starts all fail goes through");
		if (count(" spaces=") != spaces) BAD("the way back outside made %ld address spaces", count(" spaces=") - spaces);
		goes_on("a move in that fails");
		if (!logged("driver does not run in the kernel")) BAD("no line in the log about it");
	}
	if ((r = command("in"))) BAD("%s in: %s", dev, strerror(-r));
	goes_on("moved in");
	if (hooks) {
		endings("inside");
		/* a move that cannot be: it stays where it was. More starts fail than the
		 * move and the thread that restarts the dead try between them. */
		hook(N_FAIL_STARTS, 100);
		r = command("out");
		hook_now(N_FAIL_STARTS, 0);
		if (r == 0 || !is(" runs=inside")) BAD("a move whose starts all fail goes through");
		goes_on("a move that fails");
		if (!logged("driver does not run outside the kernel")) BAD("no line in the log about it");
	}
	for (int i = 0; i < 20; i++) {
		const char *to = i & 1 ? "in" : "out";
		if ((r = command(to))) BAD("%s %s: %s", dev, to, strerror(-r));
		if (!is(i & 1 ? " runs=inside" : " runs=outside")) BAD("told to go %s it did not", to);
	}
	goes_on("moved twenty times in a row");
	for (int i = 0; i < 20 && hooks; i++) {
		if ((r = command(i & 1 ? "in" : "out"))) BAD("%s, move %d: %s", dev, i, strerror(-r));
		hook(N_BREAK, 0);
		ms_sleep(10);
	}
	if (hooks) goes_on("moved and ended twenty times");
	over = 1;
	unsigned long files = 0;
	for (int i = 0; i < THREADS; i++) { pthread_join(job[i].t, NULL); files += job[i].files; }
	is("");
	printf("%lu files written\n%s", files, report());
	promised(1);
	return check();
}
