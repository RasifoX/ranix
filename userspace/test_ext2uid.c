/* SPDX-License-Identifier: EUPL-1.2 */
/* 32-bit owners on ext2 survive a remount: the high halves live in the
 * inode's osd2 area as Linux writes them (CPython test_posix.test_chown).
 * Usage: test_ext2uid DEVICE MOUNTPOINT. Prints OK. */
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mount.h>

int main(int argc, char **argv)
{
	if (argc < 3) { printf("FAIL: usage\n"); return 1; }
	char f[256];
	snprintf(f, sizeof f, "%s/uid32", argv[2]);
	int fd = open(f, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0) { printf("FAIL: create %s: %s\n", f, strerror(errno)); return 1; }
	close(fd);
	if (chown(f, 2147483648u, 70000)) { printf("FAIL: chown: %s\n", strerror(errno)); return 1; }
	sync();
	if (umount(argv[2])) { printf("FAIL: umount: %s\n", strerror(errno)); return 1; }
	if (mount(argv[1], argv[2], "ext2", 0, NULL)) { printf("FAIL: mount: %s\n", strerror(errno)); return 1; }
	struct stat st;
	if (stat(f, &st)) { printf("FAIL: stat after remount: %s\n", strerror(errno)); return 1; }
	if (st.st_uid != 2147483648u || st.st_gid != 70000) {
		printf("FAIL: owner %u:%u after remount, want 2147483648:70000\n", st.st_uid, st.st_gid);
		return 1;
	}
	unlink(f);
	printf("OK\n");
	return 0;
}
