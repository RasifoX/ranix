/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Landlock, as Linux has it (ABI 3): the system calls' errors, then each file
 * system right allowed under a rule and refused outside it, rules on a file,
 * layers, inheritance across fork and exec, and the ways out a confined
 * process might try (mount, /proc/self/fd reopen, rename/link into another
 * directory, O_TMPFILE, a unix socket's name). Each confined case runs in a
 * child of its own, since a domain is never lifted. Prints FAIL lines, then OK
 * or FAIL. Run as root (mount checks) and as a user. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define FS_EXECUTE     (1ULL << 0)
#define FS_WRITE_FILE  (1ULL << 1)
#define FS_READ_FILE   (1ULL << 2)
#define FS_READ_DIR    (1ULL << 3)
#define FS_REMOVE_DIR  (1ULL << 4)
#define FS_REMOVE_FILE (1ULL << 5)
#define FS_MAKE_CHAR   (1ULL << 6)
#define FS_MAKE_DIR    (1ULL << 7)
#define FS_MAKE_REG    (1ULL << 8)
#define FS_MAKE_SOCK   (1ULL << 9)
#define FS_MAKE_FIFO   (1ULL << 10)
#define FS_MAKE_BLOCK  (1ULL << 11)
#define FS_MAKE_SYM    (1ULL << 12)
#define FS_REFER       (1ULL << 13)
#define FS_TRUNCATE    (1ULL << 14)
#define FS_ALL         ((1ULL << 15) - 1)
#define FS_ALL_V1      ((1ULL << 13) - 1)

struct rs_attr { uint64_t fs, net, scoped; };
struct pb_attr { uint64_t allowed; int32_t fd; } __attribute__((packed));

static long ll_create(struct rs_attr *a, size_t sz, unsigned fl) { return syscall(444, a, sz, fl); }
static long ll_add(int rs, int type, void *a, unsigned fl)       { return syscall(445, rs, type, a, fl); }
static long ll_restrict(int rs, unsigned fl)                     { return syscall(446, rs, fl); }

static int fails;
static char T[64];
#define FAILF(...) do { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); fails++; } while (0)

/* the call's result: 0 or -errno */
#define R(call) ((call) < 0 ? -errno : 0)

static void expect(const char *what, int got, int want)
{
	if (got != want) FAILF("%s: got %d (%s), want %d (%s)", what, got, got ? strerror(-got) : "ok", want, want ? strerror(-want) : "ok");
}

static void mk(const char *rel, int dir)
{
	char p[256];
	snprintf(p, sizeof p, "%s/%s", T, rel);
	if (dir) mkdir(p, 0755);
	else { int fd = open(p, O_CREAT | O_WRONLY, 0644); if (fd >= 0) { (void)!write(fd, "data", 4); close(fd); } }
}

static const char *P(const char *rel)
{
	static char b[4][256];
	static int i;
	i = (i + 1) & 3;
	snprintf(b[i], sizeof b[i], "%s/%s", T, rel);
	return b[i];
}

/* a ruleset handling `handled`, with rules[] (path, rights), applied to this task */
static int confine(uint64_t handled, const char *const *paths, const uint64_t *rights, int n)
{
	struct rs_attr a = { handled, 0, 0 };
	int rs = (int)ll_create(&a, sizeof a, 0);
	if (rs < 0) { FAILF("create_ruleset: %s", strerror(errno)); return -1; }
	for (int i = 0; i < n; i++) {
		int fd = open(paths[i], O_PATH | O_CLOEXEC);
		if (fd < 0) { FAILF("open %s: %s", paths[i], strerror(errno)); return -1; }
		struct pb_attr pb = { rights[i], fd };
		if (ll_add(rs, 1, &pb, 0) != 0) { FAILF("add_rule %s: %s", paths[i], strerror(errno)); return -1; }
		close(fd);
	}
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	if (ll_restrict(rs, 0) != 0) { FAILF("restrict_self: %s", strerror(errno)); return -1; }
	close(rs);
	return 0;
}

static int rd(const char *p) { int fd = open(p, O_RDONLY); if (fd < 0) return -errno; close(fd); return 0; }
static int wr(const char *p) { int fd = open(p, O_WRONLY); if (fd < 0) return -errno; close(fd); return 0; }

static void run(const char *name, void (*fn)(void))
{
	fflush(stdout);
	pid_t c = fork();
	if (c == 0) { fails = 0; fn(); fflush(stdout); _exit(fails ? 1 : 0); }
	int st = 0;
	waitpid(c, &st, 0);
	if (!WIFEXITED(st)) FAILF("%s: child died (status %#x)", name, st);
	else if (WEXITSTATUS(st)) fails++;
}

static void t_errors(void)
{
	/* restrict_self says EPERM before it looks at the fd without no_new_privs (Linux) */
	prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
	struct rs_attr a = { FS_READ_FILE, 0, 0 };
	expect("version", (int)ll_create(NULL, 0, 1), 3);
	expect("version with attr", R(ll_create(&a, sizeof a, 1)), -EINVAL);
	expect("bad flags", R(ll_create(&a, sizeof a, 2)), -EINVAL);
	expect("size too small", R(ll_create(&a, 4, 0)), -EINVAL);
	struct rs_attr z = { 0, 0, 0 };
	expect("nothing handled", R(ll_create(&z, sizeof z, 0)), -ENOMSG);
	struct rs_attr u = { 1ULL << 40, 0, 0 };
	expect("unknown right", R(ll_create(&u, sizeof u, 0)), -EINVAL);
	int rs = (int)ll_create(&a, sizeof a, 0);
	expect("create", rs < 0 ? -errno : 0, 0);
	expect("ruleset fd is close-on-exec", (fcntl(rs, F_GETFD) & FD_CLOEXEC) ? 0 : -1, 0);
	int dfd = open(T, O_PATH);
	struct pb_attr pb = { FS_READ_FILE, dfd };
	expect("add_rule bad fd", R(ll_add(9999, 1, &pb, 0)), -EBADF);
	expect("add_rule not a ruleset", R(ll_add(dfd, 1, &pb, 0)), -EBADFD);
	expect("add_rule bad type", R(ll_add(rs, 2, &pb, 0)), -EINVAL);
	expect("add_rule bad flags", R(ll_add(rs, 1, &pb, 1)), -EINVAL);
	struct pb_attr none = { 0, dfd };
	expect("add_rule no rights", R(ll_add(rs, 1, &none, 0)), -ENOMSG);
	struct pb_attr more = { FS_WRITE_FILE, dfd };
	expect("add_rule right not handled", R(ll_add(rs, 1, &more, 0)), -EINVAL);
	struct pb_attr badfd = { FS_READ_FILE, 9999 };
	expect("add_rule bad parent fd", R(ll_add(rs, 1, &badfd, 0)), -EBADF);
	int ffd = open(P("a/f"), O_PATH);
	struct rs_attr all = { FS_ALL, 0, 0 };
	int rs2 = (int)ll_create(&all, sizeof all, 0);
	struct pb_attr fdir = { FS_MAKE_DIR, ffd };
	expect("add_rule directory right on a file", R(ll_add(rs2, 1, &fdir, 0)), -EINVAL);
	expect("add_rule", R(ll_add(rs, 1, &pb, 0)), 0);
	expect("restrict bad flags", R(ll_restrict(rs, 1)), -EINVAL);
	expect("restrict bad fd", R(ll_restrict(9999, 0)), -EBADF);
	close(ffd); close(dfd); close(rs); close(rs2);
}

static void t_nnp(void)
{
	if (getuid() == 0) return;   /* CAP_SYS_ADMIN may restrict without no_new_privs */
	struct rs_attr a = { FS_READ_FILE, 0, 0 };
	int rs = (int)ll_create(&a, sizeof a, 0);
	expect("restrict without no_new_privs", R(ll_restrict(rs, 0)), -EPERM);
}

/* a/ is allowed everything, b/ nothing */
static void t_rights(void)
{
	const char *p[] = { P("a") };
	uint64_t r[] = { FS_ALL };
	if (confine(FS_ALL, p, r, 1)) return;
	expect("READ_FILE allowed", rd(P("a/f")), 0);
	expect("READ_FILE refused", rd(P("b/g")), -EACCES);
	expect("WRITE_FILE allowed", wr(P("a/f")), 0);
	expect("WRITE_FILE refused", wr(P("b/g")), -EACCES);
	expect("READ_DIR allowed", rd(P("a")), 0);
	expect("READ_DIR refused", rd(P("b")), -EACCES);
	expect("MAKE_DIR allowed", R(mkdir(P("a/d"), 0755)), 0);
	expect("MAKE_DIR refused", R(mkdir(P("b/d"), 0755)), -EACCES);
	expect("MAKE_REG allowed", R(close(open(P("a/n"), O_CREAT | O_WRONLY, 0644))), 0);
	expect("MAKE_REG refused", R(open(P("b/n"), O_CREAT | O_WRONLY, 0644)), -EACCES);
	expect("MAKE_SYM refused", R(symlink("x", P("b/s"))), -EACCES);
	expect("MAKE_SYM allowed", R(symlink("x", P("a/s"))), 0);
	expect("MAKE_FIFO refused", R(mkfifo(P("b/p"), 0644)), -EACCES);
	expect("MAKE_FIFO allowed", R(mkfifo(P("a/p"), 0644)), 0);
	expect("REMOVE_FILE allowed", R(unlink(P("a/n"))), 0);
	expect("REMOVE_FILE refused", R(unlink(P("b/g"))), -EACCES);
	expect("REMOVE_DIR allowed", R(rmdir(P("a/d"))), 0);
	expect("REMOVE_DIR refused", R(rmdir(P("b/e"))), -EACCES);
	expect("TRUNCATE allowed", R(truncate(P("a/f"), 1)), 0);
	expect("TRUNCATE refused", R(truncate(P("b/g"), 1)), -EACCES);
	expect("O_TRUNC refused", R(open(P("b/g"), O_RDONLY | O_TRUNC)), -EACCES);
	expect("O_TMPFILE refused", R(open(P("b"), O_TMPFILE | O_RDWR, 0600)), -EACCES);
	expect("rename inside a/", R(rename(P("a/s"), P("a/s2"))), 0);
	expect("rename a/ to b/ (no REFER, no MAKE in b)", R(rename(P("a/s2"), P("b/s2"))), -EACCES);
	struct sockaddr_un su = { .sun_family = AF_UNIX };
	snprintf(su.sun_path, sizeof su.sun_path, "%s", P("b/sock"));
	int s = socket(AF_UNIX, SOCK_STREAM, 0);
	expect("MAKE_SOCK refused (bind)", R(bind(s, (struct sockaddr *)&su, sizeof su)), -EACCES);
	close(s);
	if (getuid() == 0) {
		expect("mount refused", R(mount("none", P("a/d2"), "tmpfs", 0, NULL)), -EPERM);
		expect("umount refused", R(umount2("/proc", MNT_DETACH)), -EPERM);
	}
}

/* a/ allowed all but REFER: moving between a/ and a/sub/ is EXDEV; a ruleset that
 * does not handle REFER forbids reparenting outright (ABI 1 behaviour) */
static void t_refer(void)
{
	const char *p[] = { P("a") };
	uint64_t r[] = { FS_ALL & ~FS_REFER };
	if (confine(FS_ALL, p, r, 1)) return;
	expect("link into another directory without REFER", R(link(P("a/f"), P("a/sub/h"))), -EXDEV);
	expect("rename into another directory without REFER", R(rename(P("a/f"), P("a/sub/f"))), -EXDEV);
	expect("link in the same directory", R(link(P("a/f"), P("a/h"))), 0);
	unlink(P("a/h"));
}

static void t_refer_ok(void)
{
	const char *p[] = { P("a") };
	uint64_t r[] = { FS_ALL };
	if (confine(FS_ALL, p, r, 1)) return;
	expect("link with REFER", R(link(P("a/f"), P("a/sub/h"))), 0);
	expect("rename with REFER", R(rename(P("a/sub/h"), P("a/h2"))), 0);
	unlink(P("a/h2"));
}

static void t_v1_reparent(void)
{
	const char *p[] = { P("a") };
	uint64_t r[] = { FS_ALL_V1 };
	if (confine(FS_ALL_V1, p, r, 1)) return;   /* REFER not handled: no reparenting at all */
	expect("ABI 1 ruleset forbids reparenting", R(link(P("a/f"), P("a/sub/h"))), -EXDEV);
}

/* a rule on one file: that file only */
static void t_file_rule(void)
{
	const char *p[] = { P("c/only") };
	uint64_t r[] = { FS_READ_FILE };
	if (confine(FS_READ_FILE | FS_WRITE_FILE, p, r, 1)) return;
	expect("file rule: the file reads", rd(P("c/only")), 0);
	expect("file rule: not for writing", wr(P("c/only")), -EACCES);
	expect("file rule: not its sibling", rd(P("c/other")), -EACCES);
	expect("unhandled right stays free (READ_DIR)", rd(P("b")), 0);
}

/* two layers: the second takes WRITE away under a/ */
static void t_layers(void)
{
	const char *p[] = { P("a") };
	uint64_t all[] = { FS_ALL }, ro[] = { FS_READ_FILE | FS_READ_DIR };
	if (confine(FS_ALL, p, all, 1)) return;
	expect("layer 1 writes", wr(P("a/f")), 0);
	if (confine(FS_READ_FILE | FS_WRITE_FILE | FS_READ_DIR, p, ro, 1)) return;
	expect("layer 2 takes writing away", wr(P("a/f")), -EACCES);
	expect("layer 2 still reads", rd(P("a/f")), 0);
	pid_t c = fork();
	if (c == 0) _exit(wr(P("a/f")) == -EACCES && rd(P("b/g")) == -EACCES ? 0 : 1);
	int st;
	waitpid(c, &st, 0);
	expect("a child keeps the domain", WIFEXITED(st) && WEXITSTATUS(st) == 0 ? 0 : -1, 0);
	c = fork();
	if (c == 0) {
		char cmd[300];
		snprintf(cmd, sizeof cmd, "exec 2>/dev/null; cat %s >/dev/null && exit 1; exit 0", P("b/g"));
		execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
		_exit(3);
	}
	waitpid(c, &st, 0);
	/* /bin is not under a rule: exec itself is refused, which also keeps the domain */
	expect("exec keeps the domain", WIFEXITED(st) && WEXITSTATUS(st) != 1 ? 0 : -1, 0);
}

/* exec needs EXECUTE where the program is */
static void t_exec(void)
{
	const char *p[] = { "/bin", "/lib", "/usr", P("a") };
	uint64_t r[] = { FS_EXECUTE | FS_READ_FILE | FS_READ_DIR, FS_READ_FILE | FS_READ_DIR | FS_EXECUTE,
	                 FS_READ_FILE | FS_READ_DIR | FS_EXECUTE, FS_READ_FILE | FS_READ_DIR };
	if (confine(FS_EXECUTE | FS_READ_FILE | FS_READ_DIR, p, r, 4)) return;
	pid_t c = fork();
	if (c == 0) { execl("/bin/sh", "sh", "-c", "exit 7", (char *)NULL); _exit(errno == EACCES ? 8 : 9); }
	int st;
	waitpid(c, &st, 0);
	expect("EXECUTE allowed under /bin", WIFEXITED(st) && WEXITSTATUS(st) == 7 ? 0 : -1, 0);
	chmod(P("a/f"), 0755);
	c = fork();
	if (c == 0) { execl(P("a/f"), "f", (char *)NULL); _exit(errno == EACCES ? 8 : 9); }
	waitpid(c, &st, 0);
	expect("EXECUTE refused under a/ (read only)", WIFEXITED(st) && WEXITSTATUS(st) == 8 ? 0 : -1, 0);
	/* a dynamically linked program whose loader has no EXECUTE: EACCES, as Linux */
	if (access("/lib/ld-musl-x86_64.so.1", F_OK) == 0 && access("/bin/test_dynamic", X_OK) == 0) {
		const char *q[] = { "/bin" };
		uint64_t rq[] = { FS_EXECUTE | FS_READ_FILE };
		c = fork();
		if (c == 0) {
			if (confine(FS_EXECUTE | FS_READ_FILE, q, rq, 1)) _exit(9);   /* /bin only: not /lib */
			execl("/bin/test_dynamic", "d", (char *)NULL);
			_exit(errno == EACCES ? 8 : errno == ENOEXEC ? 7 : 9);
		}
		waitpid(c, &st, 0);
		expect("dynamic program, loader without EXECUTE", WIFEXITED(st) ? (WEXITSTATUS(st) == 8 ? 0 : -WEXITSTATUS(st)) : -99, 0);
	}
}

/* an fd taken before the domain, reopened through /proc/self/fd */
static void t_reopen(void)
{
	int o = open(P("b/g"), O_PATH);
	const char *p[] = { P("a"), "/proc" };
	uint64_t r[] = { FS_ALL, FS_READ_FILE | FS_READ_DIR };
	if (confine(FS_ALL, p, r, 2)) return;
	char q[64];
	snprintf(q, sizeof q, "/proc/self/fd/%d", o);
	expect("reopen of a refused file through /proc/self/fd", R(open(q, O_RDONLY)), -EACCES);
	int w = open(P("a/f"), O_RDONLY);
	snprintf(q, sizeof q, "/proc/self/fd/%d", w);
	int x = open(q, O_RDONLY);
	expect("reopen of an allowed file", x < 0 ? -errno : 0, 0);
	if (x >= 0) close(x);
	close(w); close(o);
}

/* MAKE_REG alone: mknod(S_IFREG) makes the file, an O_CREAT open also needs
 * WRITE_FILE (LTP landlock04) */
static void t_make_reg(void)
{
	const char *p[] = { P("a") };
	uint64_t r[] = { FS_MAKE_REG };
	if (confine(FS_MAKE_REG | FS_WRITE_FILE, p, r, 1)) return;
	expect("mknod(S_IFREG) with MAKE_REG only", R(mknod(P("a/mk"), S_IFREG | 0600, 0)), 0);
	expect("open(O_CREAT) with MAKE_REG only", R(open(P("a/mk2"), O_CREAT | O_WRONLY, 0600)), -EACCES);
}

/* ftruncate: allowed only if the open could truncate */
static void t_ftruncate(void)
{
	const char *p[] = { P("a"), P("c/only") };
	uint64_t r[] = { FS_ALL, FS_READ_FILE | FS_WRITE_FILE };
	if (confine(FS_ALL, p, r, 2)) return;
	int fd = open(P("a/f"), O_WRONLY);
	expect("ftruncate with TRUNCATE", R(ftruncate(fd, 2)), 0);
	close(fd);
	fd = open(P("c/only"), O_WRONLY);
	expect("open for writing without TRUNCATE", fd < 0 ? -errno : 0, 0);
	expect("ftruncate without TRUNCATE", R(ftruncate(fd, 2)), -EACCES);
	close(fd);
}

int main(void)
{
	/* a directory this user may write: /tmp, else /dev/shm, else the home */
	const char *bases[] = { "/tmp", "/dev/shm", getenv("HOME") };
	int made = 0;
	for (int i = 0; i < 3 && !made; i++) {
		if (!bases[i]) continue;
		snprintf(T, sizeof T, "%s/ll.%d", bases[i], (int)getpid());
		made = mkdir(T, 0755) == 0;
	}
	if (!made) { printf("FAIL setup: no writable directory for the test tree (%s)\n", strerror(errno)); puts("FAIL"); return 1; }
	mk("a", 1); mk("a/f", 0); mk("a/sub", 1);
	mk("b", 1); mk("b/g", 0); mk("b/e", 1);
	mk("c", 1); mk("c/only", 0); mk("c/other", 0);
	mkdir(P("a/d2"), 0755);
	run("errors", t_errors);
	run("no_new_privs", t_nnp);
	run("rights", t_rights);
	run("refer", t_refer);
	run("refer allowed", t_refer_ok);
	run("abi1 reparent", t_v1_reparent);
	run("file rule", t_file_rule);
	run("layers", t_layers);
	run("exec", t_exec);
	run("reopen", t_reopen);
	run("ftruncate", t_ftruncate);
	run("make_reg", t_make_reg);
	expect("mknod(S_IFREG) of an existing name", R(mknod(P("a/f"), S_IFREG | 0600, 0)), -EEXIST);
	char cmd[128];
	snprintf(cmd, sizeof cmd, "rm -rf %s", T);
	(void)!system(cmd);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
