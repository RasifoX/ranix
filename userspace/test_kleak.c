/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel keeps nothing of what it was asked for and given back: after a
 * warm-up round (caches filled), ROUNDS rounds of fork/exit, exec, pipes,
 * sockets (UDP, TCP over loopback, unix pairs), files made and removed, mmap,
 * threads, eventfd/epoll/timerfd leave /proc/vmstat kmalloc_live where it was
 * (TCP closes with a reset: TIME_WAIT keeps a socket a minute on purpose)
 * (Ranix: kmalloc'd and not freed). A slack of SLACK blocks covers caches that
 * settle late. Prints the counts, then OK or FAIL. */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <netinet/in.h>
#include <unistd.h>

#define ROUNDS 200
#define SLACK  64

static long vm(const char *key)
{
	FILE *f = fopen("/proc/vmstat", "r");
	char k[64];
	long v, r = -1;
	while (f && fscanf(f, "%63s %ld", k, &v) == 2) if (!strcmp(k, key)) r = v;
	if (f) fclose(f);
	return r;
}

static void *thr(void *a) { return a; }
static const char *ops = "fepsutFdaTE";   /* which work a round does (argv[1]) */
#define OP(c) (strchr(ops, (c)) != NULL)

static void round_once(int lst, struct sockaddr_in *la)
{
	pid_t c;
	if (OP('f')) { c = fork(); if (c == 0) _exit(0); waitpid(c, NULL, 0); }
	if (OP('e')) {
		c = fork();
		if (c == 0) { execl("/bin/true", "true", (char *)NULL); _exit(1); }
		waitpid(c, NULL, 0);
	}

	int p[2];
	if (OP('p') && pipe(p) == 0) { write(p[1], "x", 1); char b; read(p[0], &b, 1); close(p[0]); close(p[1]); }
	int sv[2];
	if (OP('s') && socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0) { close(sv[0]); close(sv[1]); }
	if (OP('u')) {
		int u = socket(AF_INET, SOCK_DGRAM, 0);
		struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
		bind(u, (struct sockaddr *)&a, sizeof a);
		close(u);
	}
	int t = OP('t') ? socket(AF_INET, SOCK_STREAM, 0) : -1;
	if (t >= 0 && connect(t, (struct sockaddr *)la, sizeof *la) == 0) {
		int s = accept(lst, NULL, NULL);
		write(t, "hi", 2);
		char b[2];
		/* closed with a reset: no TIME_WAIT, which keeps its socket a minute by design */
		struct linger lg = { 1, 0 };
		setsockopt(t, SOL_SOCKET, SO_LINGER, &lg, sizeof lg);
		if (s >= 0) { read(s, b, 2); setsockopt(s, SOL_SOCKET, SO_LINGER, &lg, sizeof lg); close(s); }
	}
	if (t >= 0) close(t);

	int fd = !OP('F') ? -1 : open("/tmp/kleak.f", O_CREAT | O_RDWR | O_TRUNC, 0644);
	if (fd >= 0) {
		write(fd, "data", 4);
		void *m = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
		if (m != MAP_FAILED) munmap(m, 4096);
		close(fd);
	}
	if (OP('F')) unlink("/tmp/kleak.f");
	if (OP('d')) { mkdir("/tmp/kleak.d", 0755); rmdir("/tmp/kleak.d"); }
	void *an = !OP('a') ? MAP_FAILED : mmap(NULL, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (an != MAP_FAILED) { memset(an, 1, 1 << 20); munmap(an, 1 << 20); }

	pthread_t th;
	if (OP('T') && pthread_create(&th, NULL, thr, NULL) == 0) pthread_join(th, NULL);
	if (OP('E')) {
		int e = eventfd(0, 0), ep = epoll_create1(0), tf = timerfd_create(CLOCK_MONOTONIC, 0);
		struct epoll_event ev = { .events = EPOLLIN, .data.fd = e };
		epoll_ctl(ep, EPOLL_CTL_ADD, e, &ev);
		close(e); close(ep); close(tf);
	}
}

int main(int argc, char **argv)
{
	if (argc > 1) ops = argv[1];
	if (vm("kmalloc_live") < 0) { puts("FAIL no kmalloc_live in /proc/vmstat\nFAIL"); return 1; }
	int lst = socket(AF_INET, SOCK_STREAM, 0);
	struct sockaddr_in la = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int one = 1;
	setsockopt(lst, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
	bind(lst, (struct sockaddr *)&la, sizeof la);
	listen(lst, 8);
	socklen_t l = sizeof la;
	getsockname(lst, (struct sockaddr *)&la, &l);

	for (int i = 0; i < 20; i++) round_once(lst, &la);   /* warm the caches */
	sleep(2);
	long before = vm("kmalloc_live"), bbytes = vm("kmalloc_live_bytes");
	for (int i = 0; i < ROUNDS; i++) round_once(lst, &la);
	long after = 0, abytes = 0;
	for (int w = 0; w < 10; w++) {   /* the grave and deferred frees settle */
		sleep(1);
		after = vm("kmalloc_live"); abytes = vm("kmalloc_live_bytes");
		if (after - before <= SLACK) break;
	}
	close(lst);
	printf("kmalloc_live %ld -> %ld (%+ld), bytes %ld -> %ld (%+ld) over %d rounds\n",
	       before, after, after - before, bbytes, abytes, abytes - bbytes, ROUNDS);
	int ok = after - before <= SLACK;
	if (!ok) printf("FAIL %ld blocks kept over %d rounds (%ld per round)\n", after - before, ROUNDS, (after - before) / ROUNDS);
	puts(ok ? "OK" : "FAIL");
	return !ok;
}
