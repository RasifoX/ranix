/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/<pid>/uid_map, gid_map and setgroups as user_namespaces(7) has them, and
 * who is root at an exec inside a user namespace (LTP userns03, 06, 07, 08):
 * up to 340 lines, written once and at once; the ids outside are the reader's;
 * CAP_SETUID in the parent namespace is what lets a range be mapped, and what
 * counts is who opened the file; "deny" is inherited; uid 0 of the machine is
 * nobody special inside a namespace that calls it something else. Run as root in
 * the first user namespace. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/capability.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static int *fails;   /* shared with every child */
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); __atomic_add_fetch(fails, 1, __ATOMIC_SEQ_CST); } } while (0)

typedef struct { pid_t pid; int go, up; } kid_t;   /* go: write to let it run; up: read what it says */

/* a child in a new user namespace that runs fn once it is let go */
static kid_t kid(int (*fn)(void *), void *arg)
{
	int a[2], b[2];
	kid_t k;
	if (pipe(a) || pipe(b)) exit(2);
	fflush(stdout);
	k.pid = (pid_t)syscall(SYS_clone, CLONE_NEWUSER | SIGCHLD, 0, 0, 0, 0);
	if (!k.pid) {
		char c;
		close(a[1]);
		close(b[0]);
		prctl(PR_SET_DUMPABLE, 1);   /* its maker, who changed ids, may write its maps */
		if (write(b[1], "r", 1) != 1 || read(a[0], &c, 1) != 1) _exit(3);
		int r = fn ? fn(arg) : 0;
		if (write(b[1], &r, sizeof r) != sizeof r) _exit(4);
		pause();             /* until kid_end */
		_exit(0);
	}
	close(a[0]);
	close(b[1]);
	k.go = a[1];
	k.up = b[0];
	char ready;
	read(k.up, &ready, 1);
	return k;
}
static int kid_run(kid_t *k)   /* let it run, and what fn said */
{
	int r = -1;
	if (write(k->go, "x", 1) != 1 || read(k->up, &r, sizeof r) != sizeof r) return -1;
	return r;
}
static void kid_end(kid_t *k)
{
	kill(k->pid, SIGKILL);
	close(k->go);
	close(k->up);
	waitpid(k->pid, NULL, 0);
}

static int pid_open(pid_t pid, const char *name, int flags)
{
	char p[64];
	snprintf(p, sizeof p, "/proc/%d/%s", (int)pid, name);
	return open(p, flags);
}
/* 0 or the errno of the open or the write */
static int put(pid_t pid, const char *name, const char *text)
{
	int fd = pid_open(pid, name, O_WRONLY);
	if (fd < 0) return errno;
	long n = (long)strlen(text), r = write(fd, text, (size_t)n);
	int e = r == n ? 0 : r < 0 ? errno : -1;
	close(fd);
	return e;
}
static char *get(pid_t pid, const char *name)
{
	static char b[16384];
	int fd = pid_open(pid, name, O_RDONLY);
	long n = 0, r;
	while (fd >= 0 && (r = read(fd, b + n, sizeof b - 1 - (size_t)n)) > 0) n += r;
	if (fd >= 0) close(fd);
	b[n] = 0;
	return b;
}

static void text_rules(void)
{
	static const struct { const char *text; int err; } bad[] = {
		{ "0 0", EINVAL }, { "0 0 0", EINVAL }, { "0 0 1 1", EINVAL }, { "a 0 1", EINVAL }, { "0 0 1x", EINVAL },
		{ "\n0 0 1\n", EINVAL }, { "0 0 1\n\n5 5 1\n", EINVAL }, { "0 0 10\n9 20 1\n", EINVAL }, { "0 0 10\n20 9 1\n", EINVAL },
		{ "4294967295 0 1", EINVAL }, { "4294967290 0 6", EINVAL }, { "0 4294967290 10", EINVAL },
	};
	kid_t k = kid(NULL, NULL);
	CHECK(!*get(k.pid, "uid_map"), "a new namespace's uid_map is not empty: %s", get(k.pid, "uid_map"));
	for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; i++) {
		int e = put(k.pid, "uid_map", bad[i].text);
		CHECK(e == bad[i].err, "uid_map took \"%s\" with errno %d, want %d", bad[i].text, e, bad[i].err);
	}
	int fd = pid_open(k.pid, "uid_map", O_WRONLY);
	lseek(fd, 1, SEEK_SET);
	CHECK(write(fd, "0 0 1\n", 6) == -1 && errno == EINVAL, "a map written at offset 1: errno %d, want EINVAL", errno);
	lseek(fd, 0, SEEK_SET);
	CHECK(write(fd, "7 5 3\n", 6) == 6, "a one line map: %s", strerror(errno));
	CHECK(write(fd, "0 0 1\n", 6) == -1 && errno == EINVAL, "a second write to the same file: errno %d, want EINVAL", errno);
	close(fd);
	CHECK(put(k.pid, "uid_map", "0 0 1\n") == EPERM, "a second map was taken");
	CHECK(!strcmp(get(k.pid, "uid_map"), "         7          5          3\n"), "uid_map reads \"%s\"", get(k.pid, "uid_map"));
	kid_run(&k);
	kid_end(&k);
	CHECK(!strcmp(get(getpid(), "uid_map"), "         0          0 4294967295\n"), "the first namespace's map reads \"%s\"", get(getpid(), "uid_map"));
}

