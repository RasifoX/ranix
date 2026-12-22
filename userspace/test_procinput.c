/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* /proc/bus/input: programs that predate /sys/class/input look a device's
 * event node up in "devices". Every eventN of /sys/class/input is there once,
 * with the ids, name and capabilities /sys gives, and no device is there that
 * /sys does not have, also when the text is longer than a page (ten uinput
 * devices); "handlers" gives evdev's first minor. Prints OK, or FAIL lines. */
#include <dirent.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int bad;
static char text[65536];

static int slurp(const char *path, char *b, size_t cap)
{
	FILE *f = fopen(path, "r");
	size_t n = f ? fread(b, 1, cap - 1, f) : 0;
	if (f) fclose(f);
	b[n] = 0;
	return f ? (int)n : -1;
}

static void sys_line(const char *ev, const char *file, char *b, size_t cap)
{
	char p[128];
	snprintf(p, sizeof p, "/sys/class/input/%s/device/%s", ev, file);
	if (slurp(p, b, cap) < 0) { printf("FAIL %s cannot be read\n", p); bad = 1; }
	b[strcspn(b, "\n")] = 0;
}

static void has(const char *para, const char *ev, const char *line)
{
	const char *at = strstr(para, line);
	if (at && (at == para || at[-1] == '\n')) return;
	printf("FAIL %s: no line \"%s\" in\n%s\n", ev, line, para);
	bad = 1;
}

static void device(const char *ev)
{
	char want[24], line[400], v[320], id[4][16];
	static char para[4096];
	const char *found = NULL;
	snprintf(want, sizeof want, "%s ", ev);
	for (const char *p = text; *p; ) {
		const char *end = strstr(p, "\n\n");
		size_t len = end ? (size_t)(end + 1 - p) : strlen(p);
		if (len >= sizeof para) len = sizeof para - 1;
		char one[4096], *h;
		memcpy(one, p, len);
		one[len] = 0;
		h = strstr(one, "\nH: Handlers=");
		if (h) h[1 + strcspn(h + 1, "\n")] = 0;
		if (h && strstr(h, want)) {
			if (found) { printf("FAIL %s is there twice\n", ev); bad = 1; }
			memcpy(para, p, len);
			para[len] = 0;
			found = p;
		}
		p = end ? end + 2 : p + strlen(p);
	}
	if (!found) { printf("FAIL %s is not in /proc/bus/input/devices\n", ev); bad = 1; return; }
	static const char *const ids[] = { "id/bustype", "id/vendor", "id/product", "id/version" };
	for (int i = 0; i < 4; i++) sys_line(ev, ids[i], id[i], sizeof id[i]);
	snprintf(line, sizeof line, "I: Bus=%s Vendor=%s Product=%s Version=%s\n", id[0], id[1], id[2], id[3]);
	has(para, ev, line);
	sys_line(ev, "name", v, sizeof v);
	snprintf(line, sizeof line, "N: Name=\"%s\"\n", v);
	has(para, ev, line);
	sys_line(ev, "phys", v, sizeof v);
	snprintf(line, sizeof line, "P: Phys=%s\n", v);
	has(para, ev, line);
	sys_line(ev, "capabilities/ev", v, sizeof v);
	snprintf(line, sizeof line, "B: EV=%s\n", v);
	has(para, ev, line);
	sys_line(ev, "capabilities/key", v, sizeof v);
	snprintf(line, sizeof line, "B: KEY=%s\n", v);
	if (strcmp(v, "0")) has(para, ev, line);
}

static void add_device(int n)
{
	struct uinput_user_dev u;
	int fd = open("/dev/uinput", O_RDWR);
	if (fd < 0) return;   /* the machine's own devices have to do */
	memset(&u, 0, sizeof u);
	snprintf(u.name, sizeof u.name, "h9 keyboard %d with a name that takes nearly all the room there is for one", n);
	u.id.bustype = 3; u.id.vendor = 0x1209; u.id.product = (unsigned short)n; u.id.version = 1;
	ioctl(fd, UI_SET_EVBIT, EV_KEY);
	for (int k = 1; k < 0x2ff; k += 3) ioctl(fd, UI_SET_KEYBIT, k);
	if (write(fd, &u, sizeof u) != sizeof u || ioctl(fd, UI_DEV_CREATE)) { perror("FAIL uinput"); bad = 1; }
	/* open until the test ends: the device goes with it */
}

int main(void)
{
	char h[1024];
	int nodes = 0, paras = 0, max = 0, n;
	for (int i = 0; i < 10; i++) add_device(i);
	usleep(200000);
	if (slurp("/proc/bus/input/devices", text, sizeof text) < 0) { puts("FAIL no /proc/bus/input/devices"); return 1; }
	DIR *d = opendir("/sys/class/input");
	for (struct dirent *e; d && (e = readdir(d)); ) {
		if (sscanf(e->d_name, "input%d", &n) == 1) max++;
		if (strncmp(e->d_name, "event", 5)) continue;
		nodes++;
		device(e->d_name);
	}
	if (d) closedir(d);
	for (const char *p = text; (p = strstr(p, "I: Bus=")); p++) paras++;
	if (paras != max) { printf("FAIL %d devices listed, /sys/class/input has %d\n", paras, max); bad = 1; }
	if (slurp("/proc/bus/input/handlers", h, sizeof h) < 0 || !strstr(h, " Name=evdev Minor=64\n")) {
		printf("FAIL handlers without evdev:\n%s", h);
		bad = 1;
	}
	if (!bad) printf("%s\n", nodes ? "OK" : "OK (SKIP: no input device)");
	return bad;
}
