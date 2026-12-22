/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* open with O_NOFOLLOW, O_PATH | O_NOFOLLOW or O_CREAT | O_EXCL never goes past a
 * last name that is a link, in one look at that name (Linux's LOOKUP_FOLLOW).
 *	still	what each says of a link to a file, to a directory and to nothing, of
 *		"link/", and of a link of /proc
 *	turns	the name is now a file, now a link to another file, now again the file,
 *		while it is opened: it is the file or the refusal, never the other file
 *	made	the same with a link to nothing and O_CREAT: nothing is made behind it
 * test_openlast [seconds a stage]. Prints FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#ifndef RENAME_EXCHANGE
#define RENAME_EXCHANGE 2
#endif

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

static double now(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

static void put(const char *name, const char *text)
{
	int fd = open(name, O_CREAT | O_TRUNC | O_WRONLY, 0644);
	if (fd < 0 || write(fd, text, strlen(text)) != (ssize_t)strlen(text)) { printf("FAIL %s: %s\n", name, strerror(errno)); exit(1); }
	close(fd);
}

static ino_t ino(int fd)
{
	struct stat st;
	return fd >= 0 && !fstat(fd, &st) ? st.st_ino : 0;
}

/* open's errno, 0 when it opened (and is closed again) */
static int err(const char *name, int flags)
{
	int fd = open(name, flags, 0644);
	if (fd < 0) return errno;
	close(fd);
	return 0;
}

static void still(void)
{
	struct stat st;
	char b[64];
	CHECK(err("lf", O_RDONLY | O_NOFOLLOW) == ELOOP, "still: a link to a file: %s", strerror(errno));
	CHECK(err("ln", O_RDONLY | O_NOFOLLOW) == ELOOP, "still: a link to nothing: %s", strerror(errno));
	CHECK(err("ld", O_RDONLY | O_NOFOLLOW) == ELOOP, "still: a link to a directory: %s", strerror(errno));
	CHECK(err("ld", O_RDONLY | O_NOFOLLOW | O_DIRECTORY) == ENOTDIR, "still: the same with O_DIRECTORY: %s", strerror(errno));
	CHECK(err("ld/", O_RDONLY | O_NOFOLLOW) == 0, "still: \"link/\": %s", strerror(errno));
	CHECK(err("ld/in", O_RDONLY | O_NOFOLLOW) == 0, "still: a link on the way: %s", strerror(errno));
	CHECK(err("f", O_RDONLY | O_NOFOLLOW) == 0, "still: a file: %s", strerror(errno));
	CHECK(err("ln", O_RDWR | O_CREAT | O_NOFOLLOW) == ELOOP, "still: O_CREAT: %s", strerror(errno));
	CHECK(err("ln", O_RDWR | O_CREAT | O_EXCL) == EEXIST, "still: O_EXCL, a link to nothing: %s", strerror(errno));
	CHECK(err("lf", O_RDWR | O_CREAT | O_EXCL) == EEXIST, "still: O_EXCL, a link to a file: %s", strerror(errno));
	CHECK(err("ln", O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW) == EEXIST, "still: O_EXCL and O_NOFOLLOW: %s", strerror(errno));
	CHECK(stat("nothing", &st) == -1 && errno == ENOENT, "still: a file was made behind the link");
	CHECK(err("/proc/self/exe", O_RDONLY | O_NOFOLLOW) == ELOOP, "still: a link of /proc: %s", strerror(errno));
	CHECK(err("/proc/self/ns/mnt", O_RDONLY | O_NOFOLLOW) == ELOOP, "still: a namespace's link: %s", strerror(errno));
	static const char *const links[] = { "lf", "ln", "/proc/self/exe" };
	for (int i = 0; i < 3; i++) {
		int fd = open(links[i], O_PATH | O_NOFOLLOW);
		CHECK(fd >= 0 && !fstat(fd, &st) && S_ISLNK(st.st_mode), "still: O_PATH of %s is not the link: %s", links[i], strerror(errno));
		CHECK(readlinkat(fd, "", b, sizeof b) > 0, "still: readlinkat of %s: %s", links[i], strerror(errno));
		close(fd);
		CHECK(err(links[i], O_PATH | O_NOFOLLOW | O_DIRECTORY) == ENOTDIR, "still: O_PATH and O_DIRECTORY of %s: %s", links[i], strerror(errno));
	}
	int fd = open("lf", O_PATH | O_NOFOLLOW);
	char p[64], cwd[256] = "", want[300];
	snprintf(p, sizeof p, "/proc/self/fd/%d", fd);
	ssize_t n = readlink(p, b, sizeof b - 1);
	b[n > 0 ? n : 0] = 0;
	if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
	snprintf(want, sizeof want, "%s/lf", cwd);
	CHECK(!strcmp(b, want), "still: the O_PATH descriptor's name is \"%s\", want \"%s\"", b, want);
	close(fd);
}

/* ── turns ── */
static volatile int stop;
static void *turner(void *other)
{
	while (!stop) syscall(SYS_renameat2, AT_FDCWD, "n", AT_FDCWD, (const char *)other, RENAME_EXCHANGE);
	return NULL;
}

static void turns(double secs)
{
	int a = open("f", O_RDONLY), b = open("g", O_RDONLY);
	ino_t own = ino(a), other = ino(b);
	long opened = 0, refused = 0, past = 0, odd = 0, ppast = 0, links = 0;
	pthread_t t;
	put("n", "own");
	int nfd = open("n", O_RDONLY);
	own = ino(nfd);
	unlink("m");
	if (symlink("g", "m")) { CHECK(0, "turns: symlink: %s", strerror(errno)); return; }
	stop = 0;
	pthread_create(&t, NULL, turner, "m");
	for (double end = now() + secs; now() < end; ) {
		int fd = open("n", O_RDONLY | O_NOFOLLOW);
		if (fd < 0) { if (errno == ELOOP) refused++; else odd++; }
		else if (ino(fd) == own) opened++;
		else if (ino(fd) == other) past++;
		else odd++;
		if (fd >= 0) close(fd);
		fd = open("n", O_PATH | O_NOFOLLOW);
		struct stat st = { 0 };
		if (fd < 0 || fstat(fd, &st)) odd++;
		else if (S_ISLNK(st.st_mode)) links++;
		else if (st.st_ino == other) ppast++;
		if (fd >= 0) close(fd);
	}
	stop = 1;
	pthread_join(t, NULL);
	CHECK(!past, "turns: O_NOFOLLOW opened the file behind the link %ld times (%ld opened, %ld refused)", past, opened, refused);
	CHECK(!ppast, "turns: O_PATH with O_NOFOLLOW gave the file behind the link %ld times (the link %ld times)", ppast, links);
	CHECK(!odd, "turns: %ld opens were neither", odd);
	CHECK(opened && refused && links, "turns: nothing turned: %ld opened, %ld refused, %ld links", opened, refused, links);
	close(a); close(b); close(nfd);
}

static void made(double secs)
{
	struct stat st;
	long n = 0, past = 0, odd = 0;
	pthread_t t;
	unlink("n"); unlink("m");
	put("n", "own");
	if (symlink("nothing", "m")) { CHECK(0, "made: symlink: %s", strerror(errno)); return; }
	stop = 0;
	pthread_create(&t, NULL, turner, "m");
	for (double end = now() + secs; now() < end; n++) {
		int e = err("n", O_RDWR | O_CREAT | O_NOFOLLOW);
		if (e && e != ELOOP) odd++;
		e = err("n", O_RDWR | O_CREAT | O_EXCL);
		if (e != EEXIST) odd++;
		if (!stat("nothing", &st)) { past++; unlink("nothing"); }
	}
	stop = 1;
	pthread_join(t, NULL);
	CHECK(!past, "made: a file was made behind the link %ld times of %ld", past, n);
	CHECK(!odd, "made: %ld of %ld opens said something else (last: %s)", odd, n, strerror(errno));
}

int main(int argc, char **argv)
{
	double secs = argc > 1 && atof(argv[1]) > 0 ? atof(argv[1]) : 2;
	char dir[] = "/tmp/openlast.XXXXXX";
	setvbuf(stdout, NULL, _IOLBF, 0);
	if (!mkdtemp(dir) || chdir(dir)) { printf("FAIL %s: %s\n", dir, strerror(errno)); return 1; }
	put("f", "file");
	put("g", "other");
	mkdir("d", 0755);
	put("d/in", "in");
	if (symlink("f", "lf") || symlink("nothing", "ln") || symlink("d", "ld")) { printf("FAIL symlink: %s\n", strerror(errno)); return 1; }
	still();
	turns(secs);
	made(secs);
	static const char *const left[] = { "f", "g", "n", "m", "lf", "ln", "ld", "d/in", "nothing" };
	for (unsigned i = 0; i < sizeof left / sizeof *left; i++) unlink(left[i]);
	rmdir("d");
	if (!chdir("/")) rmdir(dir);
	puts(fails ? "FAIL" : "OK");
	return fails ? 100 : 0;
}
