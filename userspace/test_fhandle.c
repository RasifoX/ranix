/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* name_to_handle_at and open_by_handle_at, as Linux: a handle too small is
 * EOVERFLOW with the size it takes; the mount ID is statx's (mountinfo's first
 * column); ext4 gives type 1 in 8 bytes (inode, generation), tmpfs type 1 in 12,
 * cgroup2 type 0xfe in 8 bytes holding the cgroup ID, which is the directory's
 * st_ino; procfs has none (EOPNOTSUPP) unless AT_HANDLE_FID (Linux 6.5+).
 * Opening a handle needs CAP_DAC_READ_SEARCH (EPERM), opens the same file (a
 * directory that openat can start from), a symlink only with O_PATH (ELOOP),
 * and a removed file is ESTALE. systemd calls both at boot.
 * argv[1]: a directory to work in (default /tmp). Last line OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#ifndef STATX_BASIC_STATS       /* newer musl has it in sys/stat.h */
#include <linux/stat.h>
#endif

#ifndef SYS_name_to_handle_at
#define SYS_name_to_handle_at 303
#define SYS_open_by_handle_at 304
#endif
#define AT_HANDLE_FID_ 0x200

struct fh { uint32_t bytes; int32_t type; unsigned char h[128]; };

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL " __VA_ARGS__); printf("\n"); } } while (0)

static int n2h(int dfd, const char *p, struct fh *f, int *mnt, int flags)
{
	return (int)syscall(SYS_name_to_handle_at, dfd, p, f, mnt, flags);
}
static int obh(int mfd, struct fh *f, int flags)
{
	return (int)syscall(SYS_open_by_handle_at, mfd, f, flags);
}

static uint64_t mnt_id_of(const char *p)
{
	/* struct statx by offsets: a C library's can lack stx_mnt_id */
	uint64_t sx[32];
	memset(sx, 0, sizeof(sx));
	if (syscall(SYS_statx, AT_FDCWD, p, 0, 0x1000 /* STATX_MNT_ID */, sx) != 0) return 0;
	return *(uint32_t *)sx & 0x1000 ? sx[0x90 / 8] : 0;
}

static int in_mountinfo(int id)
{
	FILE *m = fopen("/proc/self/mountinfo", "r");
	char line[1024];
	int found = 0;
	while (m && fgets(line, sizeof(line), m)) if (atoi(line) == id) { found = 1; break; }
	if (m) fclose(m);
	return found;
}

/* a handle of path, opened again, is the same file */
static void roundtrip(const char *what, const char *dir, const char *path, int want_bytes)
{
	struct fh f;
	int mnt = -1;
	memset(&f, 0, sizeof(f));
	f.bytes = 0;
	int r = n2h(AT_FDCWD, path, &f, &mnt, 0);
	CHECK(r == -1 && errno == EOVERFLOW && (int)f.bytes == want_bytes,
	      "%s probe r=%d errno=%d bytes=%u want %d", what, r, errno, f.bytes, want_bytes);
	f.bytes = 128;
	r = n2h(AT_FDCWD, path, &f, &mnt, 0);
	CHECK(r == 0 && (int)f.bytes == want_bytes && f.type == 1, "%s handle r=%d errno=%d bytes=%u type=%d",
	      what, r, errno, f.bytes, f.type);
	if (r) return;
	CHECK((uint64_t)mnt == mnt_id_of(path) && in_mountinfo(mnt), "%s mount id %d statx %llu",
	      what, mnt, (unsigned long long)mnt_id_of(path));
	struct stat st;
	stat(path, &st);
	if (want_bytes == 8) {
		uint32_t ino;
		memcpy(&ino, f.h, 4);
		CHECK(ino == st.st_ino, "%s ext4 ino %u st_ino %llu", what, ino, (unsigned long long)st.st_ino);
	} else {
		uint32_t lo;
		memcpy(&lo, f.h + 4, 4);
		CHECK(lo == (uint32_t)st.st_ino, "%s tmpfs ino %u st_ino %llu", what, lo, (unsigned long long)st.st_ino);
	}
	int mfd = open(dir, O_RDONLY | O_DIRECTORY);
	int fd = obh(mfd, &f, O_RDONLY);
	struct stat st2;
	CHECK(fd >= 0 && fstat(fd, &st2) == 0 && st2.st_ino == st.st_ino && st2.st_dev == st.st_dev,
	      "%s open_by_handle_at fd=%d errno=%d", what, fd, errno);
	char b[8] = {0};
	if (fd >= 0) {
		CHECK(read(fd, b, 5) == 5 && !memcmp(b, "hello", 5), "%s read back '%s'", what, b);
		close(fd);
	}
	/* AT_EMPTY_PATH of an open fd gives the same handle */
	int pfd = open(path, O_RDONLY);
	struct fh g;
	memset(&g, 0, sizeof(g));
	g.bytes = 128;
	r = n2h(pfd, "", &g, &mnt, AT_EMPTY_PATH);
	CHECK(r == 0 && g.bytes == f.bytes && !memcmp(g.h, f.h, f.bytes), "%s AT_EMPTY_PATH r=%d errno=%d", what, r, errno);
	close(pfd);
	/* removed: ESTALE */
	unlink(path);
	fd = obh(mfd, &f, O_RDONLY);
	CHECK(fd == -1 && errno == ESTALE, "%s removed file fd=%d errno=%d", what, fd, errno);
	if (fd >= 0) close(fd);
	close(mfd);
}

