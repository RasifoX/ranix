/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Calls and structures each ABI numbers or lays out its own way, through the
 * C library: truncate, settimeofday and vhangup reach their own call (the
 * generic ABI has vhangup where x86_64 has vfork), and semctl(IPC_STAT) fills
 * the ABI's struct semid_ds and nothing past it. Runs as root. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/sem.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { if (!(c)) { bad = 1; printf("FAIL %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

union semun { int val; struct semid_ds *buf; };

static void t_truncate(void)
{
	const char *f = "/tmp/genabi.f";
	struct stat st;
	int fd = open(f, O_CREAT | O_RDWR | O_TRUNC, 0644);
	CHECK(fd >= 0 && write(fd, "0123456789", 10) == 10, "make file: %s", strerror(errno));
	close(fd);
	CHECK(truncate(f, 4) == 0, "truncate: %s", strerror(errno));
	CHECK(stat(f, &st) == 0 && st.st_size == 4, "size %ld after truncate to 4", (long)st.st_size);
	CHECK(truncate("/tmp/genabi.none", 4) == -1 && errno == ENOENT, "truncate of no file: errno %d", errno);
	unlink(f);
}

static void t_settimeofday(void)
{
	struct timeval a, b;
	struct timezone tz = { 0, 0 };
	gettimeofday(&a, 0);
	CHECK(syscall(SYS_settimeofday, &a, 0) == 0, "settimeofday(now): %s", strerror(errno));
	gettimeofday(&b, 0);
	CHECK(b.tv_sec - a.tv_sec >= 0 && b.tv_sec - a.tv_sec < 5, "clock went %ld s", (long)(b.tv_sec - a.tv_sec));
	CHECK(syscall(SYS_settimeofday, 0, &tz) == 0, "settimeofday(tz): %s", strerror(errno));
	a.tv_usec = 1000001;
	CHECK(syscall(SYS_settimeofday, &a, 0) == -1 && errno == EINVAL, "settimeofday(1000001 us): errno %d", errno);
}

/* in a session of its own, so that a hangup meets no terminal */
static void t_vhangup(void)
{
	int st;
	pid_t p = fork();
	if (!p) {
		setsid();
		pid_t me = getpid();
		long r = syscall(SYS_vhangup);
		if (getpid() != me) _exit(9);                    /* a new process came out of it */
		if (r) _exit(1);
		_exit(waitpid(-1, 0, WNOHANG) == -1 && errno == ECHILD ? 0 : 2);
	}
	CHECK(waitpid(p, &st, 0) == p && st == 0, "vhangup: status %x", st);
}

static void t_semid(void)
{
	struct { unsigned char lo[64]; struct semid_ds ds; unsigned char hi[64]; } g;
	union semun u;
	int id = semget(IPC_PRIVATE, 7, IPC_CREAT | 0640);
	CHECK(id >= 0, "semget: %s", strerror(errno));
	memset(&g, 0xA5, sizeof g);
	u.buf = &g.ds;
	CHECK(semctl(id, 0, IPC_STAT, u) == 0, "IPC_STAT: %s", strerror(errno));
	CHECK(g.ds.sem_nsems == 7, "sem_nsems %lu, not 7", (unsigned long)g.ds.sem_nsems);
	CHECK((g.ds.sem_perm.mode & 0777) == 0640, "mode %o", g.ds.sem_perm.mode);
	CHECK(g.ds.sem_otime == 0, "sem_otime %ld before any semop", (long)g.ds.sem_otime);
	CHECK(labs((long)(time(0) - g.ds.sem_ctime)) < 60, "sem_ctime %ld", (long)g.ds.sem_ctime);
	for (int i = 0; i < 64; i++)
		CHECK(g.lo[i] == 0xA5 && g.hi[i] == 0xA5, "byte %d beside the struct was written", i);
	struct sembuf op = { 3, 1, 0 };
	CHECK(semop(id, &op, 1) == 0, "semop: %s", strerror(errno));
	CHECK(semctl(id, 0, IPC_STAT, u) == 0 && labs((long)(time(0) - g.ds.sem_otime)) < 60,
	      "sem_otime %ld after a semop", (long)g.ds.sem_otime);
	g.ds.sem_perm.mode = 0600;
	CHECK(semctl(id, 0, IPC_SET, u) == 0 && semctl(id, 0, IPC_STAT, u) == 0 && (g.ds.sem_perm.mode & 0777) == 0600,
	      "IPC_SET: mode %o", g.ds.sem_perm.mode);
	semctl(id, 0, IPC_RMID, u);
}

int main(void)
{
	setvbuf(stdout, 0, _IONBF, 0);
	t_truncate();
	t_settimeofday();
	t_vhangup();
	t_semid();
	puts(bad ? "FAIL" : "OK");
	return bad;
}
