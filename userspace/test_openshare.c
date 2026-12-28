/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* What opens and closes on several CPUs share is right without a lock of all of them:
 * 1. a walk is counted on the CPU it begins on, and what it found is not freed under it:
 *    names are opened, asked about and read while others remove and make them again;
 * 2. a close lets go of the caller's record locks, and the last put of an open file of
 *    those the file owns, whichever thread or CPU set them;
 * 3. files, and the kernel's memory for them, made on one CPU go on another: none is
 *    freed twice, and all of it comes back.
 * argv[1]: seconds of the first and the third part (2). Prints OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define NAMES 8

static char dir[64];
static volatile int stop, bad;

#define CHECK(ok, ...) do { if (!(ok)) { if (!bad) { printf("FAIL: " __VA_ARGS__); printf(" (errno %d)\n", errno); } bad = 1; } } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void pin(long n)
{
	cpu_set_t s;
	CPU_ZERO(&s);
	CPU_SET((int)(n % sysconf(_SC_NPROCESSORS_ONLN)), &s);
	sched_setaffinity(0, sizeof s, &s);
}

static void name_of(char *b, int i) { sprintf(b, "%s/d%d/n%d", dir, i % 2, i); }

/* a name's file, made aside and moved in, so that a reader finds a whole one or none */
static void make(int i, int by)
{
	char p[128], t[128], text[32];
	name_of(p, i);
	sprintf(t, "%s/t%d", dir, by);
	int f = open(t, O_CREAT | O_WRONLY | O_TRUNC, 0600), n = sprintf(text, "name %d", i);
	CHECK(f >= 0 && write(f, text, (size_t)n) == n, "make a file");
	close(f);
	CHECK(rename(t, p) == 0, "rename it in");
}

static void *reader(void *a)
{
	char p[128], want[32], got[32];
	struct stat s;
	pin((long)a);
	for (unsigned k = (unsigned)(long)a; !stop; k++) {
		int i = (int)(k % NAMES);
		name_of(p, i);
		sprintf(want, "name %d", i);
		if (k & 8) {
			CHECK(stat(p, &s) == 0 ? S_ISREG(s.st_mode) && s.st_size == (off_t)strlen(want) : errno == ENOENT, "stat %s", p);
			continue;
		}
		int f = open(p, O_RDONLY);
		if (f < 0) { CHECK(errno == ENOENT, "open %s", p); continue; }
		if (k & 16) sched_yield();
		ssize_t n = read(f, got, sizeof got - 1);
		got[n > 0 ? n : 0] = 0;
		CHECK(!strcmp(got, want), "%s reads \"%s\"", p, got);
		CHECK(close(f) == 0, "close");
	}
	return NULL;
}

static void *remover(void *a)
{
	char p[128];
	pin((long)a);
	for (unsigned k = (unsigned)(long)a * 3; !stop; k++) {
		int i = (int)(k % NAMES);
		name_of(p, i);
		if (k & 1) CHECK(unlink(p) == 0 || errno == ENOENT, "unlink");
		make(i, (int)(long)a);   /* over the one there: its inode loses its last name too */
	}
	return NULL;
}

static void walks(double secs)
{
	pthread_t t[8];
	for (int i = 0; i < NAMES; i++) make(i, 0);
	stop = 0;
	for (long i = 0; i < 8; i++) pthread_create(&t[i], NULL, i % 4 == 3 ? remover : reader, (void *)i);
	for (double end = now() + secs; now() < end && !bad; ) usleep(20000);
	stop = 1;
	for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
}

/* is the first byte of path locked for somebody who is not this process? */
static int locked(const char *path)
{
	pid_t p = fork();
	if (!p) {
		struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1 };
		int f = open(path, O_RDWR);
		_exit(f < 0 || fcntl(f, F_GETLK, &l) ? 2 : l.l_type != F_UNLCK);
	}
	int s = 0;
	waitpid(p, &s, 0);
	return WEXITSTATUS(s);
}

static void *close_it(void *fd) { pin(1); close((int)(long)fd); return NULL; }
static void *lock_it(void *fd)
{
	struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1 };
	pin(2);
	CHECK(fcntl((int)(long)fd, F_SETLK, &l) == 0, "set a record lock");
	return NULL;
}

static void run(void *(*fn)(void *), int fd)
{
	pthread_t t;
	pthread_create(&t, NULL, fn, (void *)(long)fd);
	pthread_join(t, NULL);
}