/* inside a namespace of n lines "3i 1000+2i 2", line i given backwards: every id
 * goes the right way both ways */
static int many_ids(void *arg)
{
	int n = *(int *)arg;
	static const int at[] = { 0, 1, 2, 5, 7, 40, 169, 338, 339 };
	if (setresuid(0, 0, 0)) return 1;
	for (unsigned i = 0; i < sizeof at / sizeof at[0]; i++) {
		if (at[i] >= n) break;
		uid_t u = (uid_t)(3 * at[i] + 1);
		if (setresuid(-1, u, -1)) return 100 + (int)i;
		if (geteuid() != u) return 200 + (int)i;
		char p[64];
		snprintf(p, sizeof p, "/tmp/idmap.%d", at[i]);
		int fd = open(p, O_CREAT | O_WRONLY, 0600);
		if (fd < 0) return 300 + (int)i;
		close(fd);
		if (setresuid(-1, 0, -1)) return 400 + (int)i;
	}
	return setresuid(-1, 2, -1) == -1 && errno == EINVAL ? 0 : 500;   /* the gap between two lines */
}

static void many_lines(int n, int want)
{
	char *t = malloc(32 * 400), *p = t;
	for (int i = n - 1; i >= 0; i--) p += sprintf(p, "%d %d 2\n", 3 * i, 1000 + 2 * i);
	kid_t k = kid(many_ids, &n);
	int e = put(k.pid, "uid_map", t);
	CHECK(e == want, "a map of %d lines: errno %d, want %d", n, e, want);
	if (!e) {
		CHECK(!put(k.pid, "gid_map", "0 0 1"), "gid_map beside it: %s", strerror(errno));
		char first[40], *m = get(k.pid, "uid_map");
		int i = n > 5 ? 0 : n - 1;       /* many are kept sorted, few as they came */
		snprintf(first, sizeof first, "%10u %10u %10u\n", 3u * (unsigned)i, 1000u + 2u * (unsigned)i, 2u);
		CHECK((int)strlen(m) == 33 * n && !strncmp(m, first, 33), "the map of %d lines reads %d bytes, first line \"%.33s\"", n, (int)strlen(m), m);
		int r = kid_run(&k);
		CHECK(r == 0, "ids of a map of %d lines: step %d", n, r);
		static const int at[] = { 0, 1, 2, 5, 7, 40, 169, 338, 339 };
		for (unsigned j = 0; j < sizeof at / sizeof at[0] && at[j] < n; j++) {
			char f[64];
			struct stat st = { 0 };
			snprintf(f, sizeof f, "/tmp/idmap.%d", at[j]);
			stat(f, &st);
			CHECK((int)st.st_uid == 1000 + 2 * at[j] + 1, "a file of id %d in line %d belongs to %d outside, want %d", 3 * at[j] + 1, at[j], (int)st.st_uid, 1001 + 2 * at[j]);
			unlink(f);
		}
	}
	kid_end(&k);
	free(t);
}

