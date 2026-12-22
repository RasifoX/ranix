/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The flags of an open file, as F_GETFL and /proc/self/fdinfo tell them,
 * whichever call opened it: O_CREAT, O_EXCL, O_NOCTTY and O_TRUNC are the open's
 * own and gone afterwards, close-on-exec is the descriptor's (fdinfo adds it),
 * and the access mode says which way the file is open, a socket's too. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#ifndef TIOCGPTPEER
#define TIOCGPTPEER _IO('T', 0x41)
#endif
#ifndef O_TMPFILE
#define O_TMPFILE (020000000 | O_DIRECTORY)
#endif
#define ONCE (O_CREAT | O_EXCL | O_NOCTTY | O_TRUNC)
#define DIR "/tmp/getflags"
#define F DIR "/f"

static int bad, doors, always;   /* always: what the system adds to every open (O_LARGEFILE on Linux) */

static unsigned fdinfo_flags(int fd)
{
	char p[64], line[128];
	unsigned v = ~0u;
	snprintf(p, sizeof p, "/proc/self/fdinfo/%d", fd);
	FILE *f = fopen(p, "r");
	if (!f) return v;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "flags: %o", &v) == 1) break;
	fclose(f);
	return v;
}

/* fd shows want; may: bits that are not this test's (O_TMPFILE's own...) */
static void shows(const char *door, int fd, int want, int may)
{
	doors++;
	if (fd < 0) { printf("FAIL %s: not opened, errno %d\n", door, errno); bad++; return; }
	int fl = fcntl(fd, F_GETFL), ce = fcntl(fd, F_GETFD) & FD_CLOEXEC ? O_CLOEXEC : 0;
	unsigned in = fdinfo_flags(fd);
	if ((fl & ~(always | may)) != want) { printf("FAIL %s: F_GETFL %#o, want %#o\n", door, (unsigned)fl, (unsigned)want); bad++; }
	if (in != (unsigned)(fl | ce)) { printf("FAIL %s: fdinfo %#o beside F_GETFL %#o\n", door, in, (unsigned)fl); bad++; }
}

static int how2(const char *path, int flags, int mode)
{
	uint64_t how[3] = { (uint64_t)(unsigned)flags, (uint64_t)mode, 0 };
	return (int)syscall(SYS_openat2, AT_FDCWD, path, how, sizeof how);
}

/* the file fd holds, opened anew by its link in /proc */
static int again(const char *dir, int fd, int flags)
{
	char p[64];
	snprintf(p, sizeof p, "%s/%d", dir, fd);
	return open(p, flags, 0600);
}

static void files(void)
{
	int fd = open(F, O_RDWR | ONCE | O_APPEND | O_NONBLOCK | O_CLOEXEC, 0600);
	shows("open", fd, O_RDWR | O_APPEND | O_NONBLOCK, 0);
	shows("dup", dup(fd), O_RDWR | O_APPEND | O_NONBLOCK, 0);
	/* F_SETFL brings none of them in */
	if (fcntl(fd, F_SETFL, ONCE | O_NONBLOCK)) { printf("FAIL F_SETFL: %d\n", errno); bad++; }
	shows("F_SETFL", fd, O_RDWR | O_NONBLOCK, 0);
	shows("creat", creat(F, 0600), O_WRONLY, 0);
	shows("open rdonly", open(F, O_RDONLY | O_NOCTTY | O_CREAT, 0600), O_RDONLY, 0);
	shows("open sync", open(F, O_WRONLY | O_TRUNC | O_SYNC), O_WRONLY | O_SYNC, 0);
	unlink(F);
	shows("openat2", how2(F, O_RDWR | ONCE | O_APPEND | O_CLOEXEC, 0600), O_RDWR | O_APPEND, 0);
	shows("openat2 trunc", how2(F, O_WRONLY | O_TRUNC | O_NOCTTY, 0), O_WRONLY, 0);
	shows("directory", open(DIR, O_RDONLY | O_DIRECTORY | O_NOCTTY), O_RDONLY | O_DIRECTORY, 0);
	fd = open(DIR, O_TMPFILE | O_RDWR | O_EXCL | O_NOCTTY, 0600);
	if (fd >= 0 || errno != EOPNOTSUPP) shows("O_TMPFILE", fd, O_RDWR, O_TMPFILE);

	union { struct file_handle h; char room[sizeof(struct file_handle) + 128]; } u;
	int mnt;
	u.h.handle_bytes = 128;
	if (!name_to_handle_at(AT_FDCWD, F, &u.h, &mnt, 0)) {
		int at = open(DIR, O_RDONLY | O_DIRECTORY);
		fd = open_by_handle_at(at, &u.h, O_RDWR | O_TRUNC | O_NOCTTY);
		if (fd >= 0 || (errno != EPERM && errno != EOPNOTSUPP)) shows("open_by_handle_at", fd, O_RDWR, O_NOFOLLOW);
		close(at);
	}
}

