// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* rename keeps kinds apart, as Linux: a file over a directory is EISDIR, a
 * directory over a file ENOTDIR, and both stay as they were; renaming a name
 * onto another name of the same file succeeds and leaves both. Ranix let the
 * filesystem replace the target (LTP rename05, rename07): a directory could
 * vanish under a file's name (tmpfs). Usage: test_renametype DIR... OK. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

static int check(const char *dir)
{
	char f[256], d[256], l[256];
	struct stat st;
	snprintf(f, sizeof f, "%s/rt-file", dir);
	snprintf(d, sizeof d, "%s/rt-dir", dir);
	snprintf(l, sizeof l, "%s/rt-link", dir);
	unlink(f); unlink(l); rmdir(d);
	int fd = open(f, O_CREAT | O_WRONLY, 0644);
	if (fd < 0 || mkdir(d, 0755)) { puts("FAIL setup"); return 1; }
	close(fd);
	if (rename(f, d) != -1 || errno != EISDIR) { printf("FAIL file over a directory: errno %d, want EISDIR\n", errno); return 1; }
	if (stat(d, &st) || !S_ISDIR(st.st_mode) || stat(f, &st) || !S_ISREG(st.st_mode)) { puts("FAIL file over a directory changed them"); return 1; }
	if (rename(d, f) != -1 || errno != ENOTDIR) { printf("FAIL directory over a file: errno %d, want ENOTDIR\n", errno); return 1; }
	if (stat(d, &st) || !S_ISDIR(st.st_mode) || stat(f, &st) || !S_ISREG(st.st_mode)) { puts("FAIL directory over a file changed them"); return 1; }
	if (link(f, l)) { puts("FAIL link"); return 1; }
	if (rename(f, l)) { printf("FAIL rename onto another name of the same file: errno %d\n", errno); return 1; }
	if (stat(f, &st) || stat(l, &st) || st.st_nlink != 2) { puts("FAIL same-file rename removed a name"); return 1; }
	unlink(f); unlink(l); rmdir(d);
	return 0;
}

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++)
		if (check(argv[i])) { printf("FAIL on %s\n", argv[i]); return 1; }
	puts("OK");
	return 0;
}
