/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * A file's owner copying its permissions as cp -p does: the POSIX ACL
 * attribute (system.posix_acl_access) is set (Linux with ACLs) or not
 * supported (EOPNOTSUPP: a filesystem without them, and cp falls back to
 * chmod), never refused with EPERM. Ranix had no ACLs then and said EPERM to
 * anyone but root: apt-key, run as _apt, failed to copy the archive keyrings
 * and Debian's apt update called every repository signature invalid.
 * What an ACL does is in test_posixacl.c.
 * Root; runs the check as an unprivileged user. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

static int child(void)
{
	int bad = 0;
	if (setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534)) { printf("FAIL drop privileges\n"); return 1; }
	char path[64];
	snprintf(path, sizeof path, "/tmp/xattracl.%d", (int)getpid());
	int fd = open(path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd < 0) { printf("FAIL create: %s\n", strerror(errno)); return 1; }
	/* the ACL equal to mode 0644: user::rw- group::r-- other::r-- */
	struct { uint32_t ver; struct { uint16_t tag, perm; uint32_t id; } e[3]; } acl = {
		2, { { 0x01, 6, 0xffffffff }, { 0x04, 4, 0xffffffff }, { 0x20, 4, 0xffffffff } } };
	errno = 0;
	int r = fsetxattr(fd, "system.posix_acl_access", &acl, sizeof acl, 0);
	if (r != 0 && errno != EOPNOTSUPP) { printf("FAIL set the ACL as its owner: %s\n", strerror(errno)); bad = 1; }
	char buf[64];
	errno = 0;
	ssize_t g = fgetxattr(fd, "system.posix_acl_access", buf, sizeof buf);
	if (g < 0 && errno != ENODATA && errno != EOPNOTSUPP) { printf("FAIL read the ACL: %s\n", strerror(errno)); bad = 1; }
	if (fchmod(fd, 0600)) { printf("FAIL chmod: %s\n", strerror(errno)); bad = 1; }
	close(fd);
	unlink(path);
	return bad;
}

int main(void)
{
	pid_t p = fork();
	if (p == 0) { int r = child(); fflush(stdout); _exit(r); }
	int st = 0;
	waitpid(p, &st, 0);
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	printf(ok ? "OK\n" : "FAIL\n");
	return !ok;
}
