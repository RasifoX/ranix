/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2 */
/* How a path ends counts: "file/" is no file, "link/" is what the link names even
 * for a call that takes a link as it is, "new/" can only become a directory, and
 * "." and ".." are never made, removed or renamed. Every call that takes a path,
 * with every ending, against what Linux 6.1 answers. acct("file/") and most of the
 * calls that look a file up said yes on Ranix. Root. Usage: test_pathend [-p] DIR...
 * (-p prints the table of the system it runs on). FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/swap.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#ifndef SYS_open_tree
#define SYS_open_tree 428
#define SYS_move_mount 429
#endif

/* f a file, d an empty directory, l a link to d, k a link to f, n a link to
 * nothing, x nothing; o and p a file and a directory to link and rename */
static const char *const ending[] = { "f/", "d/", "l/", "k/", "n/", "x/", "f/.", "d/.", "d/..", "x/.", "d//", "l/.", "x/y/" };
enum { ENDS = sizeof ending / sizeof *ending };

static int home = -1;   /* the test directory */
static char dir[256], other[256];   /* the test directory by its path; one outside it to mount on */
static char before[80] = "nothing";   /* the call that ran last */

static void fresh(void)
{
	while (umount2(dir, MNT_DETACH) == 0) ;   /* the call on "d/.." mounted here */
	while (umount2(other, MNT_DETACH) == 0) ;
	static const char *const name[] = { "f", "k", "l", "n", "x", "o", "q", "d", "p" };
	for (unsigned i = 0; i < sizeof name / sizeof *name; i++) {
		while (umount2(name[i], MNT_DETACH) == 0) ;
		if (unlink(name[i])) rmdir(name[i]);
	}
	int a = open("f", O_CREAT | O_WRONLY, 0755), b = open("o", O_CREAT | O_WRONLY, 0755);
	if (a < 0 || b < 0 || mkdir("d", 0755) || mkdir("p", 0755) || symlink("d", "l") || symlink("f", "k") || symlink("nowhere", "n")) {
		printf("FAIL: making the files again after %s: %s\n", before, strerror(errno));
		exit(1);
	}
	close(a);
	close(b);
}

static long fd_ok(long fd) { if (fd >= 0) close((int)fd); return fd < 0 ? -1 : 0; }

