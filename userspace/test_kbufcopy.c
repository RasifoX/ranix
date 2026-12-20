/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel's own copies between descriptors move the bytes the source holds:
 * sendfile file to file and to a socket, copy_file_range, splice file to pipe,
 * pipe to file and from /dev/zero, tee, a gathered writev to a pipe, a shared
 * file mapping, and sendfile out of procfs text files (Linux has no splice for
 * some of those: EINVAL is fine there, a fault is not). The buffer each copy
 * goes through is the kernel's, whatever file is on either side (the read and
 * write family on the caller's memory: test_fopkbuf). Prints FAIL lines, then OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sendfile.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); fflush(stdout); fails++; } while (0)

static const char *TMPF = "/tmp/kbufcopy.dat";
static const char DATA[] = "0123456789abcdefghijklmnopqrstuv";   /* 32 bytes */

static int mkfile(const char *p)
{
	int fd = open(p, O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (fd < 0 || write(fd, DATA, 32) != 32) return -1;
	lseek(fd, 0, SEEK_SET);
	return fd;
}

static int same(int fd, const char *want, size_t n)
{
	char b[64] = {0};
	return pread(fd, b, n, 0) == (ssize_t)n && !memcmp(b, want, n);
}

static void i_copies(void)
{
	int in = mkfile(TMPF), out = open("/tmp/kbufcopy.out", O_CREAT | O_TRUNC | O_RDWR, 0644);
	if (in < 0 || out < 0) { FAIL("setup"); return; }
	off_t o = 0;
	if (sendfile(out, in, &o, 32) != 32 || !same(out, DATA, 32)) FAIL("sendfile file to file");
	if (ftruncate(out, 0) || lseek(out, 0, SEEK_SET)) FAIL("truncate");
	loff_t oi = 0, oo = 0;
	if (syscall(SYS_copy_file_range, in, &oi, out, &oo, 32, 0) != 32 || !same(out, DATA, 32)) FAIL("copy_file_range");
	int p[2], q[2], sv[2];
	char b[64];
	if (pipe(p) || pipe(q) || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) { FAIL("pipes"); return; }
	oi = 0;
	if (splice(in, &oi, p[1], NULL, 32, 0) != 32) FAIL("splice file to pipe");
	if (tee(p[0], q[1], 32, 0) != 32 || read(q[0], b, 64) != 32 || memcmp(b, DATA, 32)) FAIL("tee");
	if (ftruncate(out, 0) || lseek(out, 0, SEEK_SET)) FAIL("truncate");
	oo = 0;
	if (splice(p[0], NULL, out, &oo, 32, 0) != 32 || !same(out, DATA, 32)) FAIL("splice pipe to file");
	o = 0;
	if (sendfile(sv[0], in, &o, 32) != 32 || recv(sv[1], b, 64, 0) != 32 || memcmp(b, DATA, 32)) FAIL("sendfile to socket");
	struct iovec v[2] = { { (void *)DATA, 16 }, { (void *)(DATA + 16), 16 } };
	if (writev(p[1], v, 2) != 32 || read(p[0], b, 64) != 32 || memcmp(b, DATA, 32)) FAIL("writev to pipe");
	int z = open("/dev/zero", O_RDONLY);
	char zero[32] = {0};
	if (z < 0 || splice(z, NULL, p[1], NULL, 32, 0) != 32 || read(p[0], b, 64) != 32 || memcmp(b, zero, 32)) FAIL("splice /dev/zero");
	if (z >= 0) close(z);
	/* procfs text through sendfile: Linux has no splice for these (EINVAL); a
	 * copy that runs gives the text a read gives */
	const char *pf[] = { "/proc/self/setgroups", "/proc/self/uid_map", "/proc/self/stat" };
	for (unsigned i = 0; i < sizeof pf / sizeof pf[0]; i++) {
		int um = open(pf[i], O_RDONLY);
		char m1[512] = {0}, m2[512] = {0};
		ssize_t n1 = um >= 0 ? read(um, m1, sizeof m1 - 1) : -1;
		if (um < 0 || n1 <= 0) { if (um >= 0) close(um); continue; }
		if (ftruncate(out, 0) || lseek(out, 0, SEEK_SET)) FAIL("truncate");
		o = 0;
		errno = 0;
		ssize_t sn = sendfile(out, um, &o, sizeof m2 - 1);
		int exact = i < 2;   /* stat's numbers move between two reads */
		if ((sn < 0 && errno != EINVAL) || sn == 0 ||
		    (sn > 0 && exact && (sn != n1 || pread(out, m2, sizeof m2 - 1, 0) != n1 || strcmp(m1, m2))))
			FAIL("sendfile from %s: %zd of %zd, errno %d", pf[i], sn, n1, errno);
		close(um);
	}
	char *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, in, 0);
	if (map == MAP_FAILED || memcmp(map, DATA, 32)) FAIL("file mapping");
	if (map != MAP_FAILED) munmap(map, 4096);
	close(p[0]); close(p[1]); close(q[0]); close(q[1]); close(sv[0]); close(sv[1]); close(in); close(out);
	unlink(TMPF);
	unlink("/tmp/kbufcopy.out");
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	pid_t p = fork();
	if (p == 0) { alarm(60); i_copies(); _exit(fails ? 1 : 0); }
	int st = 0;
	waitpid(p, &st, 0);
	if (!WIFEXITED(st)) FAIL("child status %#x", st);
	else if (WEXITSTATUS(st)) fails++;
	if (!fails) printf("OK\n");
	return fails ? 1 : 0;
}
