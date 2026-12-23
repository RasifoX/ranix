/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* An overlay whose layers hold its own mount point: what is removed under it is not read again. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
static void say(const char *what, int r) { printf("%s: %d %s\n", what, r, r ? strerror(errno) : ""); fflush(stdout); }

static int try(const char *opts, int refused)
{
	struct stat st;
	if (mkdir("/tmp/ovs", 0755) || mount("t", "/tmp/ovs", "tmpfs", 0, NULL) || chdir("/tmp/ovs")) { say("setup", -1); return 1; }
	mkdir("a", 0755); mkdir("a/d0", 0755); mkdir("a/d0/x", 0755); mkdir("a/e", 0755); mkdir("a/e/f", 0755); mkdir("d0", 0755); mkdir("d0/in", 0755); mkdir("up", 0755); mkdir("wk", 0755); mkdir("d0/d1", 0755);
	int r = mount("o", "d0", "overlay", 0, opts);
	int e = errno; say(opts, r); errno = e;
	if (refused ? r == 0 || errno != EINVAL : r) { printf("  %s wanted\n", refused ? "EINVAL" : "a mount"); bad = 1; }
	int rm = unlinkat(AT_FDCWD, "d0/in", AT_REMOVEDIR); say("rmdir d0/in", rm);
	rm = unlinkat(AT_FDCWD, "d0/d0/d1", AT_REMOVEDIR); say("rmdir d0/d0/d1", rm);
	rm = unlinkat(AT_FDCWD, "d0/d0/in", AT_REMOVEDIR); say("rmdir d0/d0/in", rm);
	rm = unlinkat(AT_FDCWD, "d0/d0", AT_REMOVEDIR); say("rmdir d0/d0", rm);
	for (int i = 0; i < 50; i++) { stat("d0/d0", &st); stat("d0", &st); unlink("d0"); unlink("d0/d0"); }
	say("umount", umount2("d0", 0));
	for (int i = 0; i < 50; i++) { stat("d0", &st); unlink("d0"); rmdir("d0"); }
	chdir("/"); umount2("/tmp/ovs", MNT_DETACH); rmdir("/tmp/ovs");
	return 0;
}

/* the mount point is in the upper layer, as Linux allows; its name and one a task stands in go through the overlay */
static void inside(void)
{
	struct stat st;
	const char *o = "lowerdir=up,upperdir=a,workdir=wk";
	if (mkdir("/tmp/ovs", 0755) || mount("t", "/tmp/ovs", "tmpfs", 0, NULL) || chdir("/tmp/ovs")) { say("setup", -1); return; }
	mkdir("a", 0755); mkdir("a/d0", 0755); mkdir("a/e", 0755); mkdir("a/e/f", 0755); mkdir("up", 0755); mkdir("wk", 0755);
	int fd = open("a/e/f", O_PATH | O_DIRECTORY);
	say(o, mount("o", "a/d0", "overlay", 0, o));
	say("rmdir through it: e/f", rmdir("a/d0/e/f"));
	say("rmdir through it: e", rmdir("a/d0/e"));
	int gone = stat("a/e", &st); say("stat a/e", gone);
	if (!gone) { printf("  a name that went through the overlay is still there\n"); bad = 1; }
	say("stat a/e/f", stat("a/e/f", &st));
	say("fstatat fd", fstatat(fd, ".", &st, 0));
	say("rmdir through it: d0", rmdir("a/d0/d0"));
	say("stat a/d0", stat("a/d0", &st));
	say("mkdir a/d0", mkdir("a/d0", 0755));
	say("umount", umount2("a/d0", 0));
	for (int i = 0; i < 50; i++) { stat("a/d0", &st); stat("a/e", &st); unlink("a/d0"); unlink("a/e"); mkdir("a/z", 0755); rmdir("a/z"); }
	close(fd); chdir("/"); umount2("/tmp/ovs", MNT_DETACH); rmdir("/tmp/ovs");
}

/* a file and a directory that come into the upper layer by a rename, with the overlay up, go through it */
static void moved_in(void)
{
	struct stat st;
	char n[24];
	const char *o = "lowerdir=low,upperdir=up,workdir=wk";
	if (mkdir("/tmp/ovs", 0755) || mount("t", "/tmp/ovs", "tmpfs", 0, NULL) || chdir("/tmp/ovs")) { say("setup", -1); return; }
	mkdir("low", 0755); mkdir("up", 0755); mkdir("wk", 0755); mkdir("m", 0755); mkdir("out", 0755); mkdir("out/d", 0755); mkdir("out/d/e", 0755);
	close(open("out/f", O_CREAT | O_WRONLY, 0600));
	stat("out/f", &st); stat("out/d/e", &st);
	int r = mount("o", "m", "overlay", 0, o);
	if (r || rename("out/f", "up/f") || rename("out/d", "up/d")) { say("rename into the upper layer", -1); bad = 1; }
	if (unlink("m/f") || rmdir("m/d/e") || rmdir("m/d")) { say("through it: f, d/e, d", -1); bad = 1; }
	for (int i = 0; i < 100; i++) { snprintf(n, sizeof n, "out/%d", i); mkdir(n, 0755); }   /* takes the memory given back */
	if (!stat("up/f", &st) || !stat("up/d/e", &st) || !stat("up/d", &st)) { printf("  a name that came by a rename and went through the overlay is still there\n"); bad = 1; }
	say("umount", umount2("m", 0));
	chdir("/"); umount2("/tmp/ovs", MNT_DETACH); rmdir("/tmp/ovs");
}

int main(void)
{
	if (unshare(CLONE_NEWNS) || mount("", "/", NULL, MS_REC | MS_PRIVATE, NULL)) { perror("unshare"); return 1; }
	try("lowerdir=.,upperdir=.,workdir=.", 1);
	try("lowerdir=.,upperdir=.,workdir=wk", 1);
	try("lowerdir=.,upperdir=up,workdir=wk", 0);
	inside();
	moved_in();
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
