/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The system's name as the boot line asked for it: ranix.uname=linux makes it
 * "Linux", nothing or ranix.uname=ranix leaves "Ranix". uname, ostype and a
 * program started by fork and exec all say the same, and the version still
 * names Ranix. On Linux it is "Linux" with no such option. OK when all agree. */
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); fails++; } } while (0)

static void slurp(const char *path, char *b, size_t n)
{
	int fd = open(path, O_RDONLY);
	ssize_t r = fd < 0 ? 0 : read(fd, b, n - 1);
	b[r > 0 ? r : 0] = '\0';
	b[strcspn(b, "\n")] = '\0';
	if (fd >= 0) close(fd);
}

int main(int argc, char **argv)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	struct utsname u;
	uname(&u);
	if (argc > 2) return strcmp(u.sysname, argv[2]) != 0;
	if (access("/proc/self", F_OK) != 0) mount("proc", "/proc", "proc", 0, NULL);
	char line[1024], ostype[64];
	slurp("/proc/cmdline", line, sizeof(line));
	slurp("/proc/sys/kernel/ostype", ostype, sizeof(ostype));
	int ranix = strstr(u.version, "Ranix") != NULL;
	const char *want = !ranix || strstr(line, "ranix.uname=linux") ? "Linux" : "Ranix";
	CHECK(!strcmp(u.sysname, want), "uname says %s, not %s", u.sysname, want);
	CHECK(!strcmp(ostype, want), "ostype says %s, not %s", ostype, want);
	pid_t p = fork();
	if (p == 0) {
		execl("/proc/self/exe", argv[0], "name", want, (char *)NULL);
		_exit(2);
	}
	int st = 0;
	waitpid(p, &st, 0);
	CHECK(st == 0, "a program started from here: status 0x%x", st);
	if (!fails) printf("OK\n");
	return fails ? 1 : 0;
}