static void mkfile(const char *p)
{
	int fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0644);
	if (fd >= 0) { write(fd, "hello", 5); close(fd); }
}

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char d[256], file[300], link[300], sub[300], tm[300], tf[320];
	snprintf(d, sizeof(d), "%s/fh_test", dir);
	snprintf(file, sizeof(file), "%s/f", d);
	snprintf(link, sizeof(link), "%s/l", d);
	snprintf(sub, sizeof(sub), "%s/sub", d);
	mkdir(d, 0755);
	mkdir(sub, 0755);
	struct statfs sf;
	statfs(d, &sf);
	int ext = sf.f_type == 0xEF53, tmp = sf.f_type == 0x01021994;
	mkfile(file);
	unlink(link);
	symlink("f", link);

	struct fh f, g;
	int mnt;
	/* flags and sizes */
	memset(&f, 0, sizeof(f));
	f.bytes = 129;
	CHECK(n2h(AT_FDCWD, d, &f, &mnt, 0) == -1 && (errno == EINVAL || errno == EOPNOTSUPP), "129 bytes errno=%d", errno);
	f.bytes = 128;
	CHECK(n2h(AT_FDCWD, d, &f, &mnt, 0x8000) == -1 && errno == EINVAL, "bad flag errno=%d", errno);
	CHECK(n2h(AT_FDCWD, "/nonexistent-fh", &f, &mnt, 0) == -1 && errno == ENOENT, "missing errno=%d", errno);

	if (ext || tmp) {
		int want = ext ? 8 : 12;
		/* a symlink: its own handle, the file's when followed; opened only with O_PATH */
		f.bytes = 128; g.bytes = 128;
		int r1 = n2h(AT_FDCWD, link, &f, &mnt, 0);
		int r2 = n2h(AT_FDCWD, link, &g, &mnt, AT_SYMLINK_FOLLOW);
		struct fh h;
		h.bytes = 128;
		int r3 = n2h(AT_FDCWD, file, &h, &mnt, 0);
		CHECK(r1 == 0 && r2 == 0 && r3 == 0 && memcmp(f.h, h.h, want) && !memcmp(g.h, h.h, want),
		      "symlink handles %d %d %d errno=%d", r1, r2, r3, errno);
		int mfd = open(d, O_RDONLY | O_DIRECTORY);
		int fd = obh(mfd, &f, O_RDONLY);
		CHECK(fd == -1 && errno == ELOOP, "symlink open fd=%d errno=%d", fd, errno);
		if (fd >= 0) close(fd);
		fd = obh(mfd, &f, O_PATH | O_NOFOLLOW);
		struct stat st;
		CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISLNK(st.st_mode), "symlink O_PATH fd=%d errno=%d", fd, errno);
		if (fd >= 0) close(fd);
		/* a directory: opened, a place openat starts from */
		f.bytes = 128;
		CHECK(n2h(AT_FDCWD, d, &f, &mnt, 0) == 0, "dir handle errno=%d", errno);
		fd = obh(mfd, &f, O_RDONLY | O_DIRECTORY);
		int ffd = fd >= 0 ? openat(fd, "f", O_RDONLY) : -1;
		CHECK(fd >= 0 && ffd >= 0, "dir open fd=%d openat=%d errno=%d", fd, ffd, errno);
		if (ffd >= 0) close(ffd);
		if (fd >= 0) close(fd);
		/* a subdirectory, through AT_FDCWD as the mount */
		f.bytes = 128;
		n2h(AT_FDCWD, sub, &f, &mnt, 0);
		char cwd[256];
		getcwd(cwd, sizeof(cwd));
		chdir(d);
		fd = obh(AT_FDCWD, &f, O_RDONLY);
		chdir(cwd);
		struct stat s1, s2;
		stat(sub, &s1);
		CHECK(fd >= 0 && fstat(fd, &s2) == 0 && s1.st_ino == s2.st_ino, "subdir AT_FDCWD fd=%d errno=%d", fd, errno);
		if (fd >= 0) close(fd);
		/* without CAP_DAC_READ_SEARCH: EPERM */
		pid_t pid = fork();
		if (pid == 0) {
			if (setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534)) _exit(2);
			int x = obh(mfd, &h, O_RDONLY);
			_exit(x == -1 && errno == EPERM ? 0 : 1);
		}
		int ws = 0;
		waitpid(pid, &ws, 0);
		CHECK(WIFEXITED(ws) && WEXITSTATUS(ws) == 0, "unprivileged open_by_handle_at status %d", ws);
		/* a handle of a reused-looking inode: same number, other generation */
		if (ext) {
			struct fh x = h;
			uint32_t gen;
			memcpy(&gen, x.h + 4, 4);
			gen ^= 0x5a5a5a5a;
			memcpy(x.h + 4, &gen, 4);
			fd = obh(mfd, &x, O_RDONLY);
			CHECK(fd == -1 && errno == ESTALE, "wrong generation fd=%d errno=%d", fd, errno);
			if (fd >= 0) close(fd);
		}
		close(mfd);
		unlink(link);
		roundtrip(ext ? "ext4" : "tmpfs", d, file, want);
	} else {
		printf("note: %s is neither ext4 nor tmpfs (0x%lx), its part skipped\n", d, (long)sf.f_type);
	}

	/* tmpfs of its own */
	snprintf(tm, sizeof(tm), "%s/tm", d);
	mkdir(tm, 0755);
	if (!tmp && mount("tmpfs", tm, "tmpfs", 0, NULL) == 0) {
		snprintf(tf, sizeof(tf), "%s/x", tm);
		mkfile(tf);
		roundtrip("tmpfs", tm, tf, 12);
		umount(tm);
	}
	rmdir(tm);

	/* procfs: none, unless AT_HANDLE_FID */
	f.bytes = 128;
	CHECK(n2h(AT_FDCWD, "/proc/self/status", &f, &mnt, 0) == -1 && errno == EOPNOTSUPP, "procfs errno=%d", errno);
	struct utsname u;
	uname(&u);
	int maj = 0, min = 0;
	sscanf(u.release, "%d.%d", &maj, &min);
	f.bytes = 128;
	int r = n2h(AT_FDCWD, "/proc/self/status", &f, &mnt, AT_HANDLE_FID_);
	if (maj > 6 || (maj == 6 && min >= 7)) {
		struct stat st;
		stat("/proc/self/status", &st);
		uint64_t ino;
		memcpy(&ino, f.h, 8);
		CHECK(r == 0 && f.type == 0x81 && f.bytes == 12 && ino == st.st_ino, "procfs FID r=%d errno=%d type=%x", r, errno, f.type);
	}

	/* cgroup2: the handle is the cgroup ID, the directory's st_ino */
	const char *cg = "/sys/fs/cgroup";
	char cgm[300];
	int mounted = 0;
	if (statfs(cg, &sf) != 0 || sf.f_type != 0x63677270) {
		snprintf(cgm, sizeof(cgm), "%s/cg", d);
		mkdir(cgm, 0755);
		if (mount("none", cgm, "cgroup2", 0, NULL) == 0) { cg = cgm; mounted = 1; }
		else cg = NULL;
	}
	if (cg) {
		char own[512] = "", path[800];
		FILE *pc = fopen("/proc/self/cgroup", "r");
		char line[512];
		while (pc && fgets(line, sizeof(line), pc))
			if (!strncmp(line, "0::", 3)) { line[strcspn(line, "\n")] = 0; snprintf(own, sizeof(own), "%s", line + 3); }
		if (pc) fclose(pc);
		snprintf(path, sizeof(path), "%s%s", cg, strcmp(own, "/") ? own : "");
		const char *paths[2] = { cg, path };
		for (int i = 0; i < 2; i++) {
			struct stat st;
			f.bytes = 128;
			r = n2h(AT_FDCWD, paths[i], &f, &mnt, 0);
			uint64_t id = 0;
			memcpy(&id, f.h, 8);
			int sr = stat(paths[i], &st);
			CHECK(r == 0 && sr == 0 && f.type == 0xfe && f.bytes == 8 && id == st.st_ino,
			      "cgroup %s r=%d errno=%d type=%x id=%llu st_ino=%llu", paths[i], r, errno, f.type,
			      (unsigned long long)id, (unsigned long long)st.st_ino);
			int mfd = open(cg, O_RDONLY | O_DIRECTORY);
			int fd = obh(mfd, &f, O_RDONLY | O_DIRECTORY);
			struct stat s2;
			CHECK(fd >= 0 && fstat(fd, &s2) == 0 && s2.st_ino == st.st_ino, "cgroup open %s fd=%d errno=%d", paths[i], fd, errno);
			if (fd >= 0) close(fd);
			uint64_t none = 0x7ffffff0ULL;
			memcpy(f.h, &none, 8);
			fd = obh(mfd, &f, O_RDONLY | O_DIRECTORY);
			CHECK(fd == -1 && errno == ESTALE, "cgroup unknown id fd=%d errno=%d", fd, errno);
			if (fd >= 0) close(fd);
			close(mfd);
		}
		/* a cgroup of our own (only where the test mounted cgroup2 itself, so
		 * never on a host whose cgroups are in use): its own ID, ESTALE once gone */
		char child[340];
		snprintf(child, sizeof(child), "%s/fh_child", cg);
		if (mounted && mkdir(child, 0755) == 0) {
			struct stat st;
			f.bytes = 128;
			r = n2h(AT_FDCWD, child, &f, &mnt, 0);
			uint64_t id = 0;
			memcpy(&id, f.h, 8);
			stat(child, &st);
			CHECK(r == 0 && id == st.st_ino && id > 1, "child cgroup r=%d id=%llu st_ino=%llu", r,
			      (unsigned long long)id, (unsigned long long)st.st_ino);
			int mfd = open(cg, O_RDONLY | O_DIRECTORY);
			int fd = obh(mfd, &f, O_RDONLY | O_DIRECTORY);
			struct stat s2;
			CHECK(fd >= 0 && fstat(fd, &s2) == 0 && s2.st_ino == st.st_ino, "child cgroup open fd=%d errno=%d", fd, errno);
			if (fd >= 0) close(fd);
			rmdir(child);
			fd = obh(mfd, &f, O_RDONLY | O_DIRECTORY);
			CHECK(fd == -1 && errno == ESTALE, "removed cgroup fd=%d errno=%d", fd, errno);
			if (fd >= 0) close(fd);
			close(mfd);
		}
		if (mounted) umount(cgm);
		if (mounted) rmdir(cgm);
	} else {
		printf("note: no cgroup2 to try\n");
	}

	unlink(file);
	rmdir(sub);
	rmdir(d);
	if (fails) printf("FAIL %d\n", fails);
	else printf("OK\n");
	return 0;
}
