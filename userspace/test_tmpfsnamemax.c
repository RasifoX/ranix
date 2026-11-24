// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* NAME_MAX on tmpfs, as on Linux: a 256-byte name is ENAMETOOLONG for
 * mkdir, creat, mknod, symlink, link and rename (it was cut to 255 and
 * stored under the cut name; creat gave EIO); a 255-byte name works and
 * keeps all 255 bytes, also as a rename target (cut to 254 before). Runs in
 * /tmp and /dev/shm. Prints OK. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char n255[256], n256[257];

static int run(const char *base)
{
	char d[64], p[512], q[512], f[512];
	snprintf(d, sizeof d, "%s/test_namemax", base);
	mkdir(d, 0755);
	snprintf(f, sizeof f, "%s/f", d); close(open(f, O_CREAT | O_WRONLY, 0644));
	snprintf(p, sizeof p, "%s/%s", d, n256);
#define LONG(what, call) do { errno = 0; if ((call) != -1 || errno != ENAMETOOLONG) { printf("FAIL %s: %s errno %d\n", base, what, errno); return 1; } } while (0)
	LONG("mkdir 256", mkdir(p, 0755));
	LONG("creat 256", open(p, O_CREAT | O_WRONLY, 0644));
	LONG("mkfifo 256", mkfifo(p, 0644));
	LONG("symlink 256", symlink("f", p));
	LONG("link 256", link(f, p));
	LONG("rename to 256", rename(f, p));

	snprintf(p, sizeof p, "%s/%s", d, n255);
	int fd = open(p, O_CREAT | O_WRONLY, 0644);
	if (fd < 0) { printf("FAIL %s: creat 255 errno %d\n", base, errno); return 1; }
	close(fd);
	struct stat st;
	if (stat(p, &st)) { printf("FAIL %s: stat 255\n", base); return 1; }
	unlink(p);
	snprintf(q, sizeof q, "%s/%s", d, n255);
	if (rename(f, q)) { printf("FAIL %s: rename to 255 errno %d\n", base, errno); return 1; }
	DIR *dd = opendir(d); struct dirent *e; int full = 0;
	while (dd && (e = readdir(dd))) if (strlen(e->d_name) == 255) full = 1;
	if (dd) closedir(dd);
	if (!full) { printf("FAIL %s: renamed name lost its last byte\n", base); return 1; }
	unlink(q);
	rmdir(d);
	return 0;
}

int main(void)
{
	memset(n255, 'n', 255); memset(n256, 'n', 256);
	if (run("/tmp") || run("/dev/shm")) return 1;
	puts("OK");
	return 0;
}