static struct stat st;
static struct statfs sf;
static struct statx sx;
static char buf[4096];
static long c_stat(const char *p) { return stat(p, &st); }
static long c_lstat(const char *p) { return lstat(p, &st); }
static long c_statx(const char *p) { return statx(AT_FDCWD, p, AT_SYMLINK_NOFOLLOW, STATX_ALL, &sx); }
static long c_statfs(const char *p) { return statfs(p, &sf); }
static long c_access(const char *p) { return access(p, F_OK); }
static long c_faccessat2(const char *p) { return syscall(SYS_faccessat2, AT_FDCWD, p, F_OK, AT_SYMLINK_NOFOLLOW); }
static long c_open(const char *p) { return fd_ok(open(p, O_RDONLY)); }
static long c_nofollow(const char *p) { return fd_ok(open(p, O_RDONLY | O_NOFOLLOW)); }
static long c_opath(const char *p) { return fd_ok(open(p, O_PATH | O_NOFOLLOW)); }
static long c_creat(const char *p) { return fd_ok(open(p, O_RDWR | O_CREAT, 0644)); }
static long c_excl(const char *p) { return fd_ok(open(p, O_RDWR | O_CREAT | O_EXCL, 0644)); }
static long c_tmpfile(const char *p) { return fd_ok(open(p, O_RDWR | O_TMPFILE, 0644)); }
static long c_truncate(const char *p) { return truncate(p, 0); }
static long c_chmod(const char *p) { return chmod(p, 0755); }
static long c_chown(const char *p) { return chown(p, 0, 0); }
static long c_lchown(const char *p) { return lchown(p, 0, 0); }
static long c_utimens(const char *p) { return utimensat(AT_FDCWD, p, NULL, 0); }
static long c_lutimens(const char *p) { return utimensat(AT_FDCWD, p, NULL, AT_SYMLINK_NOFOLLOW); }
static long c_utimes(const char *p) { return utimes(p, NULL); }
static long c_getxattr(const char *p) { return listxattr(p, buf, sizeof buf) < 0 ? -1 : 0; }
static long c_lgetxattr(const char *p) { return llistxattr(p, buf, sizeof buf) < 0 ? -1 : 0; }
static long c_lsetxattr(const char *p) { return lsetxattr(p, "trusted.pe", "1", 1, 0); }
static long c_readlink(const char *p) { return readlink(p, buf, sizeof buf) < 0 ? -1 : 0; }
static long c_chdir(const char *p) { long r = chdir(p); int e = errno; if (fchdir(home)) exit(2); errno = e; return r; }
static long c_handle(const char *p)
{
	struct { struct file_handle h; char room[128]; } b = { .h.handle_bytes = 128 };
	int id;
	long r = name_to_handle_at(AT_FDCWD, p, &b.h, &id, 0);
	return r < 0 && errno == EOPNOTSUPP ? 0 : r;   /* found, on a filesystem without handles */
}
static long watch(const char *p, unsigned how)
{
	int i = inotify_init1(0);
	long r = inotify_add_watch(i, p, IN_ALL_EVENTS | how) < 0 ? -1 : 0;
	int e = errno;
	close(i);
	errno = e;
	return r;
}
static long c_watch(const char *p) { return watch(p, 0); }
static long c_lwatch(const char *p) { return watch(p, IN_DONT_FOLLOW); }
static long c_mkdir(const char *p) { return mkdir(p, 0755); }
static long c_mkfifo(const char *p) { return mknod(p, S_IFIFO | 0644, 0); }
static long c_mkreg(const char *p) { return mknod(p, S_IFREG | 0644, 0); }
static long c_symlink(const char *p) { return symlink("o", p); }
static long c_link_from(const char *p) { return link(p, "q"); }
static long c_link_follow(const char *p) { return linkat(AT_FDCWD, p, AT_FDCWD, "q", AT_SYMLINK_FOLLOW); }
static long c_link_to(const char *p) { return link("o", p); }
static long c_unlink(const char *p) { return unlink(p); }
static long c_rmdir(const char *p) { return rmdir(p); }
static long c_rename_from(const char *p) { return rename(p, "q"); }
static long c_rename_to(const char *p) { return rename("o", p); }
static long c_rename_dir_to(const char *p) { return rename("p", p); }
static long c_noreplace_to(const char *p) { return syscall(SYS_renameat2, AT_FDCWD, "o", AT_FDCWD, p, 1); }
static long c_noreplace_dir_to(const char *p) { return syscall(SYS_renameat2, AT_FDCWD, "p", AT_FDCWD, p, 1); }
static long c_exchange(const char *p) { return syscall(SYS_renameat2, AT_FDCWD, "o", AT_FDCWD, p, 2); }
static long c_exchange_from(const char *p) { return syscall(SYS_renameat2, AT_FDCWD, p, AT_FDCWD, "o", 2); }
static long c_execve(const char *p) { char *no[] = { NULL }; return execve(p, no, no); }
static long c_acct(const char *p) { return syscall(SYS_acct, p); }
static long c_swapon(const char *p) { return swapon(p, 0); }
static long c_swapoff(const char *p) { return swapoff(p); }
static long c_mount_on(const char *p) { return mount("p", p, NULL, MS_BIND, NULL); }
static long c_mount_from(const char *p) { return mount(p, other, NULL, MS_BIND, NULL); }
static long c_umount(const char *p) { return umount2(p, 0); }
static long c_lumount(const char *p) { return umount2(p, 8 /* UMOUNT_NOFOLLOW */); }
static long c_open_tree(const char *p) { return fd_ok(syscall(SYS_open_tree, AT_FDCWD, p, AT_SYMLINK_NOFOLLOW)); }
static long c_quotactl(const char *p) { return syscall(SYS_quotactl, 0x80000700 /* Q_GETFMT */, p, 0, buf); }
static long sock(const char *p, int (*f)(int, const struct sockaddr *, socklen_t))
{
	struct sockaddr_un a = { .sun_family = AF_UNIX };
	strncpy(a.sun_path, p, sizeof a.sun_path - 1);
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	long r = f(s, (struct sockaddr *)&a, sizeof a);
	int e = errno;
	close(s);
	errno = e;
	return r;
}
static long c_bind(const char *p) { return sock(p, bind); }
static long c_connect(const char *p) { return sock(p, connect); }
static long c_chroot(const char *p)
{
	int s;
	pid_t c = fork();
	if (!c) _exit(chroot(p) ? errno : 0);
	if (waitpid(c, &s, 0) != c) return -1;
	errno = WEXITSTATUS(s);
	return errno ? -1 : 0;
}