static void locks(void)
{
	char p[128];
	sprintf(p, "%s/locked", dir);
	for (int i = 0; i < 50 && !bad; i++) {
		int a = open(p, O_CREAT | O_RDWR, 0600), b = open(p, O_RDWR), c = open(p, O_RDWR), d = dup(c);
		CHECK(!locked(p), "a new file is locked");
		run(lock_it, a);
		CHECK(locked(p) == 1, "the record lock is not seen");
		run(close_it, b);   /* another open of it: the process's locks go all the same */
		CHECK(!locked(p), "a close left the process's record lock");
		struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_len = 1 };
		CHECK(fcntl(c, F_OFD_SETLK, &l) == 0, "set an open file's lock");
		run(close_it, c);
		CHECK(locked(p) == 1, "an open file's lock went before its last descriptor");
		run(close_it, d);
		CHECK(!locked(p), "the last close left the open file's lock");
		close(a);
		if (i % 2) unlink(p);
	}
}

static long vmstat(const char *name)
{
	static char b[65536];
	int f = open("/proc/vmstat", O_RDONLY);
	ssize_t n = f < 0 ? 0 : read(f, b, sizeof b - 1);
	if (f >= 0) close(f);
	b[n > 0 ? n : 0] = 0;
	size_t l = strlen(name);
	for (char *p = b; p && *p; p = strchr(p, '\n'), p = p ? p + 1 : NULL)
		if (!strncmp(p, name, l) && p[l] == ' ') return atol(p + l);
	return -1;
}

static int pipes[4][2], flying[4];   /* flying: batches given and not closed yet; a table holds 1024 */
static void *giver(void *a)
{
	char p[128];
	pin((long)a);
	name_of(p, 1);
	while (!stop) {
		int f[32];
		while (__atomic_load_n(&flying[(long)a], __ATOMIC_ACQUIRE) > 4) sched_yield();
		__atomic_add_fetch(&flying[(long)a], 1, __ATOMIC_ACQ_REL);
		for (int i = 0; i < 32; i++) f[i] = i % 3 ? open(p, O_RDONLY) : socket(AF_UNIX, SOCK_STREAM, 0);
		CHECK(write(pipes[(long)a][1], f, sizeof f) == sizeof f, "hand files over");
	}
	close(pipes[(long)a][1]);
	return NULL;
}

static void *taker(void *a)
{
	int f[32];
	pin((long)a + 1);
	while (read(pipes[(long)a][0], f, sizeof f) == sizeof f) {
		for (int i = 0; i < 32; i++) CHECK(close(f[i]) == 0, "close what another CPU opened");
		__atomic_sub_fetch(&flying[(long)a], 1, __ATOMIC_ACQ_REL);
	}
	close(pipes[(long)a][0]);
	return NULL;
}

static void memory(double secs)
{
	pthread_t t[8];
	long live = vmstat("kmalloc_live");
	make(1, 0);
	stop = 0;
	for (int i = 0; i < 4; i++) CHECK(pipe(pipes[i]) == 0, "pipe");
	for (long i = 0; i < 4; i++) {
		pthread_create(&t[i], NULL, giver, (void *)i);
		pthread_create(&t[i + 4], NULL, taker, (void *)i);
	}
	usleep((useconds_t)(secs * 1e6));
	stop = 1;
	for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
	usleep(100000);   /* what waits for the other CPUs' looks */
	long after = vmstat("kmalloc_live");
	CHECK(vmstat("kfree_bad") <= 0, "%ld bad frees", vmstat("kfree_bad"));
	CHECK(live < 0 || after - live < 2000, "%ld blocks more than before", after - live);
}

int main(int argc, char **argv)
{
	double secs = argc > 1 && atof(argv[1]) > 0 ? atof(argv[1]) : 2;
	char p[128];
	setvbuf(stdout, NULL, _IONBF, 0);
	sprintf(dir, "/tmp/openshare.%d", (int)getpid());
	mkdir(dir, 0700);
	for (int i = 0; i < 2; i++) { sprintf(p, "%s/d%d", dir, i); mkdir(p, 0700); }
	walks(secs);
	if (!bad) locks();
	if (!bad) memory(secs);
	for (int i = 0; i < NAMES; i++) { name_of(p, i); unlink(p); }
	for (int i = 0; i < 8; i++) { sprintf(p, "%s/t%d", dir, i); unlink(p); }
	sprintf(p, "%s/locked", dir); unlink(p);
	for (int i = 0; i < 2; i++) { sprintf(p, "%s/d%d", dir, i); rmdir(p); }
	rmdir(dir);
	puts(bad ? "FAIL" : "OK");
	return bad;
}
