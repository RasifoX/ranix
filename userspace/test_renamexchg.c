// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* renameat2 RENAME_EXCHANGE and RENAME_NOREPLACE in one step, as Linux, in the
 * directory given as argv[1] (tmpfs and ext2 in the suite). Two files trade
 * contents and inodes; a file and a directory trade kinds; directories in two
 * parents trade places with their .. and the parents' link counts following;
 * a directory cannot trade with its own child (EINVAL); a missing target is
 * ENOENT; a task standing in a traded directory follows it. NOREPLACE: EEXIST
 * over a name, a move otherwise. While one thread trades two names 3000 times,
 * another never finds either missing: Ranix did it as three renames through a
 * temporary name, so both could vanish for a moment. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)
#define XCHG 2
#define NOREP 1

static char B[256];
static char *P(const char *s) { static char r[4][512]; static int k; k = (k + 1) & 3; snprintf(r[k], sizeof r[k], "%s/%s", B, s); return r[k]; }
static int rn2(const char *a, const char *b, unsigned f) { return (int)syscall(SYS_renameat2, AT_FDCWD, a, AT_FDCWD, b, f) ? errno : 0; }
static void put(const char *p, const char *s) { int fd = open(p, O_CREAT | O_TRUNC | O_WRONLY, 0644); if (fd >= 0) { if (write(fd, s, strlen(s)) < 0) {} close(fd); } }
static char get(const char *p) { char c = 0; int fd = open(p, O_RDONLY); if (fd >= 0) { if (read(fd, &c, 1) < 0) c = 0; close(fd); } return c; }
static long ino(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long)st.st_ino; }
static long nl(const char *p) { struct stat st; return stat(p, &st) ? -1 : (long)st.st_nlink; }

static volatile int stop, missing;
static char ra[512], rb[512];   /* fixed before the watcher starts: P()'s buffers are not shared safely */
static void *watch(void *a)
{
	(void)a;
	struct stat st;
	while (!stop) {
		if (lstat(ra, &st) || lstat(rb, &st)) { missing++; }
	}
	return NULL;
}

int main(int argc, char **argv)
{
	snprintf(B, sizeof B, "%s/xchg.%d", argc > 1 ? argv[1] : "/tmp", getpid());
	if (mkdir(B, 0755)) FAIL("mkdir %s: %m", B);
	/* two files */
	put(P("a"), "A"); put(P("b"), "B");
	long ia = ino(P("a")), ib = ino(P("b"));
	int e = rn2(P("a"), P("b"), XCHG);
	if (e == EINVAL) FAIL("RENAME_EXCHANGE refused here (EINVAL)");
	if (e) FAIL("exchange two files: errno %d", e);
	if (get(P("a")) != 'B' || get(P("b")) != 'A' || ino(P("a")) != ib || ino(P("b")) != ia) FAIL("two files did not trade");
	/* a file and a directory */
	if (mkdir(P("d"), 0755)) FAIL("mkdir d");
	if ((e = rn2(P("a"), P("d"), XCHG))) FAIL("exchange file and dir: errno %d", e);
	struct stat st;
	if (stat(P("a"), &st) || !S_ISDIR(st.st_mode) || stat(P("d"), &st) || !S_ISREG(st.st_mode)) FAIL("file and dir did not trade kinds");
	/* across parents */
	if (mkdir(P("p1"), 0755) || mkdir(P("p2"), 0755) || mkdir(P("p1/x"), 0755) || mkdir(P("p2/y"), 0755)) FAIL("mkdir parents: errno %d", errno);
	put(P("p2/y/inner"), "I");
	put(P("p1/f"), "F");
	long n1 = nl(P("p1")), n2 = nl(P("p2"));
	if ((e = rn2(P("p1/x"), P("p2/y"), XCHG))) FAIL("exchange dirs across parents: errno %d", e);
	if (get(P("p1/x/inner")) != 'I') FAIL("p2/y did not arrive as p1/x");
	if (nl(P("p1")) != n1 || nl(P("p2")) != n2) FAIL("dir<->dir changed the parents' link counts");
	if ((e = rn2(P("p1/f"), P("p2/y"), XCHG))) FAIL("exchange file and dir across parents: errno %d", e);
	if (nl(P("p1")) != n1 + 1 || nl(P("p2")) != n2 - 1) FAIL("parents' link counts %ld/%ld, want %ld/%ld", nl(P("p1")), nl(P("p2")), n1 + 1, n2 - 1);
	if (ino(P("p1/f/..")) != ino(P("p1"))) FAIL("the moved directory's .. is not its new parent");
	if (get(P("p2/y")) != 'F') FAIL("the file did not arrive as p2/y");
	/* own child, missing target */
	if (mkdir(P("p1/f/c"), 0755)) FAIL("mkdir child");
	if ((e = rn2(P("p1/f"), P("p1/f/c"), XCHG)) != EINVAL) FAIL("exchange with its own child: errno %d, want EINVAL", e);
	if ((e = rn2(P("b"), P("nothere"), XCHG)) != ENOENT) FAIL("exchange with a missing name: errno %d, want ENOENT", e);
	/* NOREPLACE */
	if ((e = rn2(P("b"), P("d"), NOREP)) != EEXIST) FAIL("NOREPLACE over a name: errno %d, want EEXIST", e);
	if ((e = rn2(P("b"), P("b2"), NOREP)) || get(P("b2")) != 'A') FAIL("NOREPLACE to a free name: errno %d", e);
	/* the cwd follows */
	char here[1024], want[1024];
	if (chdir(P("p1/f/c"))) FAIL("chdir");
	if ((e = rn2(P("p1/f"), P("p2/y"), XCHG))) FAIL("exchange around the cwd: errno %d", e);
	snprintf(want, sizeof want, "%s", P("p2/y/c"));
	if (!getcwd(here, sizeof here) || strcmp(here, want)) FAIL("cwd %s, want %s", here, want);
	if (chdir("/")) FAIL("chdir /");
	/* no moment without a name */
	snprintf(ra, sizeof ra, "%s", P("ra"));
	snprintf(rb, sizeof rb, "%s", P("rb"));
	put(ra, "1"); put(rb, "2");
	pthread_t t;
	if (pthread_create(&t, NULL, watch, NULL)) FAIL("pthread_create");
	for (int i = 0; i < 3000; i++) if ((e = rn2(ra, rb, XCHG))) { stop = 1; pthread_join(t, NULL); FAIL("exchange %d: errno %d", i, e); }
	stop = 1;
	pthread_join(t, NULL);
	if (missing) FAIL("a watcher found a name missing %d times during the exchanges", missing);
	char cmd[600];
	snprintf(cmd, sizeof cmd, "rm -rf %s", B);
	if (system(cmd)) {}
	puts("OK");
	return 0;
}
