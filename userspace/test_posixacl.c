/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2 */
/* POSIX ACLs (acl(5)), which every filesystem here refused with EOPNOTSUPP:
 *   - files and directories with random ACLs, asked for by tasks of random users
 *     and groups through open, access and a walk; the answers are those of the
 *     model below, written from acl(5);
 *   - what setxattr takes and refuses, the mode that goes with an ACL, chmod;
 *   - a directory's default ACL, which stands in for the umask;
 *   - a socket file, and ids seen from a user namespace.
 * With DEVICE the filesystem is mounted again before the files are asked for.
 * Root. Usage: test_posixacl DIR [DEVICE FSTYPE]. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <unistd.h>

#define ACCESS  "system.posix_acl_access"
#define DEFAULT "system.posix_acl_default"
enum { UOBJ = 1, USER = 2, GOBJ = 4, GROUP = 8, MASK = 16, OTHER = 32 };
#define NOID 0xffffffffu

typedef struct { uint16_t tag, perm; uint32_t id; } ent_t;
typedef struct { uint32_t ver; ent_t e[12]; int n; } acl_t;
typedef struct { uid_t uid; gid_t gid; int ng; gid_t g[3]; } who_t;

static int bad;
static uint32_t rs = 2463534242u;
static uint32_t rnd(uint32_t n) { rs ^= rs << 13; rs ^= rs >> 17; rs ^= rs << 5; return rs % n; }

#define CHECK(c, ...) do { if (!(c) && bad < 25) { int e_ = errno; bad++; printf("FAIL: " __VA_ARGS__); printf(" (%s)\n", strerror(e_)); } } while (0)
/* a call that must fail with one errno */
#define REFUSED(call, want, ...) do { errno = 0; long r_ = (call); CHECK(r_ == -1 && errno == (want), __VA_ARGS__); } while (0)

static void add(acl_t *a, int tag, int perm, uint32_t id) { a->ver = 2; a->e[a->n++] = (ent_t){ (uint16_t)tag, (uint16_t)perm, id }; }
static int put(const char *p, const char *name, const acl_t *a) { return setxattr(p, name, a, 4 + 8 * (size_t)a->n, 0); }
static int same(const char *p, const char *name, const acl_t *a)
{
	acl_t b;
	memset(&b, 0, sizeof b);
	ssize_t n = getxattr(p, name, &b, 4 + sizeof b.e);
	return n == 4 + 8 * a->n && !memcmp(&b, a, (size_t)n);
}
static mode_t mode_of(const char *p) { struct stat st; return lstat(p, &st) ? 0177777 : st.st_mode & 07777; }

static void random_acl(acl_t *a)
{
	memset(a, 0, sizeof *a);
	int nu = (int)rnd(4), ng = (int)rnd(4);
	add(a, UOBJ, (int)rnd(8), NOID);
	for (int i = 0; i < nu; i++) add(a, USER, (int)rnd(8), 1000 + (uint32_t)i + rnd(2) * 10);
	add(a, GOBJ, (int)rnd(8), NOID);
	for (int i = 0; i < ng; i++) add(a, GROUP, (int)rnd(8), 2000 + (uint32_t)i + rnd(2) * 10);
	if (nu || ng || rnd(3) == 0) add(a, MASK, rnd(8) ? (int)rnd(8) | (rnd(2) ? 7 : 0) : 0, NOID);
	add(a, OTHER, (int)rnd(8), NOID);
}

/* acl(5), ACCESS CHECK ALGORITHM, step by step; as on Linux a mask with nothing in
 * it is no ACL: the class bits of the mode decide */
static int model(const acl_t *a, uid_t fu, gid_t fg, const who_t *w, int want)
{
	int mask = -1, uobj = 0, gobj = 0, other = 0;
	for (int i = 0; i < a->n; i++) {
		if (a->e[i].tag == UOBJ) uobj = a->e[i].perm;
		if (a->e[i].tag == GOBJ) gobj = a->e[i].perm;
		if (a->e[i].tag == MASK) mask = a->e[i].perm;
		if (a->e[i].tag == OTHER) other = a->e[i].perm;
	}
	int in_fg = w->gid == fg;
	for (int k = 0; k < w->ng; k++) in_fg |= w->g[k] == fg;
	if (w->uid == fu) return (uobj & want) == want;
	if ((mask >= 0 ? mask : gobj) == 0) return in_fg ? want == 0 : (other & want) == want;
	if (mask < 0) mask = 7;
	for (int i = 0; i < a->n; i++)
		if (a->e[i].tag == USER && a->e[i].id == w->uid) return (a->e[i].perm & mask & want) == want;
	int member = 0;
	for (int i = 0; i < a->n; i++) {
		int in = 0;
		if (a->e[i].tag == GOBJ) in = in_fg;
		if (a->e[i].tag == GROUP) {
			in = a->e[i].id == w->gid;
			for (int k = 0; k < w->ng; k++) in |= a->e[i].id == w->g[k];
		}
		if (!in) continue;
		member = 1;
		if ((a->e[i].perm & mask & want) == want) return 1;
	}
	return member ? 0 : (other & want) == want;
}

