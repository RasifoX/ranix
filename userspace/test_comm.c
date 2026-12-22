/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A task's name (comm) as Linux keeps it: at most 15 bytes, the same in a
 * fork's child (which had "_c" added), PR_GET_NAME and /proc agreeing after an
 * exec of a program with a long name; a script goes by its own name, not its
 * interpreter's, in comm and AT_EXECFN; /proc/self/task/TID/comm takes a new
 * name from a thread of the process, cut if long, and EINVAL from another
 * process. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } } while (0)

static const char *comm(int pid, int tid)
{
	static char b[300];
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/task/%d/comm", pid, tid);
	int fd = open(p, O_RDONLY);
	ssize_t n = fd < 0 ? -1 : read(fd, b, sizeof b - 1);
	if (fd >= 0) close(fd);
	b[n > 0 ? n : 0] = '\0';
	b[strcspn(b, "\n")] = '\0';
	return b;
}

static ssize_t put(int pid, int tid, const char *s)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/task/%d/comm", pid, tid);
	int fd = open(p, O_WRONLY);
	if (fd < 0) return -1;
	ssize_t n = write(fd, s, strlen(s));
	int e = errno;
	close(fd);
	errno = e;
	return n;
}

static volatile int tid, stop;
static void *idle(void *a)
{
	tid = (int)syscall(SYS_gettid);
	while (!stop) usleep(1000);
	return a;
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	int me = getpid();
	if (argc > 2 && !strcmp(argv[1], "script")) {   /* the interpreter of the script argv[2] */
		const char *fn = (const char *)getauxval(AT_EXECFN);
		CHECK(!strcmp(comm(me, me), "comm-script.sh"), "a script is named \"%s\"", comm(me, me));
		CHECK(fn && !strcmp(fn, argv[2]), "AT_EXECFN of a script is \"%s\"", fn ? fn : "");
		return bad != 0;
	}
	if (argc > 1 && !strcmp(argv[1], "again")) {   /* run again under a long name */
		char g[16] = "";
		prctl(PR_GET_NAME, g);
		CHECK(!strcmp(comm(me, me), "a-name-longer-t"), "after exec /proc says \"%s\"", comm(me, me));
		CHECK(!strcmp(g, "a-name-longer-t"), "after exec PR_GET_NAME says \"%s\"", g);
		return bad != 0;
	}
	CHECK(prctl(PR_SET_NAME, "parent") == 0, "PR_SET_NAME");
	pid_t c = fork();
	if (!c) {
		CHECK(!strcmp(comm(getpid(), getpid()), "parent"), "a child is named \"%s\"", comm(getpid(), getpid()));
		errno = 0;
		CHECK(put(me, me, "other") == -1 && errno == EINVAL, "another process's name: EINVAL");
		_exit(bad != 0);
	}
	int st = -1;
	waitpid(c, &st, 0);
	CHECK(st == 0, "child status %d", st);
	CHECK(!strcmp(comm(me, me), "parent"), "renamed by the child to \"%s\"", comm(me, me));

	pthread_t t;
	pthread_create(&t, NULL, idle, NULL);
	while (!tid) usleep(1000);
	CHECK(put(me, tid, "render") == 6, "naming a thread");
	CHECK(!strcmp(comm(me, tid), "render"), "the thread is \"%s\"", comm(me, tid));
	CHECK(put(me, tid, "0123456789abcdefXYZ") == 19, "a long name is taken whole");
	CHECK(!strcmp(comm(me, tid), "0123456789abcde"), "and cut to \"%s\"", comm(me, tid));
	CHECK(!strcmp(comm(me, me), "parent"), "the main thread keeps \"%s\"", comm(me, me));
	stop = 1;
	pthread_join(t, NULL);

	const char *ln = "/tmp/a-name-longer-than-fifteen";
	char self[256] = "";
	unlink(ln);
	CHECK(readlink("/proc/self/exe", self, sizeof self - 1) > 0 && symlink(self, ln) == 0, "link %s", self);
	c = fork();
	if (!c) { execl(ln, ln, "again", (char *)NULL); _exit(99); }
	st = -1;
	waitpid(c, &st, 0);
	CHECK(st == 0, "after exec: status %#x", st);
	unlink(ln);

	const char *sc = "/tmp/comm-script.sh";
	int fd = open(sc, O_CREAT | O_TRUNC | O_WRONLY, 0755);
	CHECK(fd >= 0 && fchmod(fd, 0755) == 0 && dprintf(fd, "#!%s script\n", self) > 0, "write %s", sc);
	close(fd);
	c = fork();
	if (!c) { execl(sc, sc, (char *)NULL); _exit(99); }
	st = -1;
	waitpid(c, &st, 0);
	CHECK(st == 0, "script: status %#x", st);
	unlink(sc);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
