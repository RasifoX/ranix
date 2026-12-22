// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Two removes of one name at once: one made slow on purpose between taking the
 * name's dentries out of the cache and asking the filesystem (test kernel:
 * ranix.test_hooks, PR_RANIX_TEST_HOOK bit 16), the other done meanwhile by
 * another process. One of them takes the name, the other says ENOENT, and must
 * not put a dentry back: it would name the inode the first one freed, and every
 * later walk of the name reached freed memory (the rmdirrace crash on Casper: a
 * panic in fput after thousands of frees of one inode). After both, the name is
 * gone and can be made again. rmdir and unlink,
 * in the directory given as argv[1] (tmpfs /dev/shm and ramfs /tmp in the
 * suite). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PR_RANIX_TEST_HOOK 0x52580020
#define HOOK_REMOVE_PAUSE  16

static char base[200], name[260];
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

/* dir: rmdir of a directory, else unlink of a file */
static void one(int dir)
{
	const char *what = dir ? "rmdir" : "unlink";
	if (dir ? mkdir(name, 0755) : close(open(name, O_CREAT | O_WRONLY, 0644))) { CHECK(0, "%s: making the name", what); return; }
	struct stat st;
	CHECK(lstat(name, &st) == 0, "%s: the name is not there", what);   /* cached now */
	pid_t slow = fork();
	if (slow == 0) {
		if (prctl(PR_RANIX_TEST_HOOK, HOOK_REMOVE_PAUSE, 0, 0, 0) != 0) _exit(3);
		int r = dir ? rmdir(name) : unlink(name);
		_exit(r == 0 ? 0 : errno == ENOENT ? 1 : 2);
	}
	struct timespec ts = { 0, 60 * 1000 * 1000 };   /* the slow one sits in its pause */
	nanosleep(&ts, NULL);
	int r = dir ? rmdir(name) : unlink(name), err = r ? errno : 0;
	int ws = 0;
	waitpid(slow, &ws, 0);
	int s = WIFEXITED(ws) ? WEXITSTATUS(ws) : -1;
	CHECK((!err && s == 1) || (err == ENOENT && s == 0),
	      "%s: one takes the name and the other says ENOENT: the fast one %s, the slow one's status %d", what, strerror(err), s);
	CHECK(lstat(name, &st) == -1 && errno == ENOENT, "%s: the removed name is still found (a dentry put back over a freed inode)", what);
	int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0644);
	CHECK(fd >= 0, "%s: making the name again: %s", what, strerror(errno));
	if (fd >= 0) { close(fd); unlink(name); }
}

int main(int argc, char **argv)
{
	snprintf(base, sizeof base, "%s/removehook.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	if (mkdir(base, 0755)) { printf("FAIL mkdir %s: %s\n", base, strerror(errno)); return 1; }
	snprintf(name, sizeof name, "%s/x", base);
	if (prctl(PR_RANIX_TEST_HOOK, 0, 0, 0, 0) != 0) {
		printf("SKIP: no test hooks (boot with ranix.test_hooks)\n");
		rmdir(base);
		return 0;
	}
	one(1);
	one(0);
	rmdir(base);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
