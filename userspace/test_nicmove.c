// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A network driver that can run outside the kernel and in it (drivers/net/nic.c,
 * docs/DOMAINS.md), under load. TCP connections opened before anything happens
 * carry numbered words to an echo service and back without a pause; meanwhile
 * the driver is moved out and in, and on a test kernel (ranix.test_hooks) ended
 * in every way it can end: by a stray write, at an instruction an interrupt
 * picks, by numbers on its ring that cannot be, by not sending any more, and
 * with starts that fail. After each of these every connection must go on, and at
 * the end every word must have come back in order. Prints how long the
 * connections stood still.
 *   test_nicmove [DEV [ADDR PORT]]: an echo service reached through DEV, by
 *   default the test machine's (eth0, 10.0.2.100 port 7)
 * "OK" where the kernel has no domains or DEV's driver cannot move. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/klog.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PR_RANIX_DOMAIN_TEST 0x52580021
enum { NAMED = 1002, N_BREAK = 0, N_INTERRUPT, N_LIE, N_FAIL_STARTS };   /* include/uapi/domain.h, DOMT_* */

#define CONNS   4
#define WORDS   4096
#define STEP    (64 * 1024)       /* bytes a connection must carry to count as going on */
#define PATIENCE 10000            /* ms for it: a lost segment may wait for a few doublings of its timer */

static const char *dev = "eth0", *addr = "10.0.2.100";
static int port = 7, fails;
static volatile int over;
static struct conn { int s; volatile uint64_t n; volatile double still, last; pthread_t w, r; } c[CONNS];
#define BAD(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fails++; } while (0)

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (double)t.tv_sec * 1e3 + (double)t.tv_nsec / 1e6; }
static void ms_sleep(int ms) { struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000 }; nanosleep(&t, NULL); }

static void *writer(void *p)
{
	struct conn *k = p;
	static __thread uint32_t w[WORDS];
	uint32_t seq = 0;
	while (!over) {
		for (int i = 0; i < WORDS; i++) w[i] = seq++;
		for (size_t o = 0; o < sizeof w; ) {
			ssize_t r = write(k->s, (char *)w + o, sizeof w - o);
			if (r <= 0) { BAD("send: %s", strerror(errno)); return NULL; }
			o += (size_t)r;
		}
	}
	shutdown(k->s, SHUT_WR);
	return (void *)(uintptr_t)seq;
}

static void *reader(void *p)
{
	struct conn *k = p;
	static __thread uint32_t w[WORDS];
	uint32_t seq = 0;
	size_t fill = 0;
	ssize_t r;
	k->last = now();
	while ((r = read(k->s, (char *)w + fill, sizeof w - fill)) > 0) {
		double t = now();
		if (t - k->last > k->still) k->still = t - k->last;
		k->last = t;
		fill += (size_t)r;
		k->n += (uint64_t)r;
		size_t m = fill / 4;
		for (size_t i = 0; i < m; i++)
			if (w[i] != seq++) { BAD("word %u came back as %u", seq - 1, w[i]); exit(1); }
		memmove(w, w + m, fill -= m * 4);
	}
	if (r < 0) BAD("receive: %s", strerror(errno));
	return (void *)(uintptr_t)seq;
}

/* what the kernel says of it: "outside", "inside", or "" */
static const char *runs(void)
{
	static char b[4096];
	int f = open("/proc/domains", O_RDONLY);
	ssize_t n = f < 0 ? 0 : read(f, b, sizeof b - 1);
	if (f >= 0) close(f);
	b[n > 0 ? n : 0] = 0;
	char want[40];
	snprintf(want, sizeof want, "%s runs=", dev);
	char *at = strstr(b, want);
	return !at ? "" : strncmp(at + strlen(want), "out", 3) ? "inside" : "outside";
}

static void state(void)
{
	char b[8192];
	int f = open("/proc/domains", O_RDONLY);
	ssize_t n = f < 0 ? 0 : read(f, b, sizeof b - 1);
	if (f >= 0) close(f);
	b[n > 0 ? n : 0] = 0;
	for (int i = 0; i < CONNS; i++) printf("connection %d: %llu bytes, still for %.0f ms\n", i, (unsigned long long)c[i].n, now() - c[i].last);
	printf("%s", b);
}

/* Every connection goes on; prints the longest any of them stood still since the
 * last time this was asked. */
static void goes_on(const char *what)
{
	uint64_t from[CONNS];
	double t0 = now(), worst = 0;
	for (int i = 0; i < CONNS; i++) from[i] = c[i].n;
	for (int i = 0; i < CONNS; i++) {
		while (c[i].n - from[i] < STEP && now() - t0 < PATIENCE) ms_sleep(1);
		if (c[i].n - from[i] < STEP) { BAD("%s: connection %d carried %llu bytes in %d ms", what, i, (unsigned long long)(c[i].n - from[i]), PATIENCE); state(); exit(1); }
	}
	for (int i = 0; i < CONNS; i++) { if (c[i].still > worst) worst = c[i].still; c[i].still = 0; }
	printf("%-46s stood still %6.1f ms\n", what, worst);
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
	char b[32];
	int n = snprintf(b, sizeof b, "%s %s\n", dev, what), f = open("/proc/domains", O_WRONLY);
	if (f < 0) return -errno;
	int r = write(f, b, (size_t)n) == n ? 0 : -errno;
	close(f);
	return r;
}

