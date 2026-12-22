/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* The kernel's own directories in /dev take new names like any other: udev
 * makes by-path and by-id links beside the nodes in /dev/input, /dev/dri and
 * /dev/snd. The nodes themselves stay the kernel's. Runs as root on a devtmpfs
 * of its own, in /dev/input. Prints OK, or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

static int bad;

static void want(const char *what, int r, int err)
{
	int e = r < 0 ? errno : 0;
	if (e != err) { printf("FAIL %s: %s, want %s\n", what, strerror(e), strerror(err)); bad = 1; }
}

static int listed(const char *dir, const char *name)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	int n = 0;
	while (d && (e = readdir(d))) n += !strcmp(e->d_name, name);
	if (d) closedir(d);
	return n;
}

int main(void)
{
	char root[] = "/tmp/ddXXXXXX", t[64] = "", l[64];
	struct stat a, b;
	if (getuid()) { printf("SKIP: needs root\n"); return 0; }
	if (!mkdtemp(root) || mount("dev", root, "devtmpfs", 0, NULL) || chdir(root)) { perror("FAIL devtmpfs"); return 1; }
	const char *node = !stat("input/mice", &a) ? "mice" : "event0";
	if (stat("input/event0", &b) && *node == 'e') {
		printf("OK (SKIP: no input device)\n");
		umount2(root, MNT_DETACH);
		rmdir(root);
		return 0;
	}
	char to[16], full[32];
	snprintf(to, sizeof to, "../%s", node);
	snprintf(full, sizeof full, "input/%s", node);
	stat(full, &a);

	want("mkdir", mkdir("input/h9-path", 0755), 0);
	want("again", mkdir("input/h9-path", 0755), EEXIST);
	want("symlink in it", symlink(to, "input/h9-path/mouse"), 0);
	want("through the link", stat("input/h9-path/mouse", &b), 0);
	if (a.st_rdev != b.st_rdev) { printf("FAIL the link leads elsewhere\n"); bad = 1; }
	want("symlink beside the nodes", symlink(node, "input/h9-link"), 0);
	want("readlink", readlink("input/h9-link", t, sizeof t - 1), 0);
	if (strcmp(t, node)) { printf("FAIL the link reads \"%s\"\n", t); bad = 1; }
	if (listed("input", "h9-link") != 1 || listed("input", "h9-path") != 1 || listed("input", node) != 1) {
		printf("FAIL readdir: %d %d %d\n", listed("input", "h9-link"), listed("input", "h9-path"), listed("input", node));
		bad = 1;
	}
	want("not in /dev itself", access("h9-link", F_OK), ENOENT);
	snprintf(l, sizeof l, "/dev/input/h9-link");
	want("in every devtmpfs", readlink(l, t, sizeof t) == (int)strlen(node) ? 0 : -1, 0);
	want("over a node", symlink("x", full), EEXIST);
	want("mknod", mknod("input/h9-node", S_IFCHR | 0600, makedev(1, 3)), 0);
	want("rename as udev does", rename("input/h9-link", "input/h9-path/link"), 0);
	want("the old name", access("input/h9-link", F_OK), ENOENT);
	want("the new one", readlink("input/h9-path/link", t, sizeof t), 0);
	want("out to /dev", rename("input/h9-node", "h9-node"), 0);
	want("rmdir of a full one", rmdir("input/h9-path"), ENOTEMPTY);
	want("unlink", unlink("input/h9-path/link"), 0);
	want("unlink", unlink("input/h9-path/mouse"), 0);
	want("rmdir", rmdir("input/h9-path"), 0);
	want("made again", mkdir("input/h9-path", 0700), 0);
	want("empty now", access("input/h9-path/mouse", F_OK), ENOENT);
	want("rmdir", rmdir("input/h9-path"), 0);
	want("unlink", unlink("h9-node"), 0);
	if (listed("input", "h9-path")) { printf("FAIL still listed\n"); bad = 1; }
	chdir("/");
	umount(root);
	rmdir(root);
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
