/* SPDX-License-Identifier: EUPL-1.2 */
/* A mount inside another mounted filesystem shows in /proc/mounts and
 * /proc/self/mountinfo by its full path, as in Linux: the path walk stopped at
 * the outer filesystem's root, so a tmpfs on /tmp/x/a read as "/a" or was left
 * out. Prints OK. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/mount.h>

static int listed(const char *file, const char *path)
{
	FILE *f = fopen(file, "r");
	if (!f) return -1;
	char line[512], want[300];
	snprintf(want, sizeof want, " %s ", path);
	int n = 0;
	while (fgets(line, sizeof line, f)) if (strstr(line, want)) n++;
	fclose(f);
	return n;
}

int main(void)
{
	mkdir("/tmp/mn_outer", 0755);
	if (mount("tmpfs", "/tmp/mn_outer", "tmpfs", 0, NULL)) { printf("FAIL: mount outer\n"); return 1; }
	mkdir("/tmp/mn_outer/inner", 0755);
	if (mount("tmpfs", "/tmp/mn_outer/inner", "tmpfs", 0, NULL)) { printf("FAIL: mount inner\n"); return 1; }
	int bad = 0;
	const char *paths[] = { "/tmp/mn_outer", "/tmp/mn_outer/inner" };
	for (int i = 0; i < 2; i++) {
		int a = listed("/proc/mounts", paths[i]), b = listed("/proc/self/mountinfo", paths[i]);
		if (a != 1 || b != 1) { printf("FAIL: %s in /proc/mounts %d times, in mountinfo %d times, want 1\n", paths[i], a, b); bad = 1; }
	}
	umount("/tmp/mn_outer/inner");
	umount("/tmp/mn_outer");
	rmdir("/tmp/mn_outer");
	if (bad) return 1;
	printf("OK\n");
	return 0;
}
