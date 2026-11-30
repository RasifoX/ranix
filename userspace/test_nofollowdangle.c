// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* open(O_NOFOLLOW) on a symlink is ELOOP whether or not the link resolves, as
 * Linux; Ranix said ENOENT for a dangling one (LTP openat02: a relative target
 * that points nowhere). O_PATH|O_NOFOLLOW opens the link itself, and
 * O_CREAT|O_EXCL|O_NOFOLLOW on it is EEXIST. Usage: test_nofollowdangle DIR. OK. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char good[256], bad[256], file[256];
	snprintf(file, sizeof file, "%s/nofollow-file", dir);
	snprintf(good, sizeof good, "%s/nofollow-good", dir);
	snprintf(bad, sizeof bad, "%s/nofollow-dangling", dir);
	unlink(file); unlink(good); unlink(bad);
	int f = open(file, O_CREAT | O_WRONLY, 0644);
	if (f < 0 || symlink("nofollow-file", good) || symlink("nowhere/nofollow-file", bad)) { puts("FAIL setup"); return 1; }
	close(f);
	if (open(good, O_RDONLY | O_NOFOLLOW) != -1 || errno != ELOOP) { printf("FAIL O_NOFOLLOW on a link: errno %d, want ELOOP\n", errno); return 1; }
	if (open(bad, O_RDONLY | O_NOFOLLOW) != -1 || errno != ELOOP) { printf("FAIL O_NOFOLLOW on a dangling link: errno %d, want ELOOP\n", errno); return 1; }
	int p = open(bad, O_PATH | O_NOFOLLOW);
	if (p < 0) { printf("FAIL O_PATH|O_NOFOLLOW on a dangling link: errno %d\n", errno); return 1; }
	close(p);
	if (open(bad, O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY, 0644) != -1 || errno != EEXIST) { printf("FAIL O_CREAT|O_EXCL on a dangling link: errno %d, want EEXIST\n", errno); return 1; }
	if (open(bad, O_RDONLY) != -1 || errno != ENOENT) { printf("FAIL plain open of a dangling link: errno %d, want ENOENT\n", errno); return 1; }
	unlink(file); unlink(good); unlink(bad);
	puts("OK");
	return 0;
}
