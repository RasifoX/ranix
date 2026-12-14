/* SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 *
 * The nsfs ioctls on /proc/self/ns/<kind>, as Linux: NS_GET_NSTYPE gives the
 * CLONE_NEW* flag of each kind (Linux 4.11, measured on 5.15); NS_GET_ID
 * (6.18) gives the initial namespaces' fixed ids (nsfs.h: IPC 1, UTS 2, USER
 * 3, PID 4, CGROUP 5, NET 7, MNT 8) and NS_GET_MNTNS_ID the same for the
 * mount namespace, EINVAL on another kind. Older kernels answer the id
 * ioctls ENOTTY, which this accepts. systemd 262's machine-id-commit stopped
 * at NS_GET_NSTYPE: ENOTTY. Run in the initial namespaces.
 * FAIL lines, then OK or FAIL. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define NS_GET_NSTYPE   0xb703
#define NS_GET_MNTNS_ID 0x8008b705UL
#define NS_GET_ID       0x8008b70dUL

int main(void)
{
	int bad = 0;
	struct { const char *k; int type; uint64_t id; } t[] = {
		{ "ipc", CLONE_NEWIPC, 1 }, { "uts", CLONE_NEWUTS, 2 }, { "user", CLONE_NEWUSER, 3 },
		{ "pid", CLONE_NEWPID, 4 }, { "cgroup", CLONE_NEWCGROUP, 5 }, { "net", CLONE_NEWNET, 7 },
		{ "mnt", CLONE_NEWNS, 8 },
	};
	for (unsigned i = 0; i < sizeof t / sizeof t[0]; i++) {
		char p[64]; snprintf(p, sizeof p, "/proc/self/ns/%s", t[i].k);
		int fd = open(p, O_RDONLY | O_CLOEXEC);
		if (fd < 0) { printf("note: no %s\n", p); continue; }
		int ty = ioctl(fd, NS_GET_NSTYPE);
		if (ty != t[i].type) { printf("FAIL %s: NS_GET_NSTYPE %d, want %d\n", t[i].k, ty, t[i].type); bad = 1; }
		uint64_t id = 0;
		if (ioctl(fd, NS_GET_ID, &id) == 0) {
			if (id != t[i].id) { printf("FAIL %s: NS_GET_ID %llu, want %llu\n", t[i].k, (unsigned long long)id, (unsigned long long)t[i].id); bad = 1; }
		} else if (errno != ENOTTY && errno != EINVAL) { printf("FAIL %s: NS_GET_ID errno %d\n", t[i].k, errno); bad = 1; }
		int r = ioctl(fd, NS_GET_MNTNS_ID, &id);
		if (t[i].type == CLONE_NEWNS) {
			if (r == 0 && id != 8) { printf("FAIL mnt: NS_GET_MNTNS_ID %llu\n", (unsigned long long)id); bad = 1; }
		} else if (r == 0) { printf("FAIL %s: NS_GET_MNTNS_ID answered on another kind\n", t[i].k); bad = 1; }
		close(fd);
	}
	printf("%s\n", bad ? "FAIL" : "OK");
	return bad;
}
