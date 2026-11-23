/* SPDX-License-Identifier: EUPL-1.2 */
/* Two things CPython's subprocess tests rely on, as Linux has them:
 * - /proc/self/fd read one entry per getdents64 while closing each listed fd
 *   leaves none open (the position is the fd number, not "the n-th open fd";
 *   test_subprocess.test_close_fds);
 * - lseek on /dev/null and /dev/zero is 0, not ESPIPE (open(devnull, "r+")
 *   in test_*_are_single_inout_fd); a pipe stays ESPIPE.
 * Prints OK. */
#define _GNU_SOURCE
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/syscall.h>

struct d64 { unsigned long long ino; long long off; unsigned short reclen; unsigned char type; char name[256]; };

int main(void)
{
	for (int i = 0; i < 12; i++)
		if (open("/dev/null", O_RDONLY) < 0) { printf("FAIL: open\n"); return 1; }
	int d = open("/proc/self/fd", O_RDONLY | O_DIRECTORY);
	if (d < 0) { printf("FAIL: open /proc/self/fd\n"); return 1; }
	char b[sizeof(struct d64)];
	long k;
	while ((k = syscall(SYS_getdents64, d, b, sizeof b)) > 0)
		for (long o = 0; o < k; ) {
			struct d64 *e = (void *)(b + o);
			int fd = 0, num = e->name[0] != 0;
			for (const char *c = e->name; *c; c++) {
				if (*c < '0' || *c > '9') { num = 0; break; }
				fd = fd * 10 + (*c - '0');
			}
			if (num && fd >= 3 && fd != d) close(fd);
			o += e->reclen;
		}
	close(d);
	for (int f = 3; f < 64; f++)
		if (fcntl(f, F_GETFD) != -1) { printf("FAIL: fd %d left open after listing and closing\n", f); return 1; }

	const char *devs[] = { "/dev/null", "/dev/zero" };
	for (int i = 0; i < 2; i++) {
		int n = open(devs[i], O_RDWR);
		if (n < 0) { printf("FAIL: open %s\n", devs[i]); return 1; }
		off_t a = lseek(n, 0, SEEK_CUR), c = lseek(n, 100, SEEK_SET);
		if (a != 0 || c != 0) { printf("FAIL: lseek %s gave %lld/%lld errno %d, want 0\n", devs[i], (long long)a, (long long)c, errno); return 1; }
		close(n);
	}
	int p[2];
	if (pipe(p) || lseek(p[0], 0, SEEK_CUR) != -1 || errno != ESPIPE) { printf("FAIL: lseek on a pipe not ESPIPE\n"); return 1; }
	printf("OK\n");
	return 0;
}
