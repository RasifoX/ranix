/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * systemd up to v253 builds a service's mount namespace this way
 * (namespace.c, mount_move_root): a recursive bind of "/" at a staging
 * directory, the service's mounts under it (a private /tmp, a read-only
 * /usr), then chdir there, mount(".", "/", MS_MOVE) and chroot("."). As on
 * Linux, afterwards the service sees the staged tree: its own /tmp, a
 * read-only /usr, /proc and /sys as they are, cwd "/". Ranix refused the move
 * (ELOOP), so Debian 10-12 lost udevd, logind and others (226/NAMESPACE).
 * Runs in a child with its own mount namespace. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define STAGE "/run/test-moveroot"

static int bad;
static void fail(const char *what) { printf("FAIL %s: %s\n", what, strerror(errno)); bad = 1; }
static long fstype(const char *p) { struct statfs s; return statfs(p, &s) ? -1 : (long)s.f_type; }

static int child(void)
{
	if (unshare(CLONE_NEWNS)) { fail("unshare"); return 1; }
	if (mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL)) fail("make-slave");
	mkdir("/run", 0755);
	mkdir(STAGE, 0755);
	if (mount("/", STAGE, NULL, MS_BIND | MS_REC, NULL)) { fail("bind /"); return 1; }
	if (mount("tmpfs", STAGE "/tmp", "tmpfs", 0, "mode=1777")) fail("private tmp");
	if (mount(STAGE "/usr", STAGE "/usr", NULL, MS_BIND | MS_REC, NULL)) fail("bind usr");
	if (mount(NULL, STAGE "/usr", NULL, MS_BIND | MS_REMOUNT | MS_RDONLY, NULL)) fail("usr ro");
	int mark = open(STAGE "/tmp/mark", O_CREAT | O_WRONLY, 0644);
	if (mark < 0) fail("mark in private tmp"); else close(mark);
	if (chdir(STAGE)) { fail("chdir stage"); return 1; }
	if (mount(".", "/", NULL, MS_MOVE, NULL)) { fail("MS_MOVE onto /"); return 1; }
	if (chroot(".")) { fail("chroot ."); return 1; }
	if (chdir("/")) fail("chdir /");
	char cwd[64] = "";
	if (!getcwd(cwd, sizeof cwd) || strcmp(cwd, "/")) { printf("FAIL cwd '%s'\n", cwd); bad = 1; }
	if (access("/tmp/mark", F_OK)) fail("private /tmp not seen");
	if (fstype("/tmp") != 0x01021994) { printf("FAIL /tmp type 0x%lx\n", fstype("/tmp")); bad = 1; }
	int w = open("/usr/.moveroot-probe", O_CREAT | O_WRONLY, 0644);
	if (w >= 0 || errno != EROFS) { printf("FAIL /usr writable (%s)\n", w >= 0 ? "created" : strerror(errno)); bad = 1; if (w >= 0) { close(w); unlink("/usr/.moveroot-probe"); } }
	if (fstype("/proc/self") != 0x9fa0) { printf("FAIL /proc type 0x%lx\n", fstype("/proc/self")); bad = 1; }
	if (fstype("/sys/devices") != 0x62656572) { printf("FAIL /sys type 0x%lx\n", fstype("/sys/devices")); bad = 1; }
	if (access("/etc/passwd", R_OK)) fail("/etc/passwd");
	return bad;
}

int main(void)
{
	pid_t p = fork();
	if (p == 0) { int r = child(); fflush(stdout); _exit(r); }
	int st = 0;
	waitpid(p, &st, 0);
	rmdir(STAGE);
	/* the parent's namespace is untouched: /tmp is still its own */
	if (access("/tmp/mark", F_OK) == 0) { printf("FAIL private tmp leaked to the parent\n"); bad = 1; }
	int ok = !bad && WIFEXITED(st) && WEXITSTATUS(st) == 0;
	printf(ok ? "OK\n" : "FAIL\n");
	return !ok;
}
