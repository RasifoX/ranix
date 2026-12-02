// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* rmdir and unlinkat(AT_REMOVEDIR) judge the last component as written, as
 * Linux's do_rmdir: "." is EINVAL and ".." ENOTEMPTY, before any lookup (on
 * ext2 rmdir(".") removed the directory the caller stood in, on tmpfs it was
 * ENOENT; LTP rmdir02). And a removed directory still open lists nothing:
 * getdents64 is ENOENT (tmpfs listed "." and "..", ext2 gave an empty end;
 * getdents02). In /tmp and, where it is, /var/tmp. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL %s: ", base); printf(__VA_ARGS__); putchar('\n'); return 1; } while (0)

static int expect(const char *what, long r, int want)
{
	if (r == -1 && errno == want) return 0;
	printf("FAIL %s: %ld errno %d, want %d\n", what, r, r == -1 ? errno : 0, want);
	return 1;
}

static int in(const char *base)
{
	char d[256], p[300];
	snprintf(d, sizeof d, "%s/rmdirdots.%d", base, (int)getpid());
	if (mkdir(d, 0755)) FAIL("mkdir: errno %d", errno);
	int home = open(".", O_RDONLY | O_DIRECTORY);
	if (chdir(d)) FAIL("chdir: errno %d", errno);
	int bad = expect("rmdir(\".\")", rmdir("."), EINVAL) | expect("rmdir(\"..\")", rmdir(".."), ENOTEMPTY) |
	          expect("unlinkat(\".\", AT_REMOVEDIR)", syscall(SYS_unlinkat, AT_FDCWD, ".", AT_REMOVEDIR), EINVAL) |
	          expect("rmdir(\"./\")", rmdir("./"), EINVAL);
	if (fchdir(home)) FAIL("fchdir: errno %d", errno);
	close(home);
	snprintf(p, sizeof p, "%s/.", d);
	bad |= expect("rmdir(\"dir/.\")", rmdir(p), EINVAL);
	snprintf(p, sizeof p, "%s/./", d);
	bad |= expect("rmdir(\"dir/./\")", rmdir(p), EINVAL);
	struct stat st;
	if (stat(d, &st)) FAIL("the directory is gone after the refused removals");
	/* removed while open */
	int fd = open(d, O_RDONLY | O_DIRECTORY);
	if (fd < 0 || rmdir(d)) FAIL("open/rmdir: errno %d", errno);
	char buf[4096];
	bad |= expect("getdents64 of a removed directory", syscall(SYS_getdents64, fd, buf, sizeof buf), ENOENT);
	close(fd);
	return bad;
}

int main(void)
{
	struct stat st;
	int bad = in("/tmp");
	if (!stat("/var/tmp", &st) && S_ISDIR(st.st_mode) && !access("/var/tmp", W_OK)) bad |= in("/var/tmp");
	if (!bad) puts("OK");
	return bad;
}