/* the answers of Linux 6.1, one letter for each ending; root: for "/", where the
 * call can only fail (rename's answer there depends on what "/" is mounted from) */
static const struct { const char *name; long (*fn)(const char *); const char *want; char root; } call[] = {
	{ "stat", c_stat, "D00DnnD00n00n", 0 },
	{ "lstat", c_lstat, "D00DnnD00n00n", 0 },
	{ "statx nofollow", c_statx, "D00DnnD00n00n", 0 },
	{ "statfs", c_statfs, "D00DnnD00n00n", 0 },
	{ "access", c_access, "D00DnnD00n00n", 0 },
	{ "faccessat2 nofollow", c_faccessat2, "D00DnnD00n00n", 0 },
	{ "open", c_open, "D00DnnD00n00n", 0 },
	{ "open nofollow", c_nofollow, "D00DnnD00n00n", 0 },
	{ "open O_PATH nofollow", c_opath, "D00DnnD00n00n", 0 },
	{ "open O_CREAT", c_creat, "IIIIIIDIInIIn", 0 },
	{ "open O_EXCL", c_excl, "IIIIIIDXXnIXn", 0 },
	{ "open O_TMPFILE", c_tmpfile, "D00DnnD00n00n", 0 },
	{ "truncate", c_truncate, "DIIDnnDIInIIn", 0 },
	{ "chmod", c_chmod, "D00DnnD00n00n", 0 },
	{ "chown", c_chown, "D00DnnD00n00n", 0 },
	{ "lchown", c_lchown, "D00DnnD00n00n", 0 },
	{ "utimensat", c_utimens, "D00DnnD00n00n", 0 },
	{ "utimensat nofollow", c_lutimens, "D00DnnD00n00n", 0 },
	{ "utimes", c_utimes, "D00DnnD00n00n", 0 },
	{ "listxattr", c_getxattr, "D00DnnD00n00n", 0 },
	{ "llistxattr", c_lgetxattr, "D00DnnD00n00n", 0 },
	{ "lsetxattr", c_lsetxattr, "D00DnnD00n00n", 0 },
	{ "readlink", c_readlink, "DVVDnnDVVnVVn", 0 },
	{ "chdir", c_chdir, "D00DnnD00n00n", 0 },
	{ "chroot", c_chroot, "D00DnnD00n00n", 0 },
	{ "name_to_handle_at", c_handle, "D00DnnD00n00n", 0 },
	{ "inotify", c_watch, "D00DnnD00n00n", 0 },
	{ "inotify nofollow", c_lwatch, "D00DnnD00n00n", 0 },
	{ "mkdir", c_mkdir, "XXXXX0DXXnXXn", 'X' },
	{ "mkfifo", c_mkfifo, "XXXXXnDXXnXXn", 'X' },
	{ "mknod a file", c_mkreg, "XXXXXnDXXnXXn", 'X' },
	{ "symlink", c_symlink, "XXXXXnDXXnXXn", 'X' },
	{ "link from", c_link_from, "DPPDnnDPPnPPn", 0 },
	{ "link from, follow", c_link_follow, "DPPDnnDPPnPPn", 0 },
	{ "link to", c_link_to, "XXXXXnDXXnXXn", 'X' },
	{ "unlink", c_unlink, "DIDDDnDIInIIn", 'I' },
	{ "rmdir", c_rmdir, "D0DDDnDVEn0Vn", 'B' },
	{ "rename from", c_rename_from, "D0DDDnDBBn0Bn", 0 },
	{ "rename a file to", c_rename_to, "DDDDDDDBBnDBn", 0 },
	{ "rename a directory to", c_rename_dir_to, "D0DDD0DBBn0Bn", 0 },
	{ "noreplace a file to", c_noreplace_to, "XXXXXDDXXnXXn", 0 },
	{ "noreplace a directory to", c_noreplace_dir_to, "XXXXX0DXXnXXn", 0 },
	{ "exchange with", c_exchange, "D0DDDnDBBn0Bn", 0 },
	{ "exchange from", c_exchange_from, "D0DDDnDBBn0Bn", 0 },
	{ "execve", c_execve, "DAADnnDAAnAAn", 0 },
	{ "acct", c_acct, "DIIDnnDIInIIn", 0 },
	{ "swapon", c_swapon, "DIIDnnDIInIIn", 0 },
	{ "swapoff", c_swapoff, "DIIDnnDIInIIn", 0 },
	{ "mount on", c_mount_on, "D00DnnD00n00n", 0 },
	{ "mount from", c_mount_from, "D00DnnD00n00n", 0 },
	{ "umount", c_umount, "DVVDnnDVVnVVn", 0 },
	{ "umount nofollow", c_lumount, "DVVDnnDVVnVVn", 0 },
	{ "open_tree", c_open_tree, "D00DnnD00n00n", 0 },
	{ "quotactl", c_quotactl, "DTTDnnDTTnTTn", 0 },
	{ "bind", c_bind, "UUUUUnDUUnUUn", 0 },
	{ "connect", c_connect, "DRRDnnDRRnRRn", 0 },
};

