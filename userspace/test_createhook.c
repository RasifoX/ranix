// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* A create made slow on purpose between the filesystem's answer and caching the
 * new name (test kernel: ranix.test_hooks, PR_RANIX_TEST_HOOK bit 8), while
 * another thread removes that name meanwhile. The name must stay gone: a dentry
 * cached after the remove names a file that no longer has the name, and once
 * its last file closes, freed memory (rmdirrace on Casper: rmdir took the file
 * a racing creat had just made, the creat cached it anyway, then every open
 * of the name freed it again until the kernel faulted in fput). Done for
 * open(O_CREAT), mkdir, mknod (FIFO) and symlink, in the directory given as
 * argv[1] (tmpfs at /dev/shm and ext2 in the suite). The open still gets its file, as on
 * Linux for a file unlinked before open returns; on ext2 Ranix frees an
 * unopened file at its unlink and the open says ENOENT (ext2_open: "freed
 * since the walk found it"), a known difference queued in KUYRUK. Prints OK
 * or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <time.h>
#include <unistd.h>

#define PR_RANIX_TEST_HOOK 0x52580020
#define HOOK_CREATE_PAUSE  8

static char base[200], name[260];
static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

enum { K_OPEN, K_MKDIR, K_MKNOD, K_SYMLINK };
static const char *kname[] = { "open O_CREAT", "mkdir", "mknod", "symlink" };
static int kind, made_fd = -1, made_err, on_ext2;

static void *maker(void *a)
{
	(void)a;
	switch (kind) {
	case K_OPEN:    made_fd = open(name, O_CREAT | O_RDWR, 0644); made_err = made_fd < 0 ? errno : 0; break;
	case K_MKDIR:   made_err = mkdir(name, 0755) ? errno : 0; break;
	case K_MKNOD:   made_err = mknod(name, S_IFIFO | 0644, 0) ? errno : 0; break;
	case K_SYMLINK: made_err = symlink("somewhere", name) ? errno : 0; break;
	}
	return NULL;
}

/* the name gone from under the slowed create, by rmdir or unlink */
static void one(int k)
{
	kind = k;
	made_fd = -1;
	pthread_t t;
	pthread_create(&t, NULL, maker, NULL);
	struct timespec ts = { 0, 60 * 1000 * 1000 };   /* the create sits in its 200 ms pause */
	nanosleep(&ts, NULL);
	int r = k == K_MKDIR ? rmdir(name) : unlink(name);
	int e = r ? errno : 0;
	pthread_join(t, NULL);
	int known = k == K_OPEN && on_ext2 && made_err == ENOENT;   /* see the top */
	CHECK(made_err == 0 || known, "%s: %s", kname[k], strerror(made_err));
	CHECK(r == 0, "%s: the remove during the create: %s", kname[k], strerror(e));
	struct stat st;
	CHECK(lstat(name, &st) == -1 && errno == ENOENT, "%s: the removed name is still found (a dentry cached after the remove)", kname[k]);
	if (made_fd >= 0) {   /* the open has its file, nameless now */
		CHECK(write(made_fd, "data", 4) == 4, "%s: writing the opened file", kname[k]);
		CHECK(fstat(made_fd, &st) == 0 && st.st_nlink == 0, "%s: the opened file has %lu links", kname[k], (unsigned long)st.st_nlink);
		close(made_fd);
	}
	/* the name can be made again, and is new */
	int fd = open(name, O_CREAT | O_EXCL | O_RDWR, 0644);
	CHECK(fd >= 0, "%s: making the name again: %s", kname[k], strerror(errno));
	if (fd >= 0) { close(fd); unlink(name); }
}

int main(int argc, char **argv)
{
	snprintf(base, sizeof base, "%s/createhook.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	if (mkdir(base, 0755)) { printf("FAIL mkdir %s: %s\n", base, strerror(errno)); return 1; }
	snprintf(name, sizeof name, "%s/x", base);
	struct statfs sf;
	on_ext2 = statfs(base, &sf) == 0 && sf.f_type == 0xEF53;
	if (prctl(PR_RANIX_TEST_HOOK, HOOK_CREATE_PAUSE, 0, 0, 0) != 0) {
		printf("SKIP: no test hooks (boot with ranix.test_hooks)\n");
		rmdir(base);
		return 0;
	}
	for (int k = K_OPEN; k <= K_SYMLINK; k++) one(k);
	prctl(PR_RANIX_TEST_HOOK, 0, 0, 0, 0);
	rmdir(base);
	if (!fails) puts("OK");
	return fails ? 1 : 0;
}