static int become(const who_t *w)
{
	return setgroups((size_t)w->ng, w->g) || setresgid(w->gid, w->gid, w->gid) || setresuid(w->uid, w->uid, w->uid);
}

#define FILES 60
static acl_t acls[FILES];
static uid_t fuid[FILES];
static gid_t fgid[FILES];

static void make_random(void)
{
	char p[32];
	for (int i = 0; i < FILES; i++) {
		int dir = i % 3 == 2;
		snprintf(p, sizeof p, "r%02d", i);
		if (dir) { CHECK(!mkdir(p, 0700), "mkdir %s", p); }
		else close(open(p, O_CREAT | O_WRONLY | O_EXCL, 0700));
		if (dir) { snprintf(p, sizeof p, "r%02d/in", i); close(open(p, O_CREAT | O_WRONLY, 0666)); snprintf(p, sizeof p, "r%02d", i); }
		random_acl(&acls[i]);
		fuid[i] = 1000 + rnd(3);
		fgid[i] = 2000 + rnd(3);
		CHECK(!chown(p, fuid[i], fgid[i]) && !put(p, ACCESS, &acls[i]), "set the ACL of %s", p);
		int full = 0;
		for (int k = 0; k < acls[i].n; k++) full |= acls[i].e[k].tag & (USER | GROUP | MASK);
		if (full) CHECK(same(p, ACCESS, &acls[i]), "%s: the ACL reads back", p);
		else REFUSED(getxattr(p, ACCESS, NULL, 0), ENODATA, "%s: three entries are only a mode", p);
	}
}

static void ask_random(void)
{
	for (int t = 0; t < 16; t++) {
		who_t w = { .uid = t % 4 == 3 ? 1010 + rnd(3) : 1000 + rnd(4), .gid = 2000 + rnd(4) + rnd(2) * 10, .ng = (int)rnd(4) };
		for (int k = 0; k < w.ng; k++) w.g[k] = 2000 + rnd(4) + rnd(2) * 10;
		fflush(stdout);
		pid_t c = fork();
		if (!c) {
			bad = 0;
			if (become(&w)) { printf("FAIL: become %u\n", w.uid); fflush(stdout); _exit(1); }
			for (int i = 0; i < FILES; i++) {
				char p[32];
				snprintf(p, sizeof p, "r%02d", i);
				for (int want = 1; want < 8; want++) {
					int m = model(&acls[i], fuid[i], fgid[i], &w, want);
					CHECK((access(p, want) == 0) == m, "access(%s, %d) as %u:%u, the model says %d", p, want, w.uid, w.gid, m);
					CHECK((faccessat(AT_FDCWD, p, want, AT_EACCESS) == 0) == m, "faccessat(%s, %d) as %u, model %d", p, want, w.uid, m);
				}
				if (i % 3 == 2) {
					int m = model(&acls[i], fuid[i], fgid[i], &w, 1);
					struct stat st;
					strcat(p, "/in");
					errno = 0;
					int r = stat(p, &st);
					CHECK(m ? r == 0 : r == -1 && errno == EACCES, "a walk through %s as %u, model %d", p, w.uid, m);
					continue;
				}
				static const int how[3] = { O_RDONLY, O_WRONLY, O_RDWR }, need[3] = { 4, 2, 6 };
				for (int k = 0; k < 3; k++) {
					int m = model(&acls[i], fuid[i], fgid[i], &w, need[k]);
					errno = 0;
					int fd = open(p, how[k]);
					CHECK(m ? fd >= 0 : fd == -1 && errno == EACCES, "open(%s, %d) as %u:%u, model %d", p, how[k], w.uid, w.gid, m);
					if (fd >= 0) close(fd);
				}
			}
			fflush(stdout);
			_exit(bad != 0);
		}
		int st;
		waitpid(c, &st, 0);
		if (st) bad++;
	}
}