/* a reader in another namespace: ids outside are named as it knows them */
static int sibling_view(void *arg)
{
	pid_t other = *(pid_t *)arg;
	const char *own = get(getpid(), "uid_map");
	if (strcmp(own, "       200          0          1\n")) { printf("FAIL own map from inside: %s", own); return 1; }
	const char *his = get(other, "uid_map");
	if (strcmp(his, "       100        200          1\n")) { printf("FAIL a sibling's map: %s", his); return 1; }
	his = get(1, "uid_map");
	if (strcmp(his, "         0        200 4294967295\n") && strcmp(his, "         0 4294967295 4294967295\n")) { printf("FAIL the first namespace's map from inside: %s", his); return 1; }
	return 0;
}

static void views(void)
{
	kid_t a = kid(NULL, NULL), b = kid(sibling_view, &a.pid);
	CHECK(!put(a.pid, "uid_map", "100 0 1") && !put(b.pid, "uid_map", "200 0 1"), "mapping root: %s", strerror(errno));
	CHECK(kid_run(&b) == 0, "maps seen from a sibling namespace");
	kid_run(&a);
	kid_end(&a);
	kid_end(&b);
}

/* root of a namespace that has ids 100000 to 100999 maps ranges for one below */
static int nested(void *arg)
{
	(void)arg;
	if (setresgid(0, 0, 0) || setresuid(0, 0, 0)) return 1;
	prctl(PR_SET_DUMPABLE, 1);
	kid_t k = kid(NULL, NULL);
	int e = 0;
	if (strcmp(get(k.pid, "setgroups"), "deny\n")) e = 2;           /* inherited */
	else if (put(k.pid, "setgroups", "allow") != EPERM) e = 3;
	else if (put(k.pid, "uid_map", "0 500 1000") != EPERM) e = 4;   /* more than there is */
	else if (put(k.pid, "uid_map", "0 0 1\n1 1 1\n2 2 1\n3 3 1\n4 4 1\n5 5 990")) e = 5;
	else if (put(k.pid, "gid_map", "0 0 1\n1 1 999")) e = 6;
	else if (strncmp(get(k.pid, "uid_map"), "         0          0          1\n", 33)) e = 7;
	kid_run(&k);
	kid_end(&k);
	return e;
}

static void below(void)
{
	kid_t k = kid(nested, NULL);
	CHECK(!strcmp(get(k.pid, "setgroups"), "allow\n"), "setgroups of a new namespace reads %s", get(k.pid, "setgroups"));
	CHECK(!put(k.pid, "setgroups", "deny"), "deny: %s", strerror(errno));
	CHECK(put(k.pid, "setgroups", "denied") == EINVAL, "\"denied\" was taken");
	CHECK(!put(k.pid, "uid_map", "0 100000 1000") && !put(k.pid, "gid_map", "0 100000 1000"), "a range for a container: %s", strerror(errno));
	int r = kid_run(&k);
	CHECK(r == 0, "a namespace below a namespace: step %d", r);
	kid_end(&k);
}

/* an unprivileged user: its own id only, and a file it opened gives no more when
 * root writes it */
static void unprivileged(void)
{
	int p[2];
	if (pipe(p)) return;
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		int r = 0;
		if (setgroups(0, NULL) || setresgid(1234, 1234, 1234) || setresuid(1234, 1234, 1234)) _exit(1);
		kid_t k = kid(NULL, NULL), o = kid(NULL, NULL);
		CHECK(put(k.pid, "uid_map", "0 1234 2") == EPERM, "an unprivileged user mapped two ids");
		CHECK(put(k.pid, "uid_map", "0 1235 1") == EPERM, "an unprivileged user mapped another's id");
		CHECK(put(k.pid, "gid_map", "0 1234 1") == EPERM, "gid_map before setgroups was denied");
		CHECK(!put(k.pid, "uid_map", "0 1234 1") && !put(k.pid, "setgroups", "deny") && !put(k.pid, "gid_map", "0 1234 1"), "one's own id: %s", strerror(errno));
		CHECK(put(1, "setgroups", "deny") == EACCES, "setgroups of the first namespace opened for writing");
		int fd = pid_open(o.pid, "uid_map", O_WRONLY);
		CHECK(fd >= 0, "opening uid_map: %s", strerror(errno));
		int s[3] = { fd, k.pid, o.pid };
		if (write(p[1], s, sizeof s) != sizeof s) r = 1;
		pause();
		_exit(r);
	}
	int s[3] = { -1, 0, 0 };
	if (read(p[0], s, sizeof s) == sizeof s) {
		int pfd = (int)syscall(434 /* pidfd_open */, c, 0), fd = (int)syscall(438 /* pidfd_getfd */, pfd, s[0], 0);
		CHECK(fd >= 0, "taking the descriptor: %s", strerror(errno));
		if (fd >= 0) CHECK(write(fd, "0 0 1", 5) == -1 && errno == EPERM, "root wrote a map through a user's descriptor (errno %d)", errno);
		close(fd);
		close(pfd);
	}
	kill(s[1], SIGKILL);
	kill(s[2], SIGKILL);
	kill(c, SIGKILL);
	waitpid(c, NULL, 0);
}

