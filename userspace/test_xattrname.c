// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* setxattr as Linux: flags other than XATTR_CREATE/XATTR_REPLACE are EINVAL
 * before anything else, and a name over 255 bytes (or empty) is ERANGE for set,
 * get and remove. Ranix answered the flags with ENODATA and cut the long name
 * to 255, setting it (LTP setxattr01). Usage: test_xattrname DIR (a filesystem
 * with user xattrs, tmpfs). OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char f[256], longname[300];
	snprintf(f, sizeof f, "%s/xattrname-file", dir);
	int fd = open(f, O_CREAT | O_WRONLY, 0644);
	if (fd < 0) { puts("FAIL create"); return 1; }
	close(fd);
	if (setxattr(f, "user.ok", "v", 1, ~0) != -1 || errno != EINVAL) { printf("FAIL flags ~0: errno %d, want EINVAL\n", errno); return 1; }
	memcpy(longname, "user.", 5);
	memset(longname + 5, 'a', 260);
	longname[265] = 0;
	if (setxattr(f, longname, "v", 1, XATTR_CREATE) != -1 || errno != ERANGE) { printf("FAIL long name set: errno %d, want ERANGE\n", errno); return 1; }
	char b[8];
	if (getxattr(f, longname, b, sizeof b) != -1 || errno != ERANGE) { printf("FAIL long name get: errno %d, want ERANGE\n", errno); return 1; }
	if (removexattr(f, longname) != -1 || errno != ERANGE) { printf("FAIL long name remove: errno %d, want ERANGE\n", errno); return 1; }
	if (setxattr(f, "user.ok", "v", 1, XATTR_CREATE)) { printf("FAIL a plain set: errno %d\n", errno); return 1; }
	unlink(f);
	puts("OK");
	return 0;
}
