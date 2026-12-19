// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /sys/module, as Linux shows built-in modules there: one directory per
 * module, and a built-in one has no initstate file (kmod's
 * kmod_module_get_initstate reads exactly that as "builtin"; a loaded module
 * says "live" there). Every listed name opens as a directory, a name not
 * listed is ENOENT, and loop, built in on Ranix and in Debian's and Ubuntu's
 * kernels, is there without initstate. Ranix's /sys/module was empty, so
 * modprobe and scripts testing /sys/module/NAME found no driver at all. OK. */
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define FAIL(...) do { printf("FAIL " __VA_ARGS__); putchar('\n'); return 1; } while (0)

int main(void)
{
	DIR *d = opendir("/sys/module");
	if (!d) FAIL("opendir /sys/module: %s", strerror(errno));
	int n = 0, loop = 0;
	struct dirent *e;
	while ((e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		char p[300];
		struct stat st;
		snprintf(p, sizeof p, "/sys/module/%s", e->d_name);
		if (stat(p, &st) || !S_ISDIR(st.st_mode)) FAIL("%s listed but not a directory: %s", p, strerror(errno));
		if (!strcmp(e->d_name, "loop")) loop = 1;
		n++;
	}
	closedir(d);
	if (!loop) FAIL("no /sys/module/loop among %d", n);
	if (access("/sys/module/loop/initstate", F_OK) == 0) FAIL("loop has an initstate: not built in");
	struct stat st;
	if (stat("/sys/module/ranix_no_such_module", &st) == 0 || errno != ENOENT) FAIL("unknown module: %s", strerror(errno));
	printf("OK\n");
	return 0;
}
