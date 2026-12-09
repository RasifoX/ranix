/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A write whose source is a mapping of another file on the same filesystem,
 * not yet faulted in: the copy from the caller faults, and the fault reads
 * that filesystem. Here, on DIR's filesystem: a 2-block file is mapped and
 * never touched, then write() and writev() take their data from the mapping
 * into another file while a second thread reads that file over and over (LTP
 * writev03's race). 200 rounds must finish within 60 s with every byte right.
 * Then O_TRUNC opens of a file mapped nowhere must be cheap: each walked every
 * address space with IRQs off (40 us an open on Casper, 5 now), so writev03,
 * which opens with O_TRUNC in its loop, ran each filesystem to its time limit
 * and the run overran kirk's 5 minutes (it was not hung). With 40 processes of
 * 30 mappings each about, 2000 opens within 50 ms.
 * Prints FAIL lines, then OK or FAIL.
 *   test_writemapfault DIR */
#define _GNU_SOURCE
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/uio.h>
#include <time.h>
#include <sys/wait.h>
#include <unistd.h>

#define LEN 8192
static int fails;
static volatile int stop;
static char b[512];

static void *reader(void *arg)
{
	(void)arg;
	unsigned char rb[LEN + 1];
	while (!stop) {
		int fd = open(b, O_RDONLY);
		if (fd < 0) continue;
		while (read(fd, rb, sizeof rb) > 0) {}
		close(fd);
	}
	return NULL;
}

static void on_alarm(int s) { (void)s; static const char m[] = "FAIL writes from an untouched mapping did not finish in 60 s\nFAIL\n"; (void)!write(1, m, sizeof m - 1); _exit(1); }

int main(int argc, char **argv)
{
	if (argc < 2) { puts("usage: test_writemapfault DIR"); return 2; }
	char a[512];
	snprintf(a, sizeof a, "%s/wmf-src.%d", argv[1], (int)getpid());
	snprintf(b, sizeof b, "%s/wmf-dst.%d", argv[1], (int)getpid());
	static unsigned char data[LEN], got[LEN];
	for (int i = 0; i < LEN; i++) data[i] = (unsigned char)(i * 7 + 3);
	int fa = open(a, O_CREAT | O_RDWR | O_TRUNC, 0600);
	if (fa < 0 || write(fa, data, LEN) != LEN) { printf("FAIL setup %s\n", a); return 1; }
	fsync(fa);
	/* drop the source's pages so the fault must read the disk */
	int dc = open("/proc/sys/vm/drop_caches", O_WRONLY);
	if (dc >= 0) { (void)!write(dc, "3", 1); close(dc); }
	signal(SIGALRM, on_alarm);
	alarm(60);
	pthread_t th;
	pthread_create(&th, NULL, reader, NULL);
	for (int round = 0; round < 200; round++) {
		unsigned char *m = mmap(NULL, LEN, PROT_READ, MAP_SHARED, fa, 0);
		if (m == MAP_FAILED) { printf("FAIL mmap\n"); return 1; }
		int fb = open(b, O_CREAT | O_RDWR | O_TRUNC, 0600);
		ssize_t w;
		if (round % 2 == 0) {
			w = write(fb, m, LEN);
		} else {   /* writev03's shape: an empty first iovec, the mapping after it */
			struct iovec iov[4] = { { NULL, 0 }, { m, LEN / 2 }, { NULL, 0 }, { m + LEN / 2, LEN / 2 } };
			w = writev(fb, iov, 4);
		}
		if (w != LEN && fails < 5) { printf("FAIL %s wrote %zd of %d\n", round % 2 ? "writev" : "write", w, LEN); fails++; }
		if ((pread(fb, got, LEN, 0) != LEN || memcmp(got, data, LEN)) && fails < 5) { printf("FAIL %s: wrong bytes in the file\n", round % 2 ? "writev" : "write"); fails++; }
		close(fb);
		munmap(m, LEN);
		if (round % 20 == 0 && (dc = open("/proc/sys/vm/drop_caches", O_WRONLY)) >= 0) { (void)!write(dc, "3", 1); close(dc); }
	}
	stop = 1;
	pthread_join(th, NULL);
	alarm(0);
	/* 40 processes holding 30 mappings each, as a desktop's: the walk an
	 * unmapped file's truncate made grew with them */
	pid_t kids[40]; int nk = 0;
	int go[2];
	if (pipe(go) == 0) {
		for (; nk < 40; nk++) {
			pid_t k = fork();
			if (k == 0) {
				close(go[1]);   /* its EOF is the signal to go */
				for (int j = 0; j < 30; j++) mmap(NULL, 4096 * (j + 1), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
				char c; (void)!read(go[0], &c, 1);
				_exit(0);
			}
			if (k < 0) break;
			kids[nk] = k;
		}
	}
	usleep(200000);
	struct timespec t0, t1;
	clock_gettime(CLOCK_MONOTONIC, &t0);
	for (int i = 0; i < 2000; i++) { int fd = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0600); if (fd >= 0) close(fd); }
	clock_gettime(CLOCK_MONOTONIC, &t1);
	close(go[1]);
	close(go[0]);
	for (int i = 0; i < nk; i++) waitpid(kids[i], NULL, 0);
	long ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000;
	printf("info: 2000 O_TRUNC opens, %d processes about: %ld ms\n", nk, ms);
	if (ms > 50) { printf("FAIL 2000 O_TRUNC opens of an unmapped file, %d processes about, took %ld ms\n", nk, ms); fails++; }
	unlink(a); unlink(b);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
