/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What the kernel does to every address space that maps a file reaches each of
 * them, and all of each:
 *   1. a process whose first thread has ended while another runs on: a file it
 *      maps is truncated by someone else, and its next touch is SIGBUS;
 *   2. the segment it has attached is counted (shm_nattch 1);
 *   3. twenty mappings of one file in one process: a truncate reaches all;
 *   4. processes map the file and exit while another truncates it, 2 s: the
 *      machine lives, and no child is left. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MAPS 20
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static sigjmp_buf back;
static void on_bus(int s) { (void)s; siglongjmp(back, 1); }

/* 'B' SIGBUS, else 'v' a value was read */
static char touch(volatile char *p)
{
	if (sigsetjmp(back, 1)) return 'B';
	(void)*p;
	return 'v';
}

static int up[2], down[2], shmid;
static char *map;

static void *second(void *a)
{
	(void)a;
	usleep(50000);   /* the first thread is gone by now */
	char c = 'r';
	if (shmat(shmid, NULL, 0) == (void *)-1) c = 's';
	if (touch(map) != 'v') c = 'm';
	if (write(up[1], &c, 1) != 1 || read(down[0], &c, 1) != 1) _exit(2);
	c = touch(map);
	if (write(up[1], &c, 1) != 1) _exit(2);
	_exit(0);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	struct sigaction sa = { .sa_handler = on_bus };
	sigaction(SIGBUS, &sa, NULL);
	char path[] = "/tmp/vmwalkXXXXXX", c = 0;
	int fd = mkstemp(path), st;
	if (fd < 0 || pipe(up) || pipe(down)) { perror("setup"); return 1; }
	unlink(path);
	if (ftruncate(fd, 8192)) { perror("ftruncate"); return 1; }
	shmid = shmget(IPC_PRIVATE, 4096, IPC_CREAT | 0600);

	/* 1 and 2 */
	pid_t p = fork();
	if (!p) {
		pthread_t t;
		map = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
		if (map == MAP_FAILED || pthread_create(&t, NULL, second, NULL)) _exit(3);
		syscall(SYS_exit, 0);   /* this thread only */
	}
	close(up[1]);
	CHECK(read(up[0], &c, 1) == 1 && c == 'r', "the second thread did not get ready (%c)", c ? c : '-');
	struct shmid_ds ds = { 0 };
	CHECK(shmctl(shmid, IPC_STAT, &ds) == 0 && ds.shm_nattch == 1,
	      "nattch %lu with the first thread gone, want 1", (unsigned long)ds.shm_nattch);
	CHECK(ftruncate(fd, 0) == 0, "ftruncate: %s", strerror(errno));
	c = 'g';
	CHECK(write(down[1], &c, 1) == 1 && read(up[0], &c, 1) == 1 && c == 'B',
	      "a page past the new end was still there with the first thread gone");
	waitpid(p, &st, 0);
	CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0, "the process ended with %x", st);
	shmctl(shmid, IPC_RMID, NULL);

	/* 3 */
	char *m[MAPS];
	int stay = 0;
	CHECK(ftruncate(fd, 4096) == 0, "ftruncate: %s", strerror(errno));
	for (int i = 0; i < MAPS; i++) {
		m[i] = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
		if (m[i] == MAP_FAILED || touch(m[i]) != 'v') { printf("FAIL: mapping %d\n", i); return 1; }
	}
	p = fork();
	if (!p) _exit(ftruncate(fd, 0) ? 1 : 0);
	waitpid(p, &st, 0);
	CHECK(st == 0, "the other process could not truncate");
	for (int i = 0; i < MAPS; i++) stay += touch(m[i]) != 'B';
	CHECK(stay == 0, "%d of %d mappings kept their page after the truncate", stay, MAPS);

	/* 4 */
	signal(SIGBUS, SIG_DFL);
	time_t end = time(NULL) + 3;
	long made = 0, cut = 0;
	pid_t w[3];
	for (int k = 0; k < 3; k++) {
		w[k] = fork();
		if (w[k]) continue;
		while (time(NULL) < end) {
			pid_t q = fork();
			if (!q) {
				volatile char *x = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
				if (x != MAP_FAILED) x[0] = 1;   /* SIGBUS when just cut */
				_exit(0);
			}
			if (q > 0) waitpid(q, NULL, 0);
			made++;
		}
		_exit(made > 0 ? 0 : 1);
	}
	while (time(NULL) < end) { if (ftruncate(fd, 0) || ftruncate(fd, 4096)) break; cut++; }
	for (int k = 0; k < 3; k++) { waitpid(w[k], &st, 0); CHECK(st == 0, "worker %d ended with %x", k, st); }
	CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD, "a child is left");
	CHECK(cut > 0, "no truncate ran");
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
