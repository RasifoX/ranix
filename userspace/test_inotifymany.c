/* SPDX-License-Identifier: EUPL-1.2 */
/* inotify with a watch on each of very many directories, as a desktop's file indexer has:
 * an event costs what it costs with few; each finds its watch, by the new names too after a
 * directory above was renamed; and watches come and go while events and closes run. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define N 6000

static int bad, wd[N];
#define T(x, ...) do { if (!(x)) { printf("FAIL: line %d errno %d: ", __LINE__, errno); printf(__VA_ARGS__); puts(""); bad = 1; } } while (0)
static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec + (double)t.tv_nsec / 1e9; }
static double cost(const char *path)       /* of one small write to path, the best of five rounds, in ns */
{
	double best = 1e9;
	int f = open(path, O_WRONLY | O_CREAT, 0600);
	for (int k = 0; k < 5; k++) {
		double t = now();
		for (int i = 0; i < 400; i++) if (pwrite(f, "x", 1, 0) != 1) return -1;
		t = (now() - t) / 400 * 1e9;
		if (t < best) best = t;
	}
	close(f);
	return best;
}
static int next(int in, struct inotify_event *e)      /* one event; a read may bring several */
{
	static char b[4096];
	static int n, at;
	if (at >= n) { at = 0; n = (int)read(in, b, sizeof b); if (n < 16) { n = 0; return 0; } }
	memcpy(e, b + at, 16);
	at += 16 + (int)e->len;
	return 1;
}

static volatile int stop;
static char *where;
static void *churn(void *arg)              /* instances that live briefly, on the directories the others use */
{
	unsigned r = (unsigned)(size_t)arg * 7919u + 1;
	char p[300];
	while (!stop) {
		int in = inotify_init1(IN_NONBLOCK), w[16];
		if (in < 0) { bad = 1; break; }
		for (int i = 0; i < 16; i++) { snprintf(p, sizeof p, "%s/%u", where, (r = r * 1103515245u + 12345u) % 64); w[i] = inotify_add_watch(in, p, IN_ALL_EVENTS); if (w[i] < 0 && errno != ENOENT) bad = 1; }
		for (int i = 0; i < 16; i += 3) if (w[i] > 0) inotify_rm_watch(in, w[i]);
		close(in);
	}
	return NULL;
}
static void *events(void *arg)
{
	char p[300];
	for (int i = (int)(size_t)arg; !stop; i++) { snprintf(p, sizeof p, "%s/%d/e%zu", where, i % 64, (size_t)arg); int f = open(p, O_CREAT | O_WRONLY, 0600); if (f >= 0) { if (write(f, "x", 1) != 1) bad = 1; close(f); } unlink(p); }
	return NULL;
}
static void *dirs(void *arg)               /* one that is removed and made, its watches ending with it */
{
	char p[300];
	(void)arg;
	snprintf(p, sizeof p, "%s/63", where);
	while (!stop) { rmdir(p); mkdir(p, 0700); }
	return NULL;
}