/* by the links in /proc: a file with a name, one without, a memfd, a pipe */
static void links(void)
{
	int p[2], fd = open(F, O_RDWR | O_CREAT, 0600), m = (int)syscall(SYS_memfd_create, "m", 1u /* MFD_CLOEXEC */);
	shows("memfd", m, O_RDWR, 0);
	shows("a file by its link", again("/proc/self/fd", fd, O_RDWR | O_CREAT | O_TRUNC | O_NOCTTY), O_RDWR, 0);
	unlink(F);
	shows("a deleted file by its link", again("/proc/self/fd", fd, O_WRONLY | O_TRUNC | O_NOCTTY | O_CLOEXEC), O_WRONLY, 0);
	shows("a memfd by its link", again("/proc/self/fd", m, O_RDONLY | O_NOCTTY | O_CREAT), O_RDONLY, 0);
	if (pipe(p)) { printf("FAIL pipe: %d\n", errno); bad++; return; }
	shows("a pipe by its link", again("/proc/self/fd", p[0], O_RDONLY | O_NOCTTY | O_NONBLOCK), O_RDONLY | O_NONBLOCK, 0);
	if (pipe2(p, O_CLOEXEC | O_NONBLOCK)) { printf("FAIL pipe2: %d\n", errno); bad++; return; }
	shows("pipe2 read end", p[0], O_RDONLY | O_NONBLOCK, 0);
	shows("pipe2 write end", p[1], O_WRONLY | O_NONBLOCK, 0);
}

static void nodes(void)
{
	if (mkfifo(DIR "/fifo", 0600)) { printf("FAIL mkfifo: %d\n", errno); bad++; }
	shows("fifo", open(DIR "/fifo", O_RDWR | O_CREAT | O_TRUNC | O_NOCTTY | O_NONBLOCK, 0600), O_RDWR | O_NONBLOCK, 0);
	shows("/dev/null", open("/dev/null", O_RDWR | O_CREAT | O_TRUNC | O_NOCTTY, 0600), O_RDWR, 0);
	shows("/proc file", open("/proc/self/comm", O_WRONLY | O_TRUNC | O_NOCTTY), O_WRONLY, 0);
	int m = open("/dev/ptmx", O_RDWR | O_NOCTTY), no = 0;
	shows("ptmx", m, O_RDWR, 0);
	if (ioctl(m, TIOCSPTLCK, &no)) { printf("FAIL unlock the terminal: %d\n", errno); bad++; }
	shows("TIOCGPTPEER", ioctl(m, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC), O_RDWR, O_CLOEXEC);
}

static void others(void)
{
	int sv[2], l = socket(AF_UNIX, SOCK_STREAM, 0), c = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX, .sun_path = DIR "/s" };
	shows("socket", l, O_RDWR, 0);
	shows("socket nonblock", c, O_RDWR | O_NONBLOCK, 0);
	shows("udp socket", socket(AF_INET, SOCK_DGRAM, 0), O_RDWR, 0);
	if (bind(l, (struct sockaddr *)&a, sizeof a) || listen(l, 4) || connect(c, (struct sockaddr *)&a, sizeof a)) { printf("FAIL connect: %d\n", errno); bad++; }
	shows("accept4", accept4(l, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC), O_RDWR | O_NONBLOCK, 0);
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { printf("FAIL socketpair: %d\n", errno); bad++; return; }
	shows("socketpair", sv[0], O_RDWR, 0);
	shows("socketpair, the other", sv[1], O_RDWR, 0);
	shows("eventfd", eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), O_RDWR | O_NONBLOCK, 0);
	shows("epoll", epoll_create1(EPOLL_CLOEXEC), O_RDWR, 0);
	uint64_t fs = 1;   /* LANDLOCK_ACCESS_FS_EXECUTE */
	int r = (int)syscall(444 /* landlock_create_ruleset */, &fs, sizeof fs, 0);
	if (r >= 0) shows("landlock ruleset", r, O_RDWR, 0);
}

static void clean(void)
{
	unlink(F);
	unlink(DIR "/fifo");
	unlink(DIR "/s");
	rmdir(DIR);
}

int main(void)
{
	umask(022);
	clean();
	if (mkdir(DIR, 0700)) { printf("FAIL no directory: %d\n", errno); return 1; }
	int fd = open("/", O_RDONLY);
	always = fcntl(fd, F_GETFL) & ~O_ACCMODE;
	if (always & ONCE) { printf("FAIL a plain open shows %#o\n", (unsigned)always); return 1; }
	close(fd);
	files();
	links();
	nodes();
	others();
	clean();
	printf("%d doors, %d wrong\n%s\n", doors, bad, bad ? "NO" : "OK");
	return bad != 0;
}