static void rules(void)
{
	acl_t a = { 0 }, b, m = { 0 };
	char names[256];
	struct stat st;
	add(&a, UOBJ, 6, NOID); add(&a, USER, 7, 1001); add(&a, GOBJ, 4, NOID); add(&a, MASK, 6, NOID); add(&a, OTHER, 0, NOID);
	close(open("f", O_CREAT | O_WRONLY | O_EXCL, 0644));
	REFUSED(getxattr("f", ACCESS, NULL, 0), ENODATA, "no ACL yet");
	REFUSED(getxattr("f", DEFAULT, NULL, 0), ENODATA, "nor a default one");
	CHECK(!put("f", ACCESS, &a) && same("f", ACCESS, &a), "set one");
	CHECK(mode_of("f") == 0660, "the mode's group class is the mask: %o", mode_of("f"));
	ssize_t n = listxattr("f", names, sizeof names);
	CHECK(n > 0 && memmem(names, (size_t)n, ACCESS, sizeof ACCESS), "it is listed");
	CHECK(!chmod("f", 0751), "chmod");
	b = a; b.e[0].perm = 7; b.e[3].perm = 5; b.e[4].perm = 1;
	CHECK(same("f", ACCESS, &b) && mode_of("f") == 0751, "chmod: owner, mask and other follow, the group stays");
	CHECK(!link("f", "f2") && same("f2", ACCESS, &b) && !rename("f2", "f3") && same("f3", ACCESS, &b), "by another name");
	CHECK(!removexattr("f", ACCESS) && mode_of("f3") == 0751, "remove it, the mode stays");
	REFUSED(getxattr("f3", ACCESS, NULL, 0), ENODATA, "gone");
	CHECK(!removexattr("f", ACCESS), "to remove none is no error");
	add(&m, UOBJ, 6, NOID); add(&m, GOBJ, 4, NOID); add(&m, OTHER, 4, NOID);
	CHECK(!put("f", ACCESS, &m) && mode_of("f") == 0644, "three entries set the mode");

	b = a; b.ver = 1;
	REFUSED(put("f", ACCESS, &b), EOPNOTSUPP, "version 1");
	b = a; b.n = 4;
	REFUSED(put("f", ACCESS, &b), EINVAL, "no other entry");
	b = a; b.e[3] = b.e[4]; b.n = 4;
	REFUSED(put("f", ACCESS, &b), EINVAL, "a name without a mask");
	b = a; b.e[1].perm = 9;
	REFUSED(put("f", ACCESS, &b), EINVAL, "a permission that is none");
	b = a; b.e[1].tag = 3;
	REFUSED(put("f", ACCESS, &b), EINVAL, "a tag that is none");
	b = a; b.e[0] = a.e[1]; b.e[1] = a.e[0];
	REFUSED(put("f", ACCESS, &b), EINVAL, "out of order");
	REFUSED(setxattr("f", ACCESS, &a, 4 + 8 * 5 - 2, 0), EINVAL, "a torn one");
	REFUSED(put("f", DEFAULT, &a), EACCES, "a default ACL on a file");
	CHECK(!symlink("f", "l"), "symlink");
	REFUSED(lgetxattr("l", ACCESS, NULL, 0), EOPNOTSUPP, "a link has none");
	CHECK(!stat("f", &st) && st.st_mode == 0100644, "nothing has changed: %o", st.st_mode);

	/* only the owner */
	CHECK(!chown("f", 1000, 2000) && !put("f", ACCESS, &a), "set");
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		who_t w = { .uid = 1001, .gid = 2009 };   /* named in it, still not the owner */
		bad = 0;
		CHECK(!become(&w), "become");
		REFUSED(put("f", ACCESS, &a), EPERM, "set another's");
		REFUSED(removexattr("f", ACCESS), EPERM, "remove another's");
		CHECK(same("f", ACCESS, &a), "anyone may read it");
		fflush(stdout);
		_exit(bad != 0);
	}
	int ws;
	waitpid(c, &ws, 0);
	if (ws) bad++;
	/* the owner outside the file's group loses S_ISGID with it, as with chmod */
	CHECK(!chmod("f", 02770), "chmod g+s");
	c = fork();
	if (!c) {
		who_t w = { .uid = 1000, .gid = 2009 };
		_exit(become(&w) || put("f", ACCESS, &a));
	}
	waitpid(c, &ws, 0);
	CHECK(!ws && mode_of("f") == 0660, "S_ISGID goes: %o", mode_of("f"));
}

