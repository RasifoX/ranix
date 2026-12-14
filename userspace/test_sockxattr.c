/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * user.* extended attributes on a Unix socket file, as Linux 7.1 allows
 * (the vfs-7.1 xattr series; 5.15 and older refuse with EPERM): a socket
 * bound on tmpfs takes user.varlink and user.userdb.username, reads them
 * back and lists them; a FIFO still refuses (EPERM) and a symlink too.
 * systemd 262 marks its varlink sockets so (XAttrEntryPoint=); without the
 * marks its userdb clients asked systemd-nsresourced, not started yet in
 * early boot, about every user and group and Arch's boot waited out each
 * timeout. Root. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/xattr.h>
#include <unistd.h>

#define D "/tmp/sockxattr"
static int bad;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); printf("\n"); bad = 1; } while (0)

int main(void)
{
	mkdir(D, 0755);
	if (mount("t", D, "tmpfs", 0, NULL)) { printf("FAIL tmpfs: %s\nFAIL\n", strerror(errno)); return 1; }
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strcpy(a.sun_path, D "/sock");
	if (bind(s, (struct sockaddr *)&a, sizeof a)) FAIL("bind: %s", strerror(errno));
	if (setxattr(D "/sock", "user.varlink", "entrypoint", 10, 0)) FAIL("set user.varlink: %s", strerror(errno));
	if (setxattr(D "/sock", "user.userdb.username", "ns-*", 4, 0)) FAIL("set user.userdb.username: %s", strerror(errno));
	char v[32] = "";
	ssize_t n = getxattr(D "/sock", "user.varlink", v, sizeof v);
	if (n != 10 || memcmp(v, "entrypoint", 10)) FAIL("get user.varlink: %zd", n);
	char l[256];
	n = listxattr(D "/sock", l, sizeof l);
	if (n <= 0 || !memmem(l, (size_t)n, "user.userdb.username", 21)) FAIL("list: %zd", n);
	mkfifo(D "/fifo", 0644);
	if (setxattr(D "/fifo", "user.x", "1", 1, 0) != -1 || errno != EPERM) FAIL("a FIFO took user.x (%s)", strerror(errno));
	symlink("sock", D "/link");
	if (lsetxattr(D "/link", "user.x", "1", 1, 0) != -1 || errno != EPERM) FAIL("a symlink took user.x (%s)", strerror(errno));
	close(s);
	umount2(D, MNT_DETACH);
	rmdir(D);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
