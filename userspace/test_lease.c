// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* File leases (fcntl F_SETLEASE), as Linux: a write lease on a file open
 * nowhere else, a read lease only with no writer; a conflicting open from
 * another process signals the holder (SIGIO) and waits until it lets go, an
 * O_NONBLOCK one gets EWOULDBLOCK; while broken, F_GETLEASE says the target
 * and a write lease cannot come down to read for a writer; past
 * lease-break-time the kernel removes it; truncate(2) breaks it too. Ranix
 * had no leases (LTP fcntl23-26, fcntl33). Usage: test_lease DIR (as root). OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static char path[256];

static long ms_now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec * 1000L + t.tv_nsec / 1000000L;
}

/* A child that opens (or truncates, mode -1) the file; exits with the ms it waited, /100 */
static pid_t breaker(int mode)
{
	pid_t c = fork();
	if (c == 0) {
		long t0 = ms_now();
		int r = mode < 0 ? truncate(path, 0) : open(path, mode);
		_exit(r < 0 ? 255 : (int)((ms_now() - t0) / 100 > 250 ? 250 : (ms_now() - t0) / 100));
	}
	return c;
}

static int waited(pid_t c)
{
	int st;
	waitpid(c, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 254;
}

static int sigio_within(sigset_t *s, int sec)
{
	struct timespec to = { sec, 0 };
	return sigtimedwait(s, NULL, &to) == SIGIO;
}

static int set_break_time(int v)
{
	FILE *f = fopen("/proc/sys/fs/lease-break-time", "w");
	if (!f) return -1;
	fprintf(f, "%d\n", v);
	return fclose(f);
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	snprintf(path, sizeof path, "%s/lease-file", dir);
	sigset_t s;
	sigemptyset(&s);
	sigaddset(&s, SIGIO);
	sigprocmask(SIG_BLOCK, &s, NULL);
	int old = 45;
	FILE *bf = fopen("/proc/sys/fs/lease-break-time", "r");
	if (!bf || fscanf(bf, "%d", &old) != 1) { puts("FAIL lease-break-time"); return 1; }
	fclose(bf);

	int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) { puts("FAIL create"); return 1; }
	if (fcntl(fd, F_SETLEASE, F_WRLCK) || fcntl(fd, F_GETLEASE) != F_WRLCK) { printf("FAIL write lease: errno %d\n", errno); return 1; }
	if (fcntl(fd, F_SETLEASE, F_UNLCK) || fcntl(fd, F_GETLEASE) != F_UNLCK) { puts("FAIL unlock"); return 1; }
	if (fcntl(fd, F_SETLEASE, F_RDLCK) != -1 || errno != EAGAIN) { puts("FAIL read lease on a writable file"); return 1; }
	int fw = open(path, O_WRONLY);
	close(fd);
	fd = open(path, O_RDONLY);
	if (fcntl(fd, F_SETLEASE, F_RDLCK) != -1 || errno != EAGAIN) { puts("FAIL read lease with a writer open"); return 1; }
	if (fcntl(fd, F_SETLEASE, F_WRLCK) != -1 || errno != EAGAIN) { puts("FAIL write lease with another open"); return 1; }
	close(fw);

	/* a writer breaks a write lease; downgrade refused, unlock lets it in */
	if (fcntl(fd, F_SETLEASE, F_WRLCK)) { puts("FAIL write lease on O_RDONLY"); return 1; }
	pid_t c = breaker(O_WRONLY);
	if (!sigio_within(&s, 5)) { puts("FAIL no SIGIO for a writer"); return 1; }
	if (fcntl(fd, F_GETLEASE) != F_UNLCK) { puts("FAIL F_GETLEASE during break"); return 1; }
	if (fcntl(fd, F_SETLEASE, F_RDLCK) != -1) { puts("FAIL downgrade allowed for a writer"); return 1; }
	if (fcntl(fd, F_SETLEASE, F_UNLCK)) { puts("FAIL unlock during break"); return 1; }
	int w = waited(c);
	if (w >= 30) { printf("FAIL writer waited %d00 ms after unlock\n", w); return 1; }

	/* a reader: the write lease comes down to read and the reader goes on */
	if (fcntl(fd, F_SETLEASE, F_WRLCK)) { puts("FAIL write lease again"); return 1; }
	c = breaker(O_RDONLY);
	if (!sigio_within(&s, 5)) { puts("FAIL no SIGIO for a reader"); return 1; }
	if (fcntl(fd, F_SETLEASE, F_RDLCK) || fcntl(fd, F_GETLEASE) != F_RDLCK) { puts("FAIL downgrade for a reader"); return 1; }
	if (waited(c) >= 30) { puts("FAIL reader waited after downgrade"); return 1; }

	/* O_NONBLOCK: EWOULDBLOCK at once, the holder still told */
	int nb = open(path, O_WRONLY | O_NONBLOCK);
	if (nb != -1 || errno != EWOULDBLOCK) { puts("FAIL O_NONBLOCK open against a lease"); return 1; }
	if (!sigio_within(&s, 5)) { puts("FAIL no SIGIO for O_NONBLOCK"); return 1; }
	fcntl(fd, F_SETLEASE, F_UNLCK);

	/* the holder does nothing: lease-break-time later the kernel removes it */
	if (set_break_time(1)) { puts("FAIL set lease-break-time"); return 1; }
	if (fcntl(fd, F_SETLEASE, F_RDLCK)) { puts("FAIL read lease"); return 1; }
	c = breaker(-1);   /* truncate */
	if (!sigio_within(&s, 5)) { set_break_time(old); puts("FAIL no SIGIO for truncate"); return 1; }
	w = waited(c);
	set_break_time(old);
	if (w < 5 || w > 40) { printf("FAIL truncate waited %d00 ms, want about 1 s\n", w); return 1; }
	if (fcntl(fd, F_GETLEASE) != F_UNLCK) { puts("FAIL lease left after lease-break-time"); return 1; }
	close(fd);
	unlink(path);
	puts("OK");
	return 0;
}
