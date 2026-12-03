// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* semtimedop, as Linux: a wait past its timeout gives up with EAGAIN (about
 * when asked, not at once and not never), a bad timeout is EINVAL, and a post
 * from another thread ends the wait early. Ranix had no semtimedop call at all
 * (ENOSYS; glibc makes semop on it) and its ipc() form dropped the timeout. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <time.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); semctl(id, 0, IPC_RMID); return 1; } while (0)

static int id;
static long ms_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000L + t.tv_nsec / 1000000; }
static void *poster(void *a) { (void)a; usleep(100000); struct sembuf b = { 0, 1, 0 }; semop(id, &b, 1); return NULL; }

int main(void)
{
	id = semget(IPC_PRIVATE, 1, 0600);
	if (id < 0) { printf("FAIL semget\n"); return 1; }
	struct sembuf down = { 0, -1, 0 };
	struct timespec t = { 0, 200000000 };
	long t0 = ms_now();
	errno = 0;
	int r = semtimedop(id, &down, 1, &t);
	long dt = ms_now() - t0;
	if (r != -1 || errno != EAGAIN) FAIL("semtimedop past its 200 ms: r %d errno %d, want EAGAIN", r, errno);
	if (dt < 150 || dt > 2000) FAIL("it gave up after %ld ms, want about 200", dt);
	struct timespec bad = { 0, 1000000000 };
	errno = 0;
	if (semtimedop(id, &down, 1, &bad) != -1 || errno != EINVAL) FAIL("a timeout of 1e9 ns: errno %d, want EINVAL", errno);
	pthread_t th;
	if (pthread_create(&th, NULL, poster, NULL)) FAIL("pthread_create");
	struct timespec two = { 2, 0 };
	t0 = ms_now();
	if (semtimedop(id, &down, 1, &two)) FAIL("a post during the wait did not end it: errno %d", errno);
	dt = ms_now() - t0;
	pthread_join(th, NULL);
	if (dt > 1500) FAIL("the post ended the wait only after %ld ms", dt);
	semctl(id, 0, IPC_RMID);
	puts("OK");
	return 0;
}