static int nest_unmapped(void *arg)
{
	(void)arg;
	return unshare(CLONE_NEWUSER) == -1 && errno == EPERM ? 0 : 1;
}

/* who may make a namespace at all, and give it the parent's uid 0: that takes
 * CAP_SETFCAP there */
static void root_mapped(void)
{
	kid_t k = kid(nest_unmapped, NULL);
	CHECK(kid_run(&k) == 0, "a process whose ids have no name made a user namespace");
	kid_end(&k);
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
		struct __user_cap_data_struct d[2];
		syscall(SYS_capget, &h, d);
		d[0].effective &= ~(1u << CAP_SETFCAP);
		syscall(SYS_capset, &h, d);
		kid_t q = kid(NULL, NULL);
		CHECK(put(q.pid, "uid_map", "0 0 1") == EPERM, "the parent's root was mapped without CAP_SETFCAP");
		CHECK(!put(q.pid, "uid_map", "0 1 1"), "another id without CAP_SETFCAP: %s", strerror(errno));
		kid_end(&q);
		_exit(0);
	}
	waitpid(c, NULL, 0);
}

static unsigned long long status_caps(const char *key)
{
	const char *p = strstr(get(getpid(), "status"), key);
	return p ? strtoull(p + strlen(key), NULL, 16) : ~0ull;
}

/* what an exec left: want 'n' nothing, 'a' all, 'p' permitted alone */
static int after_exec(char want)
{
	unsigned long long prm = status_caps("CapPrm:"), eff = status_caps("CapEff:");
	int ok = want == 'n' ? !prm && !eff : want == 'a' ? prm > 0xffffffffull && eff == prm : prm > 0xffffffffull && !eff;
	if (!ok) printf("FAIL after an exec that should leave %s: CapPrm %llx CapEff %llx, uid %d euid %d\n",
	                want == 'n' ? "nothing" : want == 'a' ? "all" : "the permitted set", prm, eff, (int)getuid(), (int)geteuid());
	return !ok;
}

static int exec_as(void *arg)
{
	fflush(stdout);
	pid_t c = fork();
	int st = -1;
	if (!c) {
		execl("/proc/self/exe", "test_idmap", (char *)arg, (char *)NULL);
		_exit(9);
	}
	waitpid(c, &st, 0);
	return st;
}

static void execs(void)
{
	kid_t k = kid(exec_as, "n");
	CHECK(!put(k.pid, "uid_map", "200 0 1") && !put(k.pid, "gid_map", "200 0 1"), "mapping root as 200: %s", strerror(errno));
	CHECK(kid_run(&k) == 0, "exec by the machine's root under another name");
	kid_end(&k);
	k = kid(exec_as, "a");
	CHECK(!put(k.pid, "uid_map", "0 0 1") && !put(k.pid, "gid_map", "0 0 1"), "mapping root as root: %s", strerror(errno));
	CHECK(kid_run(&k) == 0, "exec by a namespace's root");
	kid_end(&k);
	k = kid(exec_as, "n");
	CHECK(kid_run(&k) == 0, "exec with no map");
	kid_end(&k);
	fflush(stdout);
	pid_t c = fork();
	if (!c) {
		if (setresuid(0, 1234, 1234)) _exit(8);
		execl("/proc/self/exe", "test_idmap", "p", (char *)NULL);
		_exit(9);
	}
	int st;
	waitpid(c, &st, 0);
	CHECK(st == 0, "exec with root as the real uid alone: %x", st);
}

int main(int argc, char **argv)
{
	if (argc > 1) return after_exec(argv[1][0]);
	fails = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
	umask(0);
	text_rules();
	many_lines(5, 0);
	many_lines(6, 0);
	many_lines(340, 0);
	many_lines(341, EINVAL);
	views();
	below();
	unprivileged();
	root_mapped();
	execs();
	if (!*fails) puts("OK");
	return *fails != 0;
}