static void inherit(void)
{
	acl_t d = { 0 }, f, none = { .ver = 2 };
	add(&d, UOBJ, 7, NOID); add(&d, USER, 7, 1001); add(&d, GOBJ, 5, NOID); add(&d, GROUP, 6, 2001); add(&d, MASK, 7, NOID); add(&d, OTHER, 5, NOID);
	umask(077);
	CHECK(!mkdir("d", 0755) && mode_of("d") == 0700, "the umask without a default ACL");
	CHECK(!put("d", DEFAULT, &d) && same("d", DEFAULT, &d) && mode_of("d") == 0700, "a default ACL leaves the mode");
	close(open("d/f", O_CREAT | O_WRONLY, 0666));
	f = d; f.e[0].perm = 6; f.e[4].perm = 6; f.e[5].perm = 4;
	CHECK(mode_of("d/f") == 0664 && same("d/f", ACCESS, &f), "a new file: no umask, %o", mode_of("d/f"));
	REFUSED(getxattr("d/f", DEFAULT, NULL, 0), ENODATA, "no default ACL on it");
	CHECK(!mkdir("d/s", 0750), "mkdir");
	f = d; f.e[4].perm = 5; f.e[5].perm = 0;
	CHECK(mode_of("d/s") == 0750 && same("d/s", ACCESS, &f) && same("d/s", DEFAULT, &d), "a new directory: %o", mode_of("d/s"));
	CHECK(!mkfifo("d/s/p", 0606), "mkfifo two levels down");
	f = d; f.e[0].perm = 6; f.e[4].perm = 0; f.e[5].perm = 4;
	CHECK(mode_of("d/s/p") == 0604 && same("d/s/p", ACCESS, &f), "a new fifo: %o", mode_of("d/s/p"));
	CHECK(!mknod("d/n", S_IFREG | 0600, 0) && mode_of("d/n") == 0600, "mknod: %o", mode_of("d/n"));
	CHECK(!symlink("x", "d/l"), "symlink");
	REFUSED(lgetxattr("d/l", ACCESS, NULL, 0), EOPNOTSUPP, "a new link has none");
	int t = open("d", O_TMPFILE | O_RDWR, 0640);
	char fdp[40];
	snprintf(fdp, sizeof fdp, "/proc/self/fd/%d", t);
	CHECK(t >= 0 && !linkat(AT_FDCWD, fdp, AT_FDCWD, "d/t", AT_SYMLINK_FOLLOW), "O_TMPFILE");
	CHECK(mode_of("d/t") == 0640, "its mode: %o", mode_of("d/t"));
	/* three entries: every file gets a mode by it, none an ACL */
	acl_t m = { 0 };
	add(&m, UOBJ, 6, NOID); add(&m, GOBJ, 6, NOID); add(&m, OTHER, 4, NOID);
	CHECK(!put("d", DEFAULT, &m) && same("d", DEFAULT, &m), "a default ACL of three entries is kept");
	close(open("d/g", O_CREAT | O_WRONLY, 0777));
	CHECK(mode_of("d/g") == 0664, "a file by it: %o", mode_of("d/g"));
	REFUSED(getxattr("d/g", ACCESS, NULL, 0), ENODATA, "without an ACL");
	CHECK(!put("d", DEFAULT, &none), "an ACL with no entries takes it away");
	REFUSED(getxattr("d", DEFAULT, NULL, 0), ENODATA, "gone");
	close(open("d/h", O_CREAT | O_WRONLY, 0666));
	CHECK(mode_of("d/h") == 0600, "the umask again: %o", mode_of("d/h"));
	umask(022);
}

