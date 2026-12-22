/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * What mount(2) is given reaches the filesystem whole, and the filesystem's
 * own error comes back:
 *  long    options past 255 bytes, up to a page: the last one counts as the
 *          first does, by mount(2), by a remount, by fsconfig, and when the
 *          string ends where its page does
 *  fault   options that cannot be read are EFAULT, not "none given"
 *  layers  overlay directories with long names, all of them used; one that is
 *          not there is ENOENT
 *  disk    every type /proc/filesystems lists without "nodev" wants a block
 *          device: a character device is ENOTBLK, by mount(2) and by fsopen;
 *          for tmpfs the source is only a name
 * Root, in a mount namespace of its own. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define A "/tmp/mountdata-a"
#define B "/tmp/mountdata-b"
static int bad;
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); bad = 1; } while (0)
/* call must fail with err, or succeed for 0 */
#define WANT(call, err) do { errno = 0; int r_ = (call) < 0 ? errno : 0; \
	if (r_ != (err)) FAILF("line %d: %s: %s, want %s", __LINE__, #call, strerror(r_), strerror(err)); } while (0)

static int fsopen_(const char *t) { return (int)syscall(430, t, 1); }
static int fsconfig_(int fd, unsigned c, const char *k, const char *v) { return (int)syscall(431, fd, c, k, v, 0); }
static int fsmount_(int fd) { return (int)syscall(432, fd, 1, 0); }
enum { SET_STRING = 1, CMD_CREATE = 6 };

static long kb_of(const struct statfs *s) { return (long)(s->f_blocks * (unsigned long)s->f_bsize / 1024); }
static long kb(const char *dir)
{
	struct statfs s;
	return statfs(dir, &s) ? -1 : kb_of(&s);
}

/* n times "uid=0," and then last, in buf */
static char *padded(char *buf, int n, const char *last)
{
	buf[0] = '\0';
	for (int i = 0; i < n; i++) strcpy(buf + 6 * i, "uid=0,");
	return strcat(buf, last);
}

static void long_options(void)
{
	static char o[4096];
	struct stat st;
	WANT(mount("t", A, "tmpfs", 0, padded(o, 60, "size=1M")), 0);
	if (kb(A) != 1024) FAILF("size= at byte 360: %ld KB, want 1024", kb(A));
	WANT(mount("t", A, NULL, MS_REMOUNT, padded(o, 60, "size=2M")), 0);
	if (kb(A) != 2048) FAILF("a remount's size= at byte 360: %ld KB, want 2048", kb(A));
	umount(A);
	WANT(mount("t", A, "tmpfs", 0, padded(o, 670, "mode=0700,size=3M")), 0);
	if (kb(A) != 3072) FAILF("size= at byte 4030: %ld KB, want 3072", kb(A));
	if (stat(A, &st) || (st.st_mode & 07777) != 0700) FAILF("mode= at byte 4020: %o, want 700", st.st_mode & 07777);
	umount(A);

	/* the string's last byte is the page's last, nothing mapped after it */
	char *p = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (p == MAP_FAILED || munmap(p + 4096, 4096)) { FAILF("mmap: %s", strerror(errno)); return; }
	padded(o, 60, "size=4M");
	char *at = p + 4096 - strlen(o) - 1;
	strcpy(at, o);
	WANT(mount("t", A, "tmpfs", 0, at), 0);
	if (kb(A) != 4096) FAILF("options up to the end of a page: %ld KB, want 4096", kb(A));
	umount(A);
	munmap(p, 4096);

	int fs = fsopen_("tmpfs"), refused = 0;
	for (int i = 0; i < 60; i++) refused += fsconfig_(fs, SET_STRING, "uid", "0") != 0;
	if (refused) FAILF("fsconfig refused %d of 60 options", refused);
	WANT(fsconfig_(fs, SET_STRING, "size", "5M"), 0);
	WANT(fsconfig_(fs, CMD_CREATE, NULL, NULL), 0);
	int m = fsmount_(fs);
	struct statfs s;
	if (m < 0 || fstatfs(m, &s)) FAILF("fsmount: %s", strerror(errno));
	else if (kb_of(&s) != 5120) FAILF("fsconfig size= after 60 options: %ld KB, want 5120", kb_of(&s));
	close(m);
	close(fs);
}

static void unreadable_options(void)
{
	WANT(mount("t", A, "tmpfs", 0, (void *)1), EFAULT);
	WANT(mount("t", A, "tmpfs", 0, "size=1M"), 0);
	WANT(mount("t", A, NULL, MS_REMOUNT, (void *)1), EFAULT);
	umount(A);
}

static void touch(const char *path)
{
	int fd = open(path, O_CREAT | O_WRONLY | O_CLOEXEC, 0644);
	if (fd < 0) FAILF("%s: %s", path, strerror(errno));
	else close(fd);
}

static void overlay_layers(void)
{
	char name[201], lower[256], upper[256], work[256], file[300], o[1024];
	if (mount("o", B, "overlay", 0, "lowerdir=/no/such,upperdir=/no/such,workdir=/no/such") == 0 || errno == ENODEV) {
		if (errno == ENODEV) { printf("overlay: not in this kernel, skipped\n"); return; }
		FAILF("overlay of directories that are not there: mounted");
		umount(B);
	} else if (errno != ENOENT) {
		FAILF("overlay of directories that are not there: %s, want ENOENT", strerror(errno));
	}
	if (mount("t", A, "tmpfs", 0, NULL)) { FAILF("tmpfs: %s", strerror(errno)); return; }
	memset(name, 'n', 200);
	name[200] = '\0';
	snprintf(lower, sizeof lower, A "/l%s", name);
	snprintf(upper, sizeof upper, A "/u%s", name);
	snprintf(work, sizeof work, A "/w%s", name);
	mkdir(lower, 0755); mkdir(upper, 0755); mkdir(work, 0755);
	snprintf(file, sizeof file, "%s/below", lower);
	touch(file);
	snprintf(o, sizeof o, "lowerdir=%s,upperdir=%s,workdir=%s", lower, upper, work);
	WANT(mount("o", B, "overlay", 0, o), 0);
	if (access(B "/below", F_OK)) FAILF("the lower directory's file through the overlay: %s", strerror(errno));
	touch(B "/new");
	umount(B);
	snprintf(file, sizeof file, "%s/new", upper);
	if (access(file, F_OK)) FAILF("a new file is not in the upper directory: %s", strerror(errno));
	umount(A);
}

/* A character device given to a type that needs a block device. fuseblk looks
 * at its options first, and none are given here. */
static void not_a_disk(const char *type)
{
	int options_first = !strcmp(type, "fuseblk");
	errno = 0;
	if (mount("/dev/zero", A, type, 0, NULL) == 0) { FAILF("%s: /dev/zero mounted", type); umount(A); }
	else if (errno != ENOTBLK && !options_first) FAILF("%s: mount of /dev/zero: %s, want ENOTBLK", type, strerror(errno));
	int fs = fsopen_(type);
	if (fs < 0) { FAILF("fsopen %s: %s", type, strerror(errno)); return; }
	WANT(fsconfig_(fs, SET_STRING, "source", "/dev/zero"), 0);
	errno = 0;
	if (fsconfig_(fs, CMD_CREATE, NULL, NULL) == 0) FAILF("%s: /dev/zero made a filesystem", type);
	else if (errno != ENOTBLK && !options_first) FAILF("%s: fsconfig create on /dev/zero: %s, want ENOTBLK", type, strerror(errno));
	close(fs);
}

static void disk_types(void)
{
	FILE *f = fopen("/proc/filesystems", "r");
	char line[128];
	int disks = 0;
	while (f && fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = '\0';
		if (line[0] != '\t') continue;   /* "nodev\ttmpfs" */
		not_a_disk(line + 1);
		disks++;
	}
	if (f) fclose(f);
	if (!disks) printf("no type here needs a disk\n");
	WANT(mount("/dev/zero", A, "tmpfs", 0, NULL), 0);
	umount(A);
}

static void child(void)
{
	mkdir(A, 0755);
	mkdir(B, 0755);
	long_options();
	unreadable_options();
	overlay_layers();
	disk_types();
	umount2(B, MNT_DETACH);
	umount2(A, MNT_DETACH);
	rmdir(A);
	rmdir(B);
}

int main(void)
{
	pid_t p = fork();
	if (p == 0) {
		if (unshare(CLONE_NEWNS)) { printf("FAIL unshare: %s\n", strerror(errno)); _exit(1); }
		mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL);
		child();
		fflush(stdout);
		_exit(bad);
	}
	int st = 0;
	waitpid(p, &st, 0);
	int ok = WIFEXITED(st) && WEXITSTATUS(st) == 0;
	printf(ok ? "OK\n" : "FAIL\n");
	return !ok;
}
