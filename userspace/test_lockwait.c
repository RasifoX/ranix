/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Waiting for a file lock (F_SETLKW, F_OFD_SETLKW, flock) is sleeping: it takes no
 * processor time, ends soon after the lock is free, or with a signal, and two
 * processes that would wait for each other are told so, however they meet. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef F_OFD_SETLK
#define F_OFD_SETLK 37
#define F_OFD_SETLKW 38
#endif
static const char *path = "/tmp/lockwait";
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); puts(""); fails++; } } while (0)
static struct shared { volatile int ready; volatile double woke; volatile int cpu_ms, err; } *sh;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec / 1e9; }
static void on(int s) { (void)s; }

static int take(int how, int fd, int type, int wait)
{
	struct flock l = { .l_type = (short)type, .l_whence = SEEK_SET, .l_start = 0, .l_len = 10 };
	if (how == 2) return flock(fd, (type == F_UNLCK ? LOCK_UN : type == F_WRLCK ? LOCK_EX : LOCK_SH) | (wait ? 0 : LOCK_NB));
	return fcntl(fd, how ? (wait ? F_OFD_SETLKW : F_OFD_SETLK) : (wait ? F_SETLKW : F_SETLK), &l);
}

/* a child waits while we hold it; `end`: F_UNLCK, F_RDLCK (it wants to read) or 0, a signal */
static void waits(int how, int end)
{
	static const char *const name[] = { "F_SETLKW", "F_OFD_SETLKW", "flock" };
	int fd = open(path, O_RDWR | O_CREAT, 0600);
	memset((void *)sh, 0, sizeof *sh);
	CHECK(take(how, fd, F_WRLCK, 0) == 0, "%s: first lock, errno %d", name[how], errno);
	pid_t p = fork();
	if (!p) {
		struct sigaction a = { .sa_handler = on };
		sigaction(SIGUSR1, &a, NULL);
		int mine = open(path, O_RDWR);
		sh->ready = 1;
		int r = take(how, mine, end == F_RDLCK ? F_RDLCK : F_WRLCK, 1);
		sh->err = r ? errno : 0;
		sh->woke = now();
		struct rusage u;
		getrusage(RUSAGE_SELF, &u);
		sh->cpu_ms = (int)((u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000);
		_exit(0);
	}
	while (!sh->ready) usleep(1000);
	usleep(600000);
	CHECK(!sh->woke, "%s: did not wait", name[how]);
	double t = now();
	if (end == 3) kill(p, SIGUSR1);
	else CHECK(take(how, fd, end, 0) == 0, "%s: letting go, errno %d", name[how], errno);
	waitpid(p, NULL, 0);
	double took = sh->woke - t;
	CHECK(sh->err == (end == 3 ? EINTR : 0), "%s end %d: errno %d", name[how], end, sh->err);
	CHECK(took < 0.2, "%s end %d: %.3f s until it went on", name[how], end, took);
	CHECK(sh->cpu_ms < 100, "%s end %d: %d ms of processor time while it waited 600 ms", name[how], end, sh->cpu_ms);
	close(fd);
}

static int byte(int fd, int at, int type)
{
	struct flock l = { .l_type = (short)type, .l_whence = SEEK_SET, .l_start = at, .l_len = 1 };
	return fcntl(fd, F_SETLKW, &l);
}

/* each has one byte and asks for the other's at the same moment: one of them is told */
static void meet(void)
{
	int fd = open(path, O_RDWR), none = 0;
	for (int i = 0; i < 200; i++) {
		int go[2], c;
		pid_t p[2];
		if (pipe(go)) return;
		sh->ready = 0;
		for (int k = 0; k < 2; k++) if (!(p[k] = fork())) {
			close(go[1]);
			alarm(5);
			byte(fd, k, F_WRLCK);
			__atomic_add_fetch(&sh->ready, 1, __ATOMIC_SEQ_CST);
			if (read(go[0], &c, 1) < 0) _exit(9);
			int r = byte(fd, !k, F_WRLCK);
			_exit(r ? errno == EDEADLK ? 1 : 2 : 0);
		}
		while (sh->ready < 2) usleep(100);
		close(go[0]); close(go[1]);
		int told = 0, st;
		for (int k = 0; k < 2; k++) {
			waitpid(p[k], &st, 0);
			if (!WIFEXITED(st)) { none++; continue; }
			told += WEXITSTATUS(st) == 1;
			CHECK(WEXITSTATUS(st) < 2, "deadlock: exit %d", WEXITSTATUS(st));
		}
		CHECK(told == 1, "round %d: %d of 2 told of the deadlock", i, told);
		if (fails) break;
	}
	CHECK(!none, "%d waited for each other for ever", none);
	close(fd);
}

/* many in a row for one lock, each adds one: nobody is forgotten, nobody is let in twice */
static void crowd(int how)
{
	sh->err = 0;
	for (int k = 0; k < 8; k++) if (!fork()) {
		int fd = open(path, O_RDWR);
		alarm(60);
		for (int i = 0; i < 500; i++) {
			if (take(how, fd, F_WRLCK, 1)) _exit(1);
			int v = sh->err;
			if (i % 50 == 0) sched_yield();
			sh->err = v + 1;
			take(how, fd, F_UNLCK, 1);
		}
		_exit(0);
	}
	int st, bad = 0;
	while (wait(&st) > 0) bad += st != 0;
	CHECK(!bad && sh->err == 4000, "crowd %d: %d of 4000, %d ended badly", how, sh->err, bad);
}

/* two readers of one file both want to write: each gives up its share first, so both get there */
static void convert(void)
{
	int st, bad = 0;
	sh->ready = 0;
	for (int k = 0; k < 2; k++) if (!fork()) {
		int fd = open(path, O_RDWR);
		alarm(5);
		if (flock(fd, LOCK_SH)) _exit(1);
		__atomic_add_fetch(&sh->ready, 1, __ATOMIC_SEQ_CST);
		while (sh->ready < 2) usleep(1000);
		_exit(flock(fd, LOCK_EX) ? 2 : 0);
	}
	while (wait(&st) > 0) bad += st != 0;
	CHECK(!bad, "%d of two readers never got to write", bad);
	int a = open(path, O_RDWR), b = open(path, O_RDWR), c = open(path, O_RDWR);
	flock(a, LOCK_SH); flock(b, LOCK_SH);
	CHECK(flock(a, LOCK_EX | LOCK_NB) == -1 && errno == EWOULDBLOCK, "a second reader is no conflict");
	CHECK(flock(b, LOCK_EX | LOCK_NB) == 0, "the share was not given up, errno %d", errno);
	CHECK(flock(c, LOCK_SH | LOCK_NB) == -1, "shared beside a writer");
	CHECK(flock(b, LOCK_SH) == 0 && flock(c, LOCK_SH | LOCK_NB) == 0, "a writer turned reader does not share");
	close(a); close(b); close(c);
}

/* two tasks wait by one open file: the first to get the lock got it for both */
static void one_file(int kind)
{
	int st, bad = 0, a = open(path, O_RDWR), b = open(path, O_RDWR);
	flock(a, LOCK_EX);
	for (int k = 0; k < 2; k++) if (!fork()) {
		alarm(5);
		_exit(flock(b, kind) != 0);
	}
	usleep(200000);
	flock(a, LOCK_UN);
	while (wait(&st) > 0) bad += st != 0;
	CHECK(!bad, "%d of two that wait by one open file never got it", bad);
	flock(b, LOCK_UN);
	CHECK(flock(a, LOCK_EX | LOCK_NB) == 0, "one unlock did not free what two asked for by one open file");
	close(a); close(b);
}

int main(void)
{
	sh = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	setvbuf(stdout, NULL, _IONBF, 0);
	for (int how = 0; how < 3; how++) {
		waits(how, F_UNLCK);
		waits(how, F_RDLCK);
		waits(how, 3);
		crowd(how);
	}
	convert();
	one_file(LOCK_SH);
	one_file(LOCK_EX);
	meet();
	unlink(path);
	if (!fails) puts("OK");
	return fails != 0;
}