int main(void)
{
	char top[] = "/tmp/inmany.XXXXXX", p[300], q[300];
	struct inotify_event e;
	if (!mkdtemp(top)) return 1;
	snprintf(p, sizeof p, "%s/d", top); mkdir(p, 0700);
	for (int i = 0; i < N; i++) { snprintf(p, sizeof p, "%s/d/%d", top, i); if (mkdir(p, 0700)) { T(0, "mkdir %s", p); return 1; } }
	int in = inotify_init1(IN_NONBLOCK);
	snprintf(p, sizeof p, "%s/d/0", top); wd[0] = inotify_add_watch(in, p, IN_MODIFY);
	snprintf(p, sizeof p, "%s/d/0/f", top);
	double few = cost(p);
	double t = now();
	for (int i = 1; i < N; i++) { snprintf(q, sizeof q, "%s/d/%d", top, i); wd[i] = inotify_add_watch(in, q, IN_MODIFY | IN_CREATE | IN_DELETE_SELF); if (wd[i] < 0) { T(0, "watch %d", i); return 1; } }
	double add = (now() - t) / N * 1e9, many = cost(p);
	printf("a write: %.0f ns with 1 watch, %.0f with %d; adding one %.0f ns\n", few, many, N, add);
	T(many < few * 3 + 2000, "an event costs more the more watches there are");
	while (next(in, &e)) { }
	/* the right watch, and after the directory above has another name */
	for (int round = 0; round < 2; round++) {
		const char *d = round ? "moved" : "d";
		for (int i = 1; i < N; i += 487) {
			snprintf(p, sizeof p, "%s/%s/%d/new%d", top, d, i, round); close(open(p, O_CREAT | O_WRONLY, 0600));
			T(next(in, &e) && e.wd == wd[i] && (e.mask & IN_CREATE), "%s: event of watch %d, wanted %d", p, e.wd, wd[i]);
			T(!next(in, &e), "%s: a second event", p);
			unlink(p);
		}
		snprintf(p, sizeof p, "%s/d", top); snprintf(q, sizeof q, "%s/moved", top);
		if (!round) T(!rename(p, q), "rename");
		while (next(in, &e)) { }
	}
	snprintf(q, sizeof q, "%s/moved/5", top);
	T(inotify_add_watch(in, q, IN_MODIFY) == wd[5], "the same directory by its new name is another watch");
	snprintf(q, sizeof q, "%s/moved/6", top);
	T(!rmdir(q) && next(in, &e) && e.wd == wd[6] && e.mask == IN_DELETE_SELF, "removed: event %x of watch %d", e.mask, e.wd);
	T(next(in, &e) && e.wd == wd[6] && e.mask == IN_IGNORED, "and then the watch's end: %x of %d", e.mask, e.wd);
	T(!inotify_rm_watch(in, wd[7]) && inotify_rm_watch(in, wd[7]) == -1 && errno == EINVAL, "taken away once");
	close(in);
	/* by a link, by a descriptor, and the link itself */
	char lnk[300];
	struct stat st;
	snprintf(q, sizeof q, "%s/moved/9", top); snprintf(lnk, sizeof lnk, "%s/link", top);
	T(!symlink(q, lnk), "symlink");
	int dfd = open(q, O_RDONLY | O_DIRECTORY);
	snprintf(p, sizeof p, "/proc/self/fd/%d", dfd);
	const char *way[] = { lnk, p, q };
	for (int i = 0; i < 3; i++) {
		in = inotify_init1(IN_NONBLOCK);
		T(inotify_add_watch(in, way[i], IN_DELETE | IN_OPEN | (i ? IN_ONLYDIR : 0)) > 0, "a watch by %s", way[i]);
		T(inotify_add_watch(in, way[(i + 1) % 3], IN_DELETE) == 1, "%s is the same directory", way[(i + 1) % 3]);
		T(!next(in, &e), "adding a watch is no event: %x", e.mask);
		char f[320]; snprintf(f, sizeof f, "%s/x", q); close(open(f, O_CREAT | O_WRONLY, 0600)); unlink(f);
		T(next(in, &e) && (e.mask & IN_DELETE), "%s: no event of the directory it leads to", way[i]);
		while (next(in, &e)) { }
		close(in);
	}
	in = inotify_init1(IN_NONBLOCK);
	T(inotify_add_watch(in, lnk, IN_DELETE_SELF | IN_DONT_FOLLOW) > 0, "the link itself");
	T(inotify_add_watch(in, lnk, IN_CREATE | IN_DONT_FOLLOW | IN_ONLYDIR) == -1 && errno == ENOTDIR, "a link is no directory");
	T(!lstat(lnk, &st) && !unlink(lnk) && next(in, &e) && (e.mask & IN_DELETE_SELF), "the link's own end");
	close(in); close(dfd);
	/* all at once */
	snprintf(q, sizeof q, "%s/moved", top); where = q;
	pthread_t h[7];
	for (size_t i = 0; i < 3; i++) pthread_create(&h[i], NULL, churn, (void *)i);
	for (size_t i = 3; i < 6; i++) pthread_create(&h[i], NULL, events, (void *)i);
	pthread_create(&h[6], NULL, dirs, NULL);
	sleep(4); stop = 1;
	for (int i = 0; i < 7; i++) pthread_join(h[i], NULL);
	T(!bad, "while watches came and went");
	snprintf(p, sizeof p, "rm -rf %s", top); if (system(p)) { }
	puts(bad ? "NOT OK" : "OK");
	return bad;
}
