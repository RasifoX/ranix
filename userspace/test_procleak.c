/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* A /proc/PID lookup builds an uncached inode for the walk. Every syscall that
 * walked there and did not open the file used to leave that inode behind:
 * symlink, readlink, unlink, rename, stat, access and two walks in one call. A
 * fuzzer left thousands. Here each of those runs 2000 times, failing as it
 * must, and the kernel's live kmalloc count (/proc/vmstat kmalloc_live) has to
 * come back to where it was. Opens and closes run alongside: the inode an open
 * keeps must outlive the syscall, and one freed by a failed open must not be
 * freed twice. Then walks that end without a file.
 * Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static long live(void)
{
	FILE *f = fopen("/proc/vmstat", "r");
	char line[160];
	long r = -1;
	if (!f) return -1;
	while (fgets(line, sizeof line, f))
		if (!strncmp(line, "kmalloc_live ", 13)) r = atol(line + 13);
	fclose(f);
	return r;
}

static void round_once(void)
{
	char b[256];
	struct stat st;
	(void)!symlink("x", "/proc/self/status");            /* EEXIST */
	(void)!readlink("/proc/self/status", b, sizeof b);  /* EINVAL: not a link */
	(void)!unlink("/proc/self/status");                 /* EACCES/EPERM */
	(void)!rename("/proc/self/status", "/proc/self/x"); /* two walks, both volatile */
	(void)!stat("/proc/self/status/x", &st);            /* ENOTDIR past a /proc file */
	(void)!access("/proc/self/fd/0", R_OK);
	(void)!stat("/proc/self/mem", &st);
	(void)!mkdir("/proc/self/fd/new", 0700);            /* ENOENT/EACCES */
	int fd = open("/proc/self/status", O_RDONLY);       /* kept past the syscall */
	if (fd >= 0) {
		(void)!read(fd, b, sizeof b);
		(void)!fstatat(fd, "", &st, AT_EMPTY_PATH);
		close(fd);
	}
	fd = open("/proc/self/status", O_WRONLY | O_TRUNC);   /* refused (or, as root, allowed): either way its own */
	if (fd >= 0) close(fd);
}

static int walk_is(const char *path, int want)
{
	struct stat st;
	return stat(path, &st) == -1 && errno == want;
}

/* 0, or the number of the walk that got another answer. */
static int refused_once(void)
{
	static char name[320] = "/proc/self/";
	if (!name[11]) memset(name + 11, 'n', 300);
	if (!walk_is("/proc/1/cwd/x", EACCES)) return 1;   /* another's link, on the way */
	if (!walk_is("/proc/1/exe", EACCES)) return 2;     /* and at the end */
	if (!walk_is("/proc/1/fd/0", EACCES)) return 3;
	if (!walk_is(name, ENAMETOOLONG) && errno != ENOENT) return 4;   /* ENOENT: Linux's procfs has no limit */
	/* given up at the 41st link: each of the circle's links in its turn */
	return walk_is("l0", ELOOP) && walk_is("l1", ELOOP) && walk_is("l2", ELOOP) ? 0 : 5;
}

/* rounds of refused_once, as another user. */
static int refused(int rounds)
{
	int st;
	pid_t p = fork();
	if (p == 0) {
		int bad = setresgid(65534, 65534, 65534) || setresuid(65534, 65534, 65534) ? 9 : 0;
		while (!bad && rounds-- > 0) bad = refused_once();
		_exit(bad);
	}
	if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st)) return 8;
	return WEXITSTATUS(st);
}

static int test_refused(void)
{
	char dir[] = "/tmp/procleakXXXXXX";
	if (!mkdtemp(dir) || chmod(dir, 0755) || chdir(dir) ||
	    symlink("/proc/self/cwd/l0", "l0") || symlink("l0", "l1") || symlink("l1", "l2")) {
		printf("FAIL no directory of links: %s\n", strerror(errno));
		return 1;
	}
	int bad = refused(50);
	long before = live();
	if (!bad) bad = refused(2000);
	long after = live();
	unlink("l0"); unlink("l1"); unlink("l2");
	(void)!chdir("/");
	rmdir(dir);
	if (bad) printf("FAIL refused walk %d got another answer\n", bad);
	else if (after - before > 300)
		printf("FAIL kmalloc_live %ld -> %ld (+%ld) after 2000 rounds of refused walks\n",
		       before, after, after - before);
	else return 0;
	return 1;
}

int main(void)
{
	int fails = 0;
	for (int i = 0; i < 50; i++) round_once();           /* caches, slab pages */
	long before = live();
	for (int i = 0; i < 2000; i++) round_once();
	long after = live();
	if (before < 0 || after < 0) { printf("FAIL no kmalloc_live in /proc/vmstat\n"); return 1; }
	/* 2000 rounds of 10 walks each leaked 20000+ blocks; allow scheduling noise */
	if (after - before > 300) {
		printf("FAIL kmalloc_live %ld -> %ld (+%ld) after 2000 rounds of failing /proc calls\n",
		       before, after, after - before);
		fails++;
	}
	fails += test_refused();
	if (chdir("/proc/self") == 0) { (void)!chdir("/"); }   /* a cwd under /proc: refused or held, never freed early */
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
