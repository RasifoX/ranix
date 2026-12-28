/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Names of the full NAME_MAX (255) bytes through rename and renameat2: the new
 * name is found as given, no shorter one is, and a removed name is gone.
 * rename(2), renameat2(2). Arguments: directories to try, /tmp if none. */
#define _GNU_SOURCE
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/syscall.h>

static int bad;
static void is(const char *what, int len, int got, int want)
{
	if (got == want) return;
	printf("FAIL: %s, %d bytes: %s, expected %s\n", what, len, got ? strerror(got) : "ok", want ? strerror(want) : "ok");
	bad = 1;
}
static int look(const char *p) { struct stat st; return lstat(p, &st) ? errno : 0; }

static void one(int len, int dir, int xchg)
{
	char n[256], cut[256];
	memset(n, 'n', len); n[len] = 0;
	memcpy(cut, n, len); cut[len - 1] = 0;
	if (dir) { mkdir("a", 0755); if (xchg) mkdir(n, 0755); }
	else { close(open("a", O_CREAT | O_RDWR, 0644)); if (xchg) close(open(n, O_CREAT | O_RDWR, 0644)); }
	look("a"); look(n);                     /* both names looked up before */
	int r = xchg ? syscall(SYS_renameat2, AT_FDCWD, "a", AT_FDCWD, n, 2) : rename("a", n);
	if (r) { if (xchg && errno == EINVAL) { rmdir("a"); unlink("a"); rmdir(n); unlink(n); return; } is("rename", len, errno, 0); return; }
	is("the new name", len, look(n), 0);
	is("a shorter name", len, look(cut), ENOENT);
	is("the old name", len, look("a"), xchg ? 0 : ENOENT);
	is("remove", len, (dir ? rmdir(n) : unlink(n)) ? errno : 0, 0);
	is("the removed name", len, look(n), ENOENT);
	is("the shorter name after it", len, look(cut), ENOENT);
	is("make it again", len, mkdir(n, 0755) ? errno : 0, 0);
	is("remove it again", len, rmdir(n) ? errno : 0, 0);
	if (xchg) is("remove the other", len, (dir ? rmdir("a") : unlink("a")) ? errno : 0, 0);
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc || i == 1; i++) {
		const char *base = i < argc ? argv[i] : "/tmp";
		char d[300];
		snprintf(d, sizeof d, "%s/longname.%d", base, getpid());
		if (mkdir(d, 0755) || chdir(d)) { printf("FAIL: %s: %s\n", d, strerror(errno)); return 1; }
		for (int len = 253; len <= 255; len++)
			for (int k = 0; k < 4; k++) one(len, k & 1, k >> 1);
		if (chdir("/") || rmdir(d)) { printf("FAIL: rmdir %s: %s\n", d, strerror(errno)); bad = 1; }
	}
	printf(bad ? "FAIL\n" : "OK\n");
	return bad;
}
