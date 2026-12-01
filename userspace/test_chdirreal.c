// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* chdir through a symlink to a directory: getcwd reads back the directory's
 * own path, links resolved, as Linux; Ranix kept the link's path (LTP
 * getcwd03). Usage: test_chdirreal DIR. OK. */
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	const char *dir = argc > 1 ? argv[1] : "/tmp";
	char d[256], l[256], want[PATH_MAX], got[PATH_MAX];
	snprintf(d, sizeof d, "%s/chdirreal-dir", dir);
	snprintf(l, sizeof l, "%s/chdirreal-link", dir);
	unlink(l); rmdir(d);
	if (mkdir(d, 0755) || symlink("chdirreal-dir", l)) { puts("FAIL setup"); return 1; }
	if (chdir(d) || !getcwd(want, sizeof want)) { puts("FAIL chdir dir"); return 1; }
	if (chdir(l) || !getcwd(got, sizeof got)) { puts("FAIL chdir link"); return 1; }
	if (strcmp(want, got)) { printf("FAIL getcwd after chdir through a link: [%s], want [%s]\n", got, want); return 1; }
	if (chdir("/")) return 1;
	unlink(l); rmdir(d);
	puts("OK");
	return 0;
}