/* an answer as a letter; '?' and errno printed for one without */
static char letter(long r)
{
	static const struct { int e; char c; } to[] = {
		{ ENOTDIR, 'D' }, { ENOENT, 'n' }, { EISDIR, 'I' }, { EEXIST, 'X' }, { EBUSY, 'B' }, { EPERM, 'P' },
		{ EINVAL, 'V' }, { ELOOP, 'L' }, { EACCES, 'A' }, { ENOTBLK, 'T' }, { ENOTEMPTY, 'E' }, { EADDRINUSE, 'U' },
		{ ECONNREFUSED, 'R' }, { EOPNOTSUPP, 'O' }, { ENODEV, 'Y' }, { EXDEV, 'Z' }, { ENOSYS, 'S' },
	};
	if (r >= 0) return '0';
	for (unsigned i = 0; i < sizeof to / sizeof *to; i++) if (to[i].e == errno) return to[i].c;
	fprintf(stderr, "errno %d (%s)\n", errno, strerror(errno));
	return '?';
}

int main(int argc, char **argv)
{
	int bad = 0, print = argc > 1 && !strcmp(argv[1], "-p");
	int top = open("/", O_PATH);
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { perror("FAIL: a mount namespace"); return 1; }
	for (int a = 1 + print; a < argc; a++) {
		snprintf(dir, sizeof dir, "%s/pathend.XXXXXX", argv[a]);
		snprintf(other, sizeof other, "%s/pathendm.XXXXXX", argv[a]);
		if (fchdir(top) || !mkdtemp(dir) || !mkdtemp(other) || chdir(dir) || (home = open(".", O_PATH)) < 0) { perror("FAIL: test directory"); return 1; }
		for (unsigned c = 0; c < sizeof call / sizeof *call; c++) {
			char got[ENDS + 1] = "";
			for (int e = 0; e < ENDS; e++) {
				fresh();
				errno = 0;
				got[e] = letter(call[c].fn(ending[e]));
				snprintf(before, sizeof before, "%s of %s", call[c].name, ending[e]);
			}
			char root = 0;
			if (call[c].root) {
				fresh();
				errno = 0;
				root = letter(call[c].fn("/"));
			}
			if (print) printf("\t{ \"%s\", \"%s\", '%c' },\n", call[c].name, got, root ? root : ' ');
			else if ((strcmp(got, call[c].want) || root != call[c].root) && ++bad <= 60) {
				printf("FAIL: %s in %s:", call[c].name, argv[a]);
				for (int e = 0; e < ENDS; e++) if (got[e] != call[c].want[e]) printf(" %s %c want %c", ending[e], got[e], call[c].want[e]);
				if (root != call[c].root) printf(" / %c want %c", root, call[c].root);
				putchar('\n');
			}
		}
		fresh();
		static const char *const left[] = { "f", "k", "l", "n", "o" };
		for (int i = 0; i < 5; i++) unlink(left[i]);
		if (rmdir("d") || rmdir("p") || fchdir(top) || rmdir(dir) || rmdir(other)) { perror("FAIL: the test directory stays"); bad++; }
		close(home);
	}
	puts(bad ? "FAIL" : "OK");
	return bad != 0;
}