/* Waits until it has an instance that runs. What the last hook broke may still
 * be on its way back, and the starts that one made fail are not to be counted
 * against the next. */
static void settled(void)
{
	static char b[4096];
	char want[40];
	snprintf(want, sizeof want, "%s runs=", dev);
	for (double t0 = now(); now() - t0 < PATIENCE; ms_sleep(1)) {
		int f = open("/proc/domains", O_RDONLY);
		ssize_t n = f < 0 ? 0 : read(f, b, sizeof b - 1);
		if (f >= 0) close(f);
		b[n > 0 ? n : 0] = 0;
		char *at = strstr(b, want), *end = at ? strchr(at, '\n') : NULL;
		if (end) *end = 0;
		if (!at || strstr(at, " state=running")) return;
	}
}

static int hook_now(uint32_t what, uint32_t n)
{
	struct { char name[24]; uint32_t what, n; } t = { "", what, n };
	strncpy(t.name, dev, sizeof t.name - 1);
	return syscall(SYS_prctl, PR_RANIX_DOMAIN_TEST, NAMED, &t, 0, 0) == 0 ? 0 : -errno;
}

static int hook(uint32_t what, uint32_t n)
{
	settled();
	return hook_now(what, n);
}

/* Every way it can end where it runs now */
static void endings(const char *where)
{
	char s[80];
	int r = hook(N_BREAK, 0);
	if (r != -EFAULT) BAD("ending it %s: %s", where, strerror(-r));
	snprintf(s, sizeof s, "ended %s", where);
	goes_on(s);
	for (int i = 0; i < 5; i++) if ((r = hook(N_BREAK, 0)) != -EFAULT) BAD("ending it again %s: %s", where, strerror(-r));
	snprintf(s, sizeof s, "ended five times in a row %s", where);
	goes_on(s);
	for (int i = 0; i < 20 && (r = hook(N_INTERRUPT, 0)) != -EINVAL; i++) {
		for (double t0 = now(); r == -EAGAIN && now() - t0 < PATIENCE; ) r = hook(N_INTERRUPT, 0);   /* for a second nobody was inside */
		if (r) BAD("interrupting it %s: %s", where, strerror(-r));
		ms_sleep(20);
	}
	if (r != -EINVAL) { snprintf(s, sizeof s, "ended at twenty instructions %s", where); goes_on(s); }
	int lies = 0;
	while (lies < 100 && (r = hook(N_LIE, (uint32_t)lies)) != -EINVAL) {
		if (r) BAD("lie %d %s: %s", lies, where, strerror(-r));
		snprintf(s, sizeof s, "lie %d %s", lies++, where);
		goes_on(s);
	}
	if (lies < 2) BAD("it knows %d lies", lies);
	hook(N_FAIL_STARTS, 7);
	hook(N_BREAK, 0);
	snprintf(s, sizeof s, "seven starts that fail %s", where);
	goes_on(s);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (argc > 1) dev = argv[1];
	if (argc > 3) { addr = argv[2]; port = atoi(argv[3]); }
	struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
	inet_pton(AF_INET, addr, &a.sin_addr);
	for (int i = 0; i < CONNS; i++) {
		c[i].s = socket(AF_INET, SOCK_STREAM, 0);
		if (connect(c[i].s, (struct sockaddr *)&a, sizeof a)) { printf("FAIL connect to %s:%d: %s\n", addr, port, strerror(errno)); return 1; }
		pthread_create(&c[i].r, NULL, reader, &c[i]);
		pthread_create(&c[i].w, NULL, writer, &c[i]);
	}
	goes_on("before");
	int r = command("out");
	if (r == -ENOENT || r == -ENOSYS || r == -EOPNOTSUPP) { printf("skip: %s cannot move here (%s)\n", dev, strerror(-r)); puts("OK"); return 0; }
	if (r) { printf("FAIL %s out: %s\n", dev, strerror(-r)); return 1; }
	goes_on("moved out");
	int hooks = hook(N_FAIL_STARTS, 0) == 0;
	if (hooks) endings("outside");
	settled();   /* the starts that were to fail have failed, and are not the move's */
	if ((r = command("in"))) BAD("%s in: %s", dev, strerror(-r));
	goes_on("moved in");
	if (hooks) {
		endings("inside");
		/* a move that cannot be: it stays where it was. More starts fail than the
		 * move and the thread that restarts the dead try between them. */
		hook(N_FAIL_STARTS, 100);
		r = command("out");
		hook_now(N_FAIL_STARTS, 0);
		if (r == 0 || strcmp(runs(), "inside")) BAD("a move whose starts all fail: it runs %s", runs());
		goes_on("a move that fails");
		if (!logged("driver does not run outside the kernel")) BAD("no line in the log about it");
	}
	for (int i = 0; i < 20; i++) {
		const char *to = i & 1 ? "in" : "out";
		if ((r = command(to))) BAD("%s %s: %s", dev, to, strerror(-r));
		if (strcmp(runs(), i & 1 ? "inside" : "outside")) BAD("told to go %s it runs %s", to, runs());
	}
	goes_on("moved twenty times in a row");
	over = 1;
	for (int i = 0; i < CONNS; i++) {
		void *sent, *got;
		pthread_join(c[i].w, &sent);
		pthread_join(c[i].r, &got);
		if (sent != got) BAD("connection %d: %lu words went out, %lu came back", i, (unsigned long)(uintptr_t)sent, (unsigned long)(uintptr_t)got);
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
