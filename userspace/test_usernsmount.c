/* SPDX-License-Identifier: EUPL-1.2 */
/* Mounts by a user in a user namespace of its own (user_namespaces(7), mount_namespaces(7)):
 * what a sandbox needs works, and what came from outside can be neither uncovered, nor made
 * writable, nor taken away; and nothing of it is seen outside. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>
#include <unistd.h>

static int bad;
#define CHECK(c, ...) do { errno = 0; if (!(c)) { printf("FAIL: " __VA_ARGS__); printf(" (errno %d)\n", errno); bad++; } } while (0)
#define REFUSED(call, want, ...) CHECK((call) == -1 && errno == (want), __VA_ARGS__)

static void put(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_CREAT, 0644);
	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) { printf("FAIL: write %s (errno %d)\n", path, errno); bad++; }
	if (fd >= 0) close(fd);
}
static int lines(const char *path) { FILE *f = fopen(path, "r"); int n = 0, c; while (f && (c = fgetc(f)) != EOF) n += c == '\n'; if (f) fclose(f); return n; }

static int ready, resume, outer_tty = -1;
static void inside(int outer, int covered)
{
	char map[40], p[300];
	uid_t u = getuid();
	gid_t g = getgid();
	CHECK(!unshare(CLONE_NEWUSER | CLONE_NEWNS | CLONE_NEWPID), "unshare");
	put("/proc/self/setgroups", "deny");
	snprintf(map, sizeof map, "0 %u 1", u);
	put("/proc/self/uid_map", map);
	snprintf(map, sizeof map, "0 %u 1", g);
	put("/proc/self/gid_map", map);
	CHECK(!mount("none", "/", NULL, MS_REC | MS_SLAVE, NULL), "make / a slave");

	/* a place of its own */
	CHECK(!mount("tmpfs", "/tmp/um/new", "tmpfs", MS_NOSUID, "mode=0755"), "tmpfs");
	struct stat st;
	CHECK(!stat("/tmp/um/new", &st) && st.st_uid == 0, "its root is not ours");
	put("/tmp/um/new/f", "x");
	put("/tmp/um/new/f2", "x");
	REFUSED(mknod("/tmp/um/new/null", S_IFCHR | 0666, makedev(1, 3)), EPERM, "a device node");
	REFUSED(mount("none", "/tmp/um/new", NULL, MS_REMOUNT | MS_BIND, NULL), EPERM, "nodev of our tmpfs is taken off");
	CHECK(!mount("none", "/tmp/um/new", NULL, MS_REMOUNT | MS_BIND | MS_NODEV | MS_NOSUID | MS_RDONLY, NULL), "our tmpfs read-only");
	CHECK(!mount("none", "/tmp/um/new", NULL, MS_REMOUNT | MS_BIND | MS_NODEV | MS_NOSUID, NULL), "and writable again");
	CHECK(!mkdir("/tmp/um/new/old", 0755) && !mkdir("/tmp/um/new/b", 0755) && !mkdir("/tmp/um/new/p", 0755) && !mkdir("/tmp/um/new/t", 0755), "mkdir");

	/* what is not for it */
	REFUSED(mount("/dev/ram0", "/tmp/um/new/t", "ext4", 0, NULL), EPERM, "ext4");
	REFUSED(mount("overlay", "/tmp/um/new/t", "overlay", 0, "lowerdir=/bin:/proc"), EPERM, "overlay");
	REFUSED(syscall(430, "ext4", 0), EPERM, "fsopen ext4");
	REFUSED(umount2("/proc", MNT_DETACH), EINVAL, "/proc comes off");
	REFUSED(umount2("/tmp/um/a/h", MNT_DETACH), EINVAL, "the cover comes off");
	REFUSED(mount("/tmp/um/a/h", "/tmp/um/new/t", NULL, MS_MOVE, NULL), EINVAL, "the cover moves");
	REFUSED(mount("/tmp/um/a", "/tmp/um/new/t", NULL, MS_BIND, NULL), EINVAL, "a bind without the cover");
	REFUSED(syscall(428, AT_FDCWD, "/tmp/um/a", 1), EINVAL, "open_tree without the cover");
	REFUSED(mount("none", "/tmp/um/ro", NULL, MS_REMOUNT | MS_BIND, NULL), EPERM, "a read-only mount is made writable");
	REFUSED(mount("none", "/tmp/um/a", NULL, MS_REMOUNT, "size=1M"), EPERM, "another's filesystem gets options");
	struct { unsigned long long set, clr, prop, fd; } at = { 0, 1, 0, 0 };
	REFUSED(syscall(442, AT_FDCWD, "/tmp/um/ro", 0, &at, sizeof at), EPERM, "mount_setattr makes it writable");
	snprintf(p, sizeof p, "/proc/self/fd/%d", outer);
	REFUSED(mount("tmpfs", p, "tmpfs", 0, NULL), EINVAL, "a mount in the table outside");

	/* with the cover, and what was locked stays so in the copy */
	CHECK(!mount("/tmp/um/a", "/tmp/um/new/b", NULL, MS_BIND | MS_REC, NULL), "a bind with the cover");
	CHECK(access("/tmp/um/new/b/h/secret", F_OK), "the bind shows what is covered");
	REFUSED(umount2("/tmp/um/new/b/h", MNT_DETACH), EINVAL, "the copy's cover comes off");
	int fd = open("/tmp/um/new/b", O_RDONLY | O_DIRECTORY);
	CHECK(!umount2("/tmp/um/new/b", MNT_DETACH), "the bind comes off");
	CHECK(faccessat(fd, "h/secret", F_OK, 0), "an open directory shows what is covered once its mount is gone");
	CHECK(!faccessat(fd, "h/cover", F_OK, 0), "the cover is gone from the open directory");
	close(fd);

	/* what is unmounted from a peer takes no cover with it */
	CHECK(!mount("none", "/tmp/um/a", NULL, MS_SHARED | MS_REC, NULL) && !mount("/tmp/um/a", "/tmp/um/new/b", NULL, MS_BIND | MS_REC, NULL), "a shared bind");
	CHECK(!umount2("/tmp/um/new/b", MNT_DETACH), "the shared bind comes off");
	CHECK(access("/tmp/um/a/h/secret", F_OK) && !access("/tmp/um/a/h/cover", F_OK), "unmounting a peer uncovered it");

	/* terminals of its own */
	CHECK(!mount("devpts", "/tmp/um/new/t", "devpts", MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666,mode=620"), "devpts");
	int n = 0, tty = open("/tmp/um/new/t/ptmx", O_RDWR | O_NOCTTY), num = -1;
	CHECK(tty >= 0 && !ioctl(tty, TIOCGPTN, &num), "its ptmx");
	DIR *d = opendir("/tmp/um/new/t");
	for (struct dirent *e; d && (e = readdir(d)); ) n += e->d_name[0] != '.';
	if (d) closedir(d);
	CHECK(n == 2, "%d names in its devpts, for its ptmx and one terminal", n);
	snprintf(p, sizeof p, "/tmp/um/new/t/%d", num);
	CHECK(!access(p, F_OK), "its terminal is not there");
	snprintf(p, sizeof p, "/tmp/um/new/t/%d", outer_tty);
	CHECK(access(p, F_OK), "a terminal of outside is there");
	if (tty >= 0) close(tty);
	umount2("/tmp/um/new/t", MNT_DETACH);

	/* a file of outside shown here, and a directory of ours where outside watches one of the same name */
	CHECK(!mount("/tmp/um/out/file", "/tmp/um/new/f", NULL, MS_BIND, NULL), "a bind of a file");
	CHECK(!mount("/tmp/um/out/other", "/tmp/um/new/f2", NULL, MS_BIND, NULL), "a bind of a second file");
	CHECK(!mount("/tmp/um/out/full", "/tmp/um/new/b", NULL, MS_BIND, NULL), "a bind of a directory");
	/* shown here with something on it, and shown here with somebody standing in it */
	CHECK(!mount("tmpfs", "/tmp/um/out/full", "tmpfs", 0, NULL), "a tmpfs on a directory that is shown too");
	mkdir("/tmp/um/new/stand", 0755);
	CHECK(!mount("/tmp/um/out/empty", "/tmp/um/new/stand", NULL, MS_BIND, NULL) && !chdir("/tmp/um/new/stand"), "standing in a bind");
	CHECK(!mount("tmpfs", "/tmp/um/out/dir", "tmpfs", 0, NULL), "a tmpfs on a directory of outside");
	put("/tmp/um/out/dir/ours", "x");
	unlink("/tmp/um/out/dir/ours");
	char go = 'x';
	CHECK(write(ready, &go, 1) == 1 && read(resume, &go, 1) == 1, "to and fro");
	CHECK(open("/tmp/um/new/f", O_RDONLY) < 0 && open("/tmp/um/new/f2", O_RDONLY) < 0, "a bind of a removed file shows something");
	CHECK(access("../file", F_OK) && access("../other", F_OK) && access("../full", F_OK), "the way up from a removed directory leads outside the bind");
	CHECK(!chdir("/") && !umount2("/tmp/um/new/stand", MNT_DETACH), "out of it");
	CHECK(!access("/tmp/um/new/b/in", F_OK), "a directory that was not removed is gone from here");
	CHECK(!umount2("/tmp/um/new/f", MNT_DETACH) && !umount2("/tmp/um/new/f2", MNT_DETACH) && !umount2("/tmp/um/new/b", MNT_DETACH), "the binds come off");
	CHECK(!access("/tmp/um/new/f", R_OK), "what was under it");

	pid_t c = fork();
	if (!c) {
		bad = 0;
		if (covered) REFUSED(mount("proc", "/tmp/um/new/p", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL), EPERM, "a new proc shows what is covered in the old");
		else CHECK(!mount("proc", "/tmp/um/new/p", "proc", MS_NOSUID | MS_NODEV | MS_NOEXEC, NULL) && !access("/tmp/um/new/p/1/stat", F_OK), "proc");
		CHECK(!mount("/", "/tmp/um/new/b", NULL, MS_BIND | MS_REC, NULL), "bind of /");
		CHECK(!syscall(SYS_pivot_root, "/tmp/um/new", "/tmp/um/new/old"), "pivot_root");
		CHECK(!chdir("/"), "chdir");
		CHECK(!access("/f", F_OK) && !access("/old/tmp/um/a", F_OK), "the new root");
		CHECK(!umount2("/old", MNT_DETACH), "the old root comes off");
		CHECK(access("/old/tmp", F_OK), "the old root is still there");
		_exit(bad != 0);
	}
	int s = 1;
	waitpid(c, &s, 0);
	bad += s != 0;
}

int main(void)
{
	/* in a table of our own, so that a failure leaves nothing behind */
	if (geteuid() || unshare(CLONE_NEWNS) || mount("none", "/", NULL, MS_REC | MS_PRIVATE, NULL)) { printf("FAIL: root only (errno %d)\n", errno); return 1; }
	mkdir("/tmp/um", 0777);
	CHECK(!mount("tmpfs", "/tmp/um", "tmpfs", 0, "mode=0777"), "tmpfs outside");
	chmod("/tmp/um", 0777);
	mkdir("/tmp/um/new", 0777); chmod("/tmp/um/new", 0777); mkdir("/tmp/um/a", 0755); mkdir("/tmp/um/ro", 0755); mkdir("/tmp/um/out", 0777);
	CHECK(!mount("tmpfs", "/tmp/um/a", "tmpfs", 0, NULL), "a");
	mkdir("/tmp/um/a/h", 0755);
	put("/tmp/um/a/h/secret", "s");
	CHECK(!mount("tmpfs", "/tmp/um/a/h", "tmpfs", 0, NULL), "the cover");
	put("/tmp/um/a/h/cover", "c");
	CHECK(!mount("tmpfs", "/tmp/um/ro", "tmpfs", MS_RDONLY, NULL), "ro");
	for (int covered = 0; covered < 2; covered++) {
		if (covered) CHECK(!mount("/tmp/um/a/h/cover", "/proc/version", NULL, MS_BIND, NULL), "cover a file of /proc");
		int before = lines("/proc/self/mountinfo"), fd = open("/tmp/um/out", O_RDONLY | O_DIRECTORY), out[2], in[2];
		mkdir("/tmp/um/out/dir", 0755);
		chmod("/tmp/um/out/dir", 0777);
		put("/tmp/um/out/file", "f");
		put("/tmp/um/out/other", "f");
		mkdir("/tmp/um/out/full", 0755);
		mkdir("/tmp/um/out/empty", 0755);
		put("/tmp/um/out/full/in", "f");
		int watch = inotify_init1(IN_NONBLOCK), master = open("/dev/ptmx", O_RDWR | O_NOCTTY);
		CHECK(inotify_add_watch(watch, "/tmp/um/out/dir", IN_CREATE | IN_DELETE | IN_DELETE_SELF) > 0, "watch");
		ioctl(master, TIOCGPTN, &outer_tty);
		CHECK(!pipe(out) && !pipe(in), "pipes");
		pid_t c = fork();
		if (!c) {
			bad = 0;
			ready = out[1];
			resume = in[0];
			close(out[0]);
			close(in[1]);
			if (setgroups(0, NULL) || setresgid(1000, 1000, 1000) || setresuid(1000, 1000, 1000)) _exit(1);
			prctl(PR_SET_DUMPABLE, 1);       /* its own /proc files are its again */
			inside(fd, covered);
			fflush(stdout);
			_exit(bad != 0);
		}
		int s = 1;
		char go;
		close(out[1]);
		close(in[0]);
		if (read(out[0], &go, 1) == 1) {
			char ev[512];
			CHECK(read(watch, ev, sizeof ev) == -1 && errno == EAGAIN, "a watch outside hears of names inside");
			CHECK(!unlink("/tmp/um/out/file"), "a file shown inside cannot be removed outside");
			REFUSED(rmdir("/tmp/um/out/full"), ENOTEMPTY, "a full directory is removed");
			put("/tmp/um/out/newer", "n");
			CHECK(!rename("/tmp/um/out/newer", "/tmp/um/out/other"), "a file shown inside cannot be replaced outside");
			CHECK(!rmdir("/tmp/um/out/empty"), "a directory shown inside cannot be removed outside");
			CHECK(!rmdir("/tmp/um/out/dir"), "a directory mounted on inside cannot be removed outside");
			if (write(in[1], &go, 1) != 1) bad++;
		}
		waitpid(c, &s, 0);
		bad += s != 0;
		close(fd); close(out[0]); close(in[1]); close(watch); close(master);
		CHECK(lines("/proc/self/mountinfo") == before, "something of it is seen outside");
	}
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad != 0;
}
