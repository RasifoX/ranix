// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* getdents(2), x86_64 number 78, the call from before getdents64. Linux fills
 * struct linux_dirent: d_ino and d_off (unsigned long, so 64 bits here),
 * d_reclen, the NUL-ended name, and the file type in the record's last byte.
 * Each record is 8-byte aligned and long enough for name, NUL and type. A
 * directory with a file, a subdirectory, a symlink and a fifo lists each
 * once with the inode stat gives and the right type, the same set getdents64
 * lists; a buffer too small for one record is EINVAL, a file is ENOTDIR, a bad
 * fd EBADF. Ranix answered ENOSYS. OK. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __x86_64__
int main(void)
{
	printf("OK (x86_64 only)\n");
	return 0;
}
#else
struct old_dirent { unsigned long d_ino, d_off; unsigned short d_reclen; char d_name[]; };

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

static const char *names[] = { "f", "d", "l", "p" };
static const unsigned char types[] = { DT_REG, DT_DIR, DT_LNK, DT_FIFO };

int main(void)
{
	char dir[] = "/tmp/gdoldXXXXXX";
	if (!mkdtemp(dir)) FAIL("mkdtemp: %s", strerror(errno));
	char p[64];
	snprintf(p, sizeof p, "%s/f", dir); close(open(p, O_CREAT | O_WRONLY, 0644));
	snprintf(p, sizeof p, "%s/d", dir); mkdir(p, 0755);
	snprintf(p, sizeof p, "%s/l", dir); if (symlink("f", p)) FAIL("symlink: %s", strerror(errno));
	snprintf(p, sizeof p, "%s/p", dir); if (mkfifo(p, 0644)) FAIL("mkfifo: %s", strerror(errno));

	int fd = open(dir, O_RDONLY | O_DIRECTORY);
	if (fd < 0) FAIL("open: %s", strerror(errno));
	char small[8];
	long r = syscall(78, fd, small, sizeof small);
	if (r != -1 || errno != EINVAL) FAIL("small buffer: %ld %s", r, strerror(errno));

	char buf[4096];
	int seen[4] = { 0 }, dots = 0;
	while ((r = syscall(78, fd, buf, sizeof buf)) > 0) {
		for (long off = 0; off < r;) {
			struct old_dirent *d = (struct old_dirent *)(buf + off);
			size_t nl = strlen(d->d_name);
			if (d->d_reclen % 8 || d->d_reclen < 18 + nl + 2) FAIL("reclen %u for %s", d->d_reclen, d->d_name);
			unsigned char t = buf[off + d->d_reclen - 1];
			if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) {
				if (t != DT_DIR) FAIL("%s type %u", d->d_name, t);
				dots++;
			}
			for (int i = 0; i < 4; i++) {
				if (strcmp(d->d_name, names[i])) continue;
				struct stat st;
				snprintf(p, sizeof p, "%s/%s", dir, names[i]);
				lstat(p, &st);
				if (d->d_ino != st.st_ino) FAIL("%s ino %lu, stat %lu", names[i], d->d_ino, (unsigned long)st.st_ino);
				if (t != types[i]) FAIL("%s type %u, want %u", names[i], t, types[i]);
				seen[i]++;
			}
			off += d->d_reclen;
		}
	}
	if (r < 0) FAIL("getdents: %s", strerror(errno));
	for (int i = 0; i < 4; i++)
		if (seen[i] != 1) FAIL("%s listed %d times", names[i], seen[i]);
	if (dots != 2) FAIL("%d dot entries", dots);
	close(fd);

	snprintf(p, sizeof p, "%s/f", dir);
	fd = open(p, O_RDONLY);
	r = syscall(78, fd, buf, sizeof buf);
	if (r != -1 || errno != ENOTDIR) FAIL("file: %ld %s", r, strerror(errno));
	close(fd);
	r = syscall(78, 999, buf, sizeof buf);
	if (r != -1 || errno != EBADF) FAIL("bad fd: %ld %s", r, strerror(errno));

	for (int i = 0; i < 4; i++) {
		snprintf(p, sizeof p, "%s/%s", dir, names[i]);
		if (i == 1) rmdir(p); else unlink(p);
	}
	rmdir(dir);
	printf("OK\n");
	return 0;
}
#endif
