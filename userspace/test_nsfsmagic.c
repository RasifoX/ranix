/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * fstatfs of a /proc/self/ns/<kind> file says NSFS_MAGIC (0x6e736673), as
 * Linux: the namespace files belong to nsfs, not procfs. systemd 262 checks
 * this of the namespace fd it returns to; machine-id-commit failed with
 * EUCLEAN ("Failed to switch back to initial mount namespace") on Arch.
 * The initial mount and network namespaces' inode numbers are Linux 6.18's
 * MNT_NS_INIT_INO 0xEFFFFFF8 and NET_NS_INIT_INO 0xEFFFFFF9 (checked when
 * run in the initial namespaces, as the suite does). Measured on Linux 5.15
 * for the magic. FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <unistd.h>

int main(int argc, char **argv)
{
	int bad = 0;
	const char *kinds[] = { "mnt", "net", "uts", "ipc", "pid", "user", "cgroup" };
	for (unsigned i = 0; i < sizeof kinds / sizeof kinds[0]; i++) {
		char p[64]; snprintf(p, sizeof p, "/proc/self/ns/%s", kinds[i]);
		int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0) { printf("note: no %s\n", p); continue; }
		struct statfs sf;
		if (fstatfs(fd, &sf) || (unsigned long)sf.f_type != 0x6e736673UL) {
			printf("FAIL %s: f_type %lx, want nsfs 6e736673\n", kinds[i], (unsigned long)sf.f_type); bad = 1;
		}
		close(fd);
	}
	if (argc > 1 && !strcmp(argv[1], "init")) {
		struct stat st;
		if (stat("/proc/self/ns/mnt", &st) == 0 && st.st_ino != 0xEFFFFFF8UL) { printf("FAIL mnt ns ino %lx\n", (unsigned long)st.st_ino); bad = 1; }
		if (stat("/proc/self/ns/net", &st) == 0 && st.st_ino != 0xEFFFFFF9UL) { printf("FAIL net ns ino %lx\n", (unsigned long)st.st_ino); bad = 1; }
	}
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
