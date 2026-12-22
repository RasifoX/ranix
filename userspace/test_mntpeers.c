/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Mount propagation, as systemd and container runtimes rely on it. Runs in a
 * mount namespace of its own (all private), with a tmpfs arena made shared:
 *  shared    a child's unshare -m copy is a peer: mounts and umounts both ways
 *  slave     MS_SLAVE in the child: the parent's mounts and umounts arrive,
 *            the child's stay
 *  setattr   the same slave, asked with mount_setattr(MOUNT_ATTR_PROPAGATION)
 *            (statmount gives the same type, group and master as mountinfo)
 *  private   MS_PRIVATE in the child: nothing either way
 *  userns    a copy for a new user namespace receives only (CL_SHARED_TO_SLAVE)
 *  unbind    an unbindable mount refuses a bind (EINVAL), mountinfo says so
 *  bindpeer  a bind of a shared mount is its peer in the same namespace
 *  rbind     a recursive bind shows the tree, and later mounts reach it
 *  service   systemd's service namespace set up step by step succeeds
 *  move      a mount moved onto a shared place from another namespace shows
 *            in the first (systemd's credentials); one under a shared parent
 *            cannot be moved (EINVAL)
 * mountinfo's shared:N and master:N are checked against each other. Root
 * only. Prints OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define A  "/tmp/mntpeers"
#define B  "/tmp/mntpeers_b"
#define R  "/tmp/mntpeers_r"
#define WS "/tmp/mntpeers_ws"

static int fails;
#define FAIL(...) do { printf("FAIL "); printf(__VA_ARGS__); putchar('\n'); fails++; } while (0)

static int exists(const char *p) { struct stat st; return stat(p, &st) == 0; }
static int touch(const char *p) { int fd = open(p, O_CREAT | O_WRONLY, 0644); if (fd < 0) return -1; close(fd); return 0; }
static int tmpfs(const char *p) { mkdir(p, 0755); return mount("t", p, "tmpfs", 0, NULL); }

/* the optional field tag ("shared:", "master:") of the last mountinfo line for
 * mountpoint mp, or "unbindable" present (1); -1: no such line, 0: none */
static long mi_field(const char *mp, const char *tag)
{
	FILE *f = fopen("/proc/self/mountinfo", "r");
	char line[1024];
	long r = -1;
	if (!f) return -1;
	while (fgets(line, sizeof line, f)) {
		char point[512];
		if (sscanf(line, "%*s %*s %*s %*s %511s", point) != 1 || strcmp(point, mp)) continue;
		char *end = strstr(line, " - ");
		if (end) *end = '\0';
		char *t = strstr(line, tag);
		r = !t ? 0 : tag[strlen(tag) - 1] == ':' ? strtol(t + strlen(tag), NULL, 10) : 1;
	}
	fclose(f);
	return r;
}

static void say(int fd, char c) { if (write(fd, &c, 1) != 1) fails++; }
static char hear(int fd) { char c = 0; return read(fd, &c, 1) == 1 ? c : 0; }

struct mount_attr_k { uint64_t attr_set, attr_clr, propagation, userns_fd; };

/* statmount's (457) propagation of the mount path is the root of: type, peer
 * group, master (struct statmount offsets 72, 80, 88). 1: a kernel without
 * statmount (before Linux 6.8), nothing to check; -1: no answer */
static int sm_prop(const char *path, uint64_t v[3])
{
	unsigned char sx[256], sm[1024];
	uint64_t id;
	memset(sx, 0, sizeof sx);
	if (syscall(SYS_statx, AT_FDCWD, path, 0, 0x4000 /* STATX_MNT_ID_UNIQUE */, sx)) return -1;
	uint32_t got;
	memcpy(&got, sx, sizeof got);
	if (!(got & 0x4000)) return 1;
	memcpy(&id, sx + 0x90, sizeof id);
	struct { uint32_t size, spare; uint64_t mnt_id, param; } r = { 24, 0, id, 0x2 /* MNT_BASIC */ };
	memset(sm, 0, sizeof sm);
	if (syscall(457, &r, sm, sizeof sm, 0)) return errno == ENOSYS ? 1 : -1;
	memcpy(v, sm + 72, 3 * sizeof v[0]);
	return 0;
}

/* the child's half of a parent/child exchange over a shared arena: its copy
 * is made, typed, then each side mounts, checks, and unmounts */
static int child_side(const char *type, int in, int out)
{
	int bad = 0, newuser = !strcmp(type, "userns");
	if (unshare(CLONE_NEWNS | (newuser ? CLONE_NEWUSER : 0))) { printf("FAIL %s unshare errno %d\n", type, errno); return 1; }
	if (newuser) {   /* root stays root inside, so the child can make files */
		static const char *const maps[][2] = { { "/proc/self/setgroups", "deny" },
			{ "/proc/self/uid_map", "0 0 1" }, { "/proc/self/gid_map", "0 0 1" } };
		for (int i = 0; i < 3; i++) {
			int fd = open(maps[i][0], O_WRONLY);
			if (fd < 0 || write(fd, maps[i][1], strlen(maps[i][1])) < 0) bad = 1;
			if (fd >= 0) close(fd);
		}
	}
	if (!strcmp(type, "slave")) bad |= mount(NULL, A, NULL, MS_SLAVE, NULL) != 0;
	if (!strcmp(type, "private")) bad |= mount(NULL, A, NULL, MS_PRIVATE, NULL) != 0;
	if (!strcmp(type, "setattr")) {
		struct mount_attr_k at = { 0, 0, MS_SLAVE, 0 };
		bad |= syscall(442, AT_FDCWD, A, 0, &at, sizeof at) != 0;
	}
	if (bad) { printf("FAIL %s type change errno %d\n", type, errno); return 1; }
	int down = strcmp(type, "private") != 0;
	say(out, 'r');
	hear(in);   /* the parent mounted A/p */
	if (exists(A "/p/pm") != down) { printf("FAIL %s parent's mount %s the child\n", type, down ? "missed" : "reached"); bad = 1; }
	/* a mount of its own: not in a user namespace, where Ranix still refuses it */
	if (!newuser && (tmpfs(A "/c") || touch(A "/c/cm"))) { printf("FAIL %s child mount errno %d\n", type, errno); return 1; }
	say(out, 'm');
	hear(in);
	if (!newuser && umount(A "/c")) { printf("FAIL %s child umount errno %d\n", type, errno); bad = 1; }
	say(out, 'd');
	hear(in);   /* the parent unmounted A/p */
	if (exists(A "/p/pm")) { printf("FAIL %s parent's umount %s\n", type, down ? "did not reach the child" : "leaked"); bad = 1; }
	return bad;
}

/* the parent's half: what reached it from the child */
static void pair(const char *type)
{
	int pc[2], cp[2];
	if (pipe(pc) || pipe(cp)) { FAIL("%s pipe", type); return; }
	mkdir(A "/p", 0755);
	mkdir(A "/c", 0755);
	pid_t pid = fork();
	if (pid == 0) { close(pc[1]); close(cp[0]); _exit(child_side(type, pc[0], cp[1])); }
	close(pc[0]); close(cp[1]);
	int up = !strcmp(type, "shared");
	int st;
	if (hear(cp[0]) != 'r') { FAIL("%s child", type); waitpid(pid, &st, 0); return; }
	if (tmpfs(A "/p") || touch(A "/p/pm")) FAIL("%s parent mount errno %d", type, errno);
	say(pc[1], 'g');
	if (!hear(cp[0])) { FAIL("%s child gone", type); waitpid(pid, &st, 0); umount(A "/p"); return; }   /* the child mounted A/c */
	if (exists(A "/c/cm") != up) FAIL("%s child's mount %s the parent", type, up ? "missed" : "reached");
	say(pc[1], 'u');
	hear(cp[0]);   /* the child unmounted A/c */
	if (exists(A "/c/cm")) { FAIL("%s child's umount did not reach the parent", type); umount(A "/c"); }
	if (umount(A "/p")) FAIL("%s parent umount errno %d", type, errno);
	say(pc[1], 'e');
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
	close(pc[1]); close(cp[0]);
}

/* the types as mountinfo shows them in a child: a peer, a slave of A's group */
static void kinds(void)
{
	long g = mi_field(A, "shared:");
	if (g <= 0) { FAIL("arena not shared in mountinfo (%ld)", g); return; }
	uint64_t v[3];
	int sr = sm_prop(A, v);
	if (sr < 0 || (!sr && (v[0] != MS_SHARED || v[1] != (uint64_t)g || v[2]))) FAIL("statmount of the arena: %llx %llu", (unsigned long long)v[0], (unsigned long long)v[1]);
	pid_t pid = fork();
	if (pid == 0) {
		int bad = 0;
		if (unshare(CLONE_NEWNS)) _exit(1);
		if (mi_field(A, "shared:") != g) { printf("FAIL copy not a peer (shared:%ld)\n", mi_field(A, "shared:")); bad = 1; }
		mount(NULL, A, NULL, MS_SLAVE, NULL);
		if (mi_field(A, "master:") != g || mi_field(A, "shared:") != 0) { printf("FAIL slave not master:%ld\n", g); bad = 1; }
		uint64_t v[3];
		int sr = sm_prop(A, v);
		if (sr < 0 || (!sr && (v[0] != MS_SLAVE || v[1] || v[2] != (uint64_t)g)))
			{ printf("FAIL statmount of the slave: %llx %llu %llu\n", (unsigned long long)v[0], (unsigned long long)v[1], (unsigned long long)v[2]); bad = 1; }
		mount(NULL, A, NULL, MS_SHARED, NULL);   /* shared and slave at once */
		long g2 = mi_field(A, "shared:");
		if (g2 <= 0 || g2 == g || mi_field(A, "master:") != g) { printf("FAIL shared slave (%ld)\n", g2); bad = 1; }
		mount(NULL, A, NULL, MS_PRIVATE, NULL);
		if (mi_field(A, "shared:") || mi_field(A, "master:")) { puts("FAIL private still has fields"); bad = 1; }
		mount(NULL, A, NULL, MS_UNBINDABLE, NULL);
		if (mi_field(A, "unbindable") != 1) { puts("FAIL unbindable not in mountinfo"); bad = 1; }
		mkdir(B, 0755);
		mkdir(A "/sub", 0755);
		if (mount(A, B, NULL, MS_BIND, NULL) != -1 || errno != EINVAL) { puts("FAIL bind of unbindable not EINVAL"); bad = 1; }
		if (mount(A "/sub", B, NULL, MS_BIND, NULL) != -1 || errno != EINVAL) { puts("FAIL bind inside unbindable not EINVAL"); bad = 1; }
		if (mount(NULL, A "/sub", NULL, MS_PRIVATE, NULL) != -1 || errno != EINVAL) { puts("FAIL type of a non-mount not EINVAL"); bad = 1; }
		_exit(bad);
	}
	int st;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
}

/* a bind of the shared arena is its peer: mounts through either show in both */
static void bindpeer(void)
{
	mkdir(B, 0755);
	mkdir(A "/x", 0755);
	mkdir(A "/y", 0755);
	if (mount(A, B, NULL, MS_BIND, NULL)) { FAIL("bind errno %d", errno); return; }
	if (mi_field(B, "shared:") != mi_field(A, "shared:")) FAIL("bind not a peer: %ld vs %ld", mi_field(B, "shared:"), mi_field(A, "shared:"));
	if (tmpfs(B "/x") || touch(B "/x/bm")) FAIL("mount through bind errno %d", errno);
	if (!exists(A "/x/bm")) FAIL("mount through bind missed its peer");
	if (tmpfs(A "/y") || touch(A "/y/am")) FAIL("mount in arena errno %d", errno);
	if (!exists(B "/y/am")) FAIL("mount in arena missed the bind");
	umount(B "/x");
	if (exists(A "/x/bm") || exists(B "/x/bm")) FAIL("umount through bind left a copy");
	umount(A "/y");
	if (exists(B "/y/am")) FAIL("umount in arena left a copy");
	umount2(B, MNT_DETACH);
}

/* rbind: the tree shows at the new place, and a mount after it reaches it */
static void rbind(void)
{
	mkdir(R, 0755);
	if (tmpfs(A "/sub") || touch(A "/sub/sm")) { FAIL("sub mount errno %d", errno); return; }
	if (mount(A, R, NULL, MS_BIND | MS_REC, NULL)) { FAIL("rbind errno %d", errno); return; }
	if (!exists(R "/sub/sm")) FAIL("rbind did not bring the submount");
	mkdir(A "/n", 0755);
	if (tmpfs(A "/n") || touch(A "/n/nm")) FAIL("mount after rbind errno %d", errno);
	if (!exists(R "/n/nm")) FAIL("mount after rbind missed the rbind");
	umount(A "/n");
	if (exists(R "/n/nm")) FAIL("umount after rbind left a copy");
	umount2(R, MNT_DETACH);
	umount2(A "/sub", MNT_DETACH);
}

/* systemd's credentials: made in a namespace of its own on a private place,
 * moved onto the shared /run, seen by everyone */
static void move(void)
{
	if (tmpfs(WS) || mount(NULL, WS, NULL, MS_PRIVATE, NULL)) { FAIL("workspace errno %d", errno); return; }
	mkdir(A "/creds", 0755);
	pid_t pid = fork();
	if (pid == 0) {
		int bad = 0;
		if (unshare(CLONE_NEWNS)) _exit(1);
		if (tmpfs(WS "/w") || touch(WS "/w/cred")) { puts("FAIL workspace mount"); _exit(1); }
		if (mount(WS "/w", A "/creds", NULL, MS_MOVE, NULL)) { printf("FAIL move errno %d\n", errno); bad = 1; }
		mkdir(A "/m", 0755);
		mkdir(WS "/m", 0755);
		if (tmpfs(A "/m")) { puts("FAIL mount under shared"); bad = 1; }
		else if (mount(A "/m", WS "/m", NULL, MS_MOVE, NULL) != -1 || errno != EINVAL) { puts("FAIL move from a shared parent not EINVAL"); bad = 1; }
		_exit(bad);
	}
	int st;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
	if (!exists(A "/creds/cred")) FAIL("moved mount missed the first namespace");
	umount2(A "/creds", MNT_DETACH);
	umount2(A "/m", MNT_DETACH);
	umount2(WS, MNT_DETACH);
}

/* systemd's service namespace (setup_namespace in v257): "/" a slave, an
 * rbind of it at a staging place, a bind into that tree, the staging tree
 * switched to "/" (pivot_root(".", "."), the old root detached, chroot), "/"
 * shared again, and the bind made a slave: every step succeeds and the bind
 * shows its source. Done on a private arena so nothing leaves the child. */
static void service(void)
{
	pid_t pid = fork();
	if (pid == 0) {
		const char *step = "unshare";
		if (unshare(CLONE_NEWNS)) goto out;
		step = "slave /";
		if (mount(NULL, "/", NULL, MS_SLAVE | MS_REC, NULL)) goto out;
		mkdir(A "/stage", 0755);
		mkdir(A "/prop", 0755);
		mkdir(A "/incoming", 0755);
		touch(A "/prop/pm");
		step = "rbind";
		if (mount("/", A "/stage", NULL, MS_BIND | MS_REC, NULL)) goto out;
		step = "bind into stage";
		if (mount(A "/prop", A "/stage" A "/incoming", NULL, MS_BIND, NULL)) goto out;
		step = "pivot";
		if (chdir(A "/stage") || syscall(SYS_pivot_root, ".", ".")) goto out;
		step = "detach old root";
		if (umount2(".", MNT_DETACH)) goto out;
		step = "chroot";
		if (chroot(".") || chdir("/")) goto out;
		step = "shared /";
		if (mount(NULL, "/", NULL, MS_SHARED | MS_REC, NULL)) goto out;
		step = "bind shows its source";
		if (!exists(A "/incoming/pm")) goto out;
		step = "slave incoming";
		if (mount(NULL, A "/incoming", NULL, MS_SLAVE, NULL)) goto out;
		_exit(0);
out:
		printf("FAIL service %s errno %d\n", step, errno);
		_exit(1);
	}
	int st;
	waitpid(pid, &st, 0);
	if (!WIFEXITED(st) || WEXITSTATUS(st)) fails++;
}

int main(void)
{
	signal(SIGPIPE, SIG_IGN);
	if (unshare(CLONE_NEWNS) || mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL)) { puts("FAIL own namespace"); return 1; }
	if (tmpfs(A) || mount(NULL, A, NULL, MS_SHARED, NULL)) { printf("FAIL arena errno %d\n", errno); return 1; }
	kinds();
	pair("shared");
	pair("slave");
	pair("setattr");
	pair("private");
	pair("userns");
	bindpeer();
	rbind();
	move();
	service();
	umount2(A, MNT_DETACH);
	rmdir(A); rmdir(B); rmdir(R); rmdir(WS);
	if (fails) return 1;
	puts("OK");
	return 0;
}
