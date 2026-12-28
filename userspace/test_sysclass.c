/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Every device of every class in /sys/class is a link to its directory below
 * /sys/devices, whose "subsystem" leads back to the class: how udev tells what a
 * device is. Without it a battery was a directory of files to a person and nothing
 * at all to the desktop. A word written to a device's "uevent" comes out of the
 * kernel's event socket with that directory and that class.
 * test_sysclass [CLASS...]: these must have a device here. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/netlink.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static int bad, devices, events;
#define FAIL(...) do { printf("FAIL " __VA_ARGS__); puts(""); bad++; } while (0)

/* the event of a write to path/uevent */
static void event(int nl, const char *real, const char *cls)
{
	char p[PATH_MAX + 16], b[4096], sub[80], dev[PATH_MAX + 16];
	snprintf(p, sizeof p, "%s/uevent", real);
	snprintf(sub, sizeof sub, "SUBSYSTEM=%s", cls);
	snprintf(dev, sizeof dev, "DEVPATH=%s", real + 4);
	int fd = open(p, O_WRONLY);
	if (fd < 0 || write(fd, "change", 6) != 6) { FAIL("%s: write: %s", p, strerror(errno)); if (fd >= 0) close(fd); return; }
	close(fd);
	struct pollfd pf = { nl, POLLIN, 0 };
	while (poll(&pf, 1, 1000) == 1) {
		ssize_t n = recv(nl, b, sizeof b - 1, 0);
		if (n <= 0) break;
		b[n] = 0;
		int s = 0, d = 0;
		for (char *k = b; k < b + n; k += strlen(k) + 1) { s |= !strcmp(k, sub); d |= !strcmp(k, dev); }
		if (d && s) { events++; return; }
		if (d) { FAIL("%s: the event is not of class %s", real, cls); return; }
	}
	FAIL("%s: no event came", real);
}

static int class_of(const char *cls, int nl)
{
	char dir[300], p[600], real[PATH_MAX], back[PATH_MAX], want[300];
	snprintf(dir, sizeof dir, "/sys/class/%s", cls);
	DIR *d = opendir(dir);
	if (!d) return 0;
	int n = 0;
	for (struct dirent *e; (e = readdir(d));) {
		struct stat st;
		if (e->d_name[0] == '.') continue;
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		if (lstat(p, &st)) { FAIL("%s: %s", p, strerror(errno)); continue; }
		if (S_ISREG(st.st_mode)) continue;      /* a class's own file */
		n++;
		if (!S_ISLNK(st.st_mode)) { FAIL("%s is no link", p); continue; }
		if (e->d_type != DT_LNK && e->d_type != DT_UNKNOWN) FAIL("%s is listed as no link", p);
		if (!realpath(p, real) || strncmp(real, "/sys/devices/", 13)) { FAIL("%s does not lead below /sys/devices", p); continue; }
		snprintf(p, sizeof p, "%.500s/subsystem", real);
		snprintf(want, sizeof want, "/sys/class/%s", cls);
		if (!realpath(p, back)) { FAIL("%s: %s", p, strerror(errno)); continue; }
		if (strcmp(back, want)) { if (strncmp(back, "/sys/bus/", 9)) FAIL("%s leads to %s", p, back); continue; }
		if (nl >= 0) event(nl, real, cls);
	}
	closedir(d);
	devices += n;
	return n;
}

int main(int argc, char **argv)
{
	int nl = -1;
	setvbuf(stdout, NULL, _IONBF, 0);
	if (!geteuid()) {
		struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
		int big = 1 << 20;
		nl = socket(AF_NETLINK, SOCK_DGRAM | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
		setsockopt(nl, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
		if (nl < 0 || bind(nl, (struct sockaddr *)&a, sizeof a)) { FAIL("event socket: %s", strerror(errno)); nl = -1; }
	}
	DIR *d = opendir("/sys/class");
	for (struct dirent *e; d && (e = readdir(d));) if (e->d_name[0] != '.') class_of(e->d_name, nl);
	if (!devices) FAIL("no device in /sys/class");
	for (int i = 1; i < argc; i++) {
		int f = bad, n = class_of(argv[i], -1);
		if (!n) FAIL("no device of class %s", argv[i]);
		bad = n ? f : bad;
	}
	printf("%d devices, %d events\n", devices, events);
	if (!bad) puts("OK");
	return bad != 0;
}
