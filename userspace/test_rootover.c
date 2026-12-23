/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A filesystem mounted on "/" at run time belongs to the mount namespace it was
 * mounted in, and to the root it was mounted from: another namespace goes on
 * seeing its own root, while the mount is there and after its namespace is gone. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;

static void say(const char *what, int ok)
{
	if (!ok) { bad++; printf("FAIL %s\n", what); }
}

static int there(const char *p)
{
	struct stat st;
	return stat(p, &st) == 0;
}

/* The child mounts type on target, which names its root, then waits for leave */
static void child(int in, int out, const char *jail, const char *type, const char *target)
{
	char c = 'x';
	if (unshare(CLONE_NEWNS)) _exit(2);
	if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) _exit(3);
	if (jail && (chroot(jail) || chdir("/"))) _exit(4);
	if (mount("none", target, type, 0, NULL)) _exit(5);
	if (write(out, &c, 1) != 1 || read(in, &c, 1) != 1) _exit(6);
	_exit(0);
}

static void one(const char *name, const char *jail, const char *type, const char *target)
{
	int a[2], b[2], st;
	char c = 'x', what[96];
	if (pipe(a) || pipe(b)) { bad++; perror("pipe"); return; }
	pid_t p = fork();
	if (!p) child(a[0], b[1], jail, type, target);
	close(b[1]);
	int up = read(b[0], &c, 1) == 1;
	snprintf(what, sizeof what, "%s: the other namespace's root while it is mounted", name);
	if (up) say(what, there("/bin") && there("/proc/self/stat"));
	if (up && write(a[1], &c, 1) != 1) bad++;
	waitpid(p, &st, 0);
	snprintf(what, sizeof what, "%s: child %d", name, WIFEXITED(st) ? WEXITSTATUS(st) : -1);
	say(what, WIFEXITED(st) && !WEXITSTATUS(st));
	snprintf(what, sizeof what, "%s: the other namespace's root after it is gone", name);
	for (int i = 0; i < 200; i++)
		if (!there("/bin") || !there("/proc/self/stat")) { say(what, 0); break; }
	close(a[0]); close(a[1]); close(b[0]);
}

int main(void)
{
	char jail[] = "/tmp/rootoverXXXXXX", in[64];
	setvbuf(stdout, NULL, _IONBF, 0);
	if (geteuid()) { printf("SKIP: root only\n"); return 0; }
	if (!mkdtemp(jail)) { perror("mkdtemp"); return 1; }
	snprintf(in, sizeof in, "%s/keep", jail);
	int fd = open(in, O_CREAT | O_WRONLY, 0600);
	if (fd >= 0) close(fd);
	one("/", NULL, "tmpfs", "/");
	one("/.", NULL, "tmpfs", "/.");
	one("/proc/self/root", NULL, "proc", "/proc/self/root");
	one("chroot", jail, "tmpfs", "/");
	say("the jail's own file", there(in));
	unlink(in);
	say("rmdir of the jail", rmdir(jail) == 0);
	printf(bad ? "FAIL %d\n" : "OK\n", bad);
	return bad != 0;
}
