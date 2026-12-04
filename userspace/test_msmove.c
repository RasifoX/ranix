// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* mount(MS_MOVE), as Linux: the mount leaves its old place (its files are gone
 * from there) and shows at the new one, with the mounts below it; moving it
 * into its own tree is ELOOP, moving a directory that is not a mount point
 * EINVAL. Ranix took MS_MOVE and did nothing (LTP mount06). Root; all inside a
 * private tmpfs of its own. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define P "/tmp/msmove.t"
static int bad;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); bad = 1; goto out; } while (0)

static int exists(const char *p) { return access(p, F_OK) == 0; }

int main(void)
{
	mkdir(P, 0755);
	if (mount("tmpfs", P, "tmpfs", 0, "size=1m")) { printf("FAIL mount %s: %s\n", P, strerror(errno)); return 1; }
	mount(NULL, P, NULL, MS_PRIVATE, NULL);   /* Linux refuses to move under a shared parent */
	mkdir(P "/a", 0755);
	mkdir(P "/b", 0755);
	if (mount("tmpfs", P "/a", "tmpfs", 0, "size=1m")) FAIL("mount a: %s", strerror(errno));
	close(open(P "/a/file", O_CREAT | O_WRONLY, 0644));
	mkdir(P "/a/sub", 0755);
	if (mount("tmpfs", P "/a/sub", "tmpfs", MS_RDONLY, "size=1m")) FAIL("mount a/sub: %s", strerror(errno));

	errno = 0;
	if (mount(P "/a", P "/a/sub", NULL, MS_MOVE, NULL) == 0 || errno != ELOOP) FAIL("move into its own tree: %s, Linux ELOOP", errno ? strerror(errno) : "taken");
	errno = 0;
	if (mount(P "/b", P "/a", NULL, MS_MOVE, NULL) == 0 || errno != EINVAL) FAIL("move of a non-mount-point: %s, Linux EINVAL", errno ? strerror(errno) : "taken");

	if (mount(P "/a", P "/b", NULL, MS_MOVE, NULL)) FAIL("MS_MOVE: %s", strerror(errno));
	if (!exists(P "/b/file")) FAIL("the moved mount's file is not at the new place");
	if (exists(P "/a/file")) FAIL("the moved mount's file is still at the old place");
	struct statvfs v;
	if (statvfs(P "/b/sub", &v) || !(v.f_flag & ST_RDONLY)) FAIL("the read-only mount below did not move with it");
	if (umount(P "/b/sub")) FAIL("umount b/sub: %s", strerror(errno));
	if (umount(P "/b")) FAIL("umount b: %s", strerror(errno));
	puts("OK");
out:
	umount(P "/a/sub"); umount(P "/a"); umount(P "/b/sub"); umount(P "/b");
	umount(P);
	rmdir(P);
	return bad;
}