static void sock_and_ns(void)
{
	acl_t a = { 0 }, b;
	struct sockaddr_un su = { .sun_family = AF_UNIX, .sun_path = "sock" };
	int s = socket(AF_UNIX, SOCK_STREAM, 0), ws;
	CHECK(!bind(s, (struct sockaddr *)&su, sizeof su) && !listen(s, 8), "a socket");
	add(&a, UOBJ, 6, NOID); add(&a, USER, 6, 1001); add(&a, USER, 4, 1002); add(&a, GOBJ, 0, NOID); add(&a, MASK, 6, NOID); add(&a, OTHER, 0, NOID);
	CHECK(!chmod("sock", 0600) && !put("sock", ACCESS, &a), "its ACL");
	for (uid_t u = 1001; u < 1004; u++) {
		pid_t c = fork();
		if (!c) {
			who_t w = { .uid = u, .gid = 2009 };
			int k = socket(AF_UNIX, SOCK_STREAM, 0);
			if (become(&w)) _exit(9);
			_exit(connect(k, (struct sockaddr *)&su, sizeof su) ? errno : 0);
		}
		waitpid(c, &ws, 0);
		CHECK(WEXITSTATUS(ws) == (u == 1001 ? 0 : EACCES), "connect as %u: %s", u, strerror(WEXITSTATUS(ws)));
	}
	close(s);

	/* a user namespace where 1000..1001 are 0..1: names appear by its ids, one it
	 * does not have as -1; it cannot set one it does not have */
	int go[2], up[2];
	char x;
	if (pipe(go) || pipe(up)) return;
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		bad = 0;
		if (unshare(CLONE_NEWUSER)) { write(up[1], "n", 1); _exit(0); }
		write(up[1], "y", 1);
		read(go[0], &x, 1);
		if (setresgid(0, 0, 0) || setresuid(0, 0, 0)) _exit(3);
		memset(&b, 0, sizeof b);
		CHECK(getxattr("sock", ACCESS, &b, 4 + sizeof b.e) == 4 + 8 * 6, "read it in the namespace");
		CHECK(b.e[1].id == 1 && b.e[2].id == NOID, "ids in the namespace: %u %u", b.e[1].id, b.e[2].id);
		b = a; b.e[1].id = 1; b.e[2].id = 7;
		REFUSED(put("own", ACCESS, &b), EINVAL, "name someone the namespace does not have");
		b.e[2].id = 1; b.e[1].id = 0;
		CHECK(!put("own", ACCESS, &b), "name those it has");
		fflush(stdout);
		_exit(bad != 0);
	}
	close(open("own", O_CREAT | O_WRONLY, 0600));
	CHECK(!chown("own", 1000, 2000), "chown");
	read(up[0], &x, 1);
	if (x == 'y') {
		char p[64];
		int fd;
		snprintf(p, sizeof p, "/proc/%d/uid_map", (int)c);
		fd = open(p, O_WRONLY); CHECK(write(fd, "0 1000 2\n", 9) == 9, "uid_map"); close(fd);
		snprintf(p, sizeof p, "/proc/%d/gid_map", (int)c);
		fd = open(p, O_WRONLY); CHECK(write(fd, "0 2000 2\n", 9) == 9, "gid_map"); close(fd);
	}
	write(go[1], "g", 1);
	waitpid(c, &ws, 0);
	if (ws) bad++;
	if (x == 'y') {
		a.e[1].id = 1000; a.e[2].id = 1001;
		CHECK(same("own", ACCESS, &a), "set there, seen from here");
	}
}

int main(int argc, char **argv)
{
	char top[256], cmd[300];
	if (argc < 2) { printf("FAIL: usage\n"); return 1; }
	snprintf(top, sizeof top, "%s/posixacl", argv[1]);
	snprintf(cmd, sizeof cmd, "rm -rf %s", top);
	if (system(cmd) || mkdir(top, 0755) || chmod(top, 0755) || chdir(top)) { printf("FAIL: %s: %s\n", top, strerror(errno)); return 1; }
	umask(022);
	rules();
	inherit();
	make_random();
	if (argc > 3) {
		for (int i = 3; i < 64; i++) close(i);   /* an open file keeps it busy */
		CHECK(!chdir("/") && !umount(argv[1]) && !mount(argv[2], argv[1], argv[3], 0, NULL) && !chdir(top), "mount it again");
		acl_t d = { 0 };
		add(&d, UOBJ, 6, NOID); add(&d, USER, 7, 1001); add(&d, GOBJ, 4, NOID); add(&d, MASK, 6, NOID); add(&d, OTHER, 0, NOID);
		CHECK(same("f", ACCESS, &d) && same("f3", ACCESS, &d), "the ACL after a remount");
	}
	ask_random();
	sock_and_ns();
	if (chdir("/") || system(cmd)) printf("not removed: %s\n", top);
	printf(bad ? "FAIL\n" : "OK\n");
	return bad != 0;
}
