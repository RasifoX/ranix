// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* Keyboards, mice and buttons as Linux's input subsystem shows them: one
 * /dev/input/eventN (13:64+N) per device, with what libevdev, udev's input_id
 * and libinput read:
 *  - names, ids, phys and capability bits: the PS/2 keyboard is Linux's "AT
 *    Translated Set 2 keyboard" (EV 120013, its inputK uevent byte for byte as
 *    Linux 5.15 writes it), the PS/2 mouse "PS/2 Generic Mouse" (EV 7, REL 3),
 *    ACPI's "Power Button" (EV 3, KEY_POWER); with "usb", a USB keyboard,
 *    mouse and tablet too (bus 3; QEMU's usb-kbd, usb-mouse, usb-tablet);
 *  - sysfs: /sys/class/input/eventN -> devices/.../inputK/eventN with dev,
 *    uevent (MAJOR 13, MINOR, DEVNAME), subsystem -> class/input, device/ with
 *    name and capabilities/ev; /sys/dev/char/13:M; /sys/class/input/mice;
 *    event0 (the desk's merged stream) has none;
 *  - a key written to /dev/input/rawkbd arrives on the keyboard's eventN only
 *    (MSC_SCAN, EV_KEY, SYN_REPORT; E0 keys with their own codes) and still on
 *    event0; EVIOCGRAB keeps it from event0 and from other readers;
 *  - EVIOCGREP 250/33, EVIOCSCLOCKID's times, a uevent on a write to the
 *    device's uevent file.
 * Root. Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/netlink.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf("\n"); fails++; } } while (0)

#define LBITS (8 * sizeof(long))
static int test_bit(const unsigned long *b, int n) { return (int)(b[n / LBITS] >> (n % LBITS) & 1); }

/* Linux 5.15's AT keyboard (a VM's i8042), from /sys/class/input/input1/uevent */
static const char *LINUX_KBD_UEVENT =
	"PRODUCT=11/1/1/ab41\nNAME=\"AT Translated Set 2 keyboard\"\nPHYS=\"isa0060/serio0/input0\"\n"
	"PROP=0\nEV=120013\nKEY=402000002 3803078f800d001 feffffdfffefffff fffffffffffffffe\n"
	"MSC=10\nLED=7\nMODALIAS=input:b0011v0001p0001eAB41-e0,1,4,11,14,k71,72,73,74,75,76,77,79,"
	"7A,7B,7C,7D,7E,7F,80,8C,8E,8F,9B,9C,9D,9E,9F,A3,A4,A5,A6,AC,AD,B7,B8,B9,C1,D9,E2,ram4,l0,1,2,sfw\n";

/* Linux 5.15's "Power Button" (measured), and the bare PS/2 mouse as psmouse
 * makes it (psmouse_apply_defaults: PROP_POINTER, BTN_LEFT/RIGHT, REL_X/Y;
 * ps2bare_detect: BTN_MIDDLE), in the layout measured on a VMMouse */
static const char *LINUX_PWR_UEVENT =
	"PRODUCT=19/0/1/0\nNAME=\"Power Button\"\nPHYS=\"LNXPWRBN/button/input0\"\nPROP=0\nEV=3\n"
	"KEY=10000000000000 0\nMODALIAS=input:b0019v0000p0001e0000-e0,1,k74,ramlsfw\n";
static const char *LINUX_MOUSE_UEVENT =
	"PRODUCT=11/2/1/0\nNAME=\"PS/2 Generic Mouse\"\nPHYS=\"isa0060/serio1/input0\"\nPROP=1\nEV=7\n"
	"KEY=70000 0 0 0 0\nREL=3\nMODALIAS=input:b0011v0002p0001e0000-e0,1,2,k110,111,112,r0,1,amlsfw\n";

typedef struct {
	int n, fd;
	char name[128];
	struct input_id id;
	unsigned long ev;
} dev_t_;

static dev_t_ devs[32];
static int ndev;

static int rd(const char *path, char *buf, size_t cap)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	ssize_t n = read(fd, buf, cap - 1);
	close(fd);
	if (n < 0) return -1;
	buf[n] = 0;
	return (int)n;
}

static void drain(int fd)
{
	struct input_event e[64];
	while (read(fd, e, sizeof e) > 0)
		;
}

static dev_t_ *by_name(const char *name)
{
	for (int i = 0; i < ndev; i++)
		if (!strcmp(devs[i].name, name)) return &devs[i];
	return NULL;
}

static void msleep(int ms) { struct timespec t = { 0, ms * 1000000L }; nanosleep(&t, NULL); }

/* the sysfs side of one eventN */
static void check_sysfs(dev_t_ *d)
{
	char p[128], b[2048], want[32];
	snprintf(want, sizeof want, "13:%d\n", 64 + d->n);
	snprintf(p, sizeof p, "/sys/class/input/event%d/dev", d->n);
	CHECK(rd(p, b, sizeof b) > 0 && !strcmp(b, want), "event%d: %s is '%s', want %s", d->n, p, b, want);
	snprintf(p, sizeof p, "/sys/dev/char/13:%d/dev", 64 + d->n);
	CHECK(rd(p, b, sizeof b) > 0 && !strcmp(b, want), "event%d: %s", d->n, p);
	snprintf(p, sizeof p, "/sys/class/input/event%d/uevent", d->n);
	char u[128];
	snprintf(u, sizeof u, "MAJOR=13\nMINOR=%d\nDEVNAME=input/event%d\n", 64 + d->n, d->n);
	CHECK(rd(p, b, sizeof b) > 0 && !strcmp(b, u), "event%d: uevent '%s'", d->n, b);
	snprintf(p, sizeof p, "/sys/class/input/event%d", d->n);
	ssize_t l = readlink(p, b, sizeof b - 1);
	if (l > 0) b[l] = 0;
	CHECK(l > 0 && !strncmp(b, "../../devices/", 14), "event%d: class link '%s'", d->n, l > 0 ? b : "");
	snprintf(p, sizeof p, "/sys/class/input/event%d/subsystem", d->n);
	char *rp = realpath(p, NULL);
	CHECK(rp && !strcmp(rp, "/sys/class/input"), "event%d: subsystem -> %s", d->n, rp ? rp : "?");
	free(rp);
	snprintf(p, sizeof p, "/sys/class/input/event%d/device/name", d->n);
	char nm[160];
	snprintf(nm, sizeof nm, "%s\n", d->name);
	CHECK(rd(p, b, sizeof b) > 0 && !strcmp(b, nm), "event%d: device/name '%s'", d->n, b);
	snprintf(p, sizeof p, "/sys/class/input/event%d/device/capabilities/ev", d->n);
	CHECK(rd(p, b, sizeof b) > 0 && strtoul(b, NULL, 16) == d->ev, "event%d: capabilities/ev '%s' vs %lx", d->n, b, d->ev);
	snprintf(p, sizeof p, "/sys/class/input/event%d/device/subsystem", d->n);
	rp = realpath(p, NULL);
	CHECK(rp && !strcmp(rp, "/sys/class/input"), "event%d: device/subsystem -> %s", d->n, rp ? rp : "?");
	free(rp);
}

/* the events waiting on fd, as "type:code:value " words */
static int events(int fd, char *out, size_t cap, struct input_event *first)
{
	struct input_event e[64];
	ssize_t n = read(fd, e, sizeof e);
	out[0] = 0;
	if (n <= 0) return 0;
	size_t o = 0;
	for (int i = 0; i < (int)(n / (ssize_t)sizeof e[0]) && o + 32 < cap; i++)
		o += (size_t)snprintf(out + o, cap - o, "%x:%x:%x ", e[i].type, e[i].code, e[i].value);
	if (first) *first = e[0];
	return (int)(n / (ssize_t)sizeof e[0]);
}

static int kfd = -1;

static void keys(const unsigned char *b, int n)
{
	for (int i = 0; i < n; i++)
		if (write(kfd, &b[i], 1) != 1) { printf("FAIL write rawkbd: %s\n", strerror(errno)); fails++; }
	msleep(150);
}

static void t_uevent(dev_t_ *k)
{
	int s = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_KOBJECT_UEVENT);
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_groups = 1 };
	CHECK(s >= 0 && bind(s, (struct sockaddr *)&a, sizeof a) == 0, "uevent socket: %s", strerror(errno));
	if (s < 0) return;
	struct timeval tv = { 3, 0 };
	setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
	char p[128], b[4096], want[64];
	snprintf(p, sizeof p, "/sys/class/input/event%d/uevent", k->n);
	int fd = open(p, O_WRONLY | O_CLOEXEC);
	CHECK(fd >= 0 && write(fd, "add", 3) == 3, "write add to %s: %s", p, strerror(errno));
	if (fd >= 0) close(fd);
	snprintf(want, sizeof want, "DEVNAME=input/event%d", k->n);
	int got = 0;
	for (int tries = 0; tries < 8 && !got; tries++) {
		ssize_t n = recv(s, b, sizeof b - 1, 0);
		if (n <= 0) break;
		b[n] = 0;
		int act = 0, sub = 0, dn = 0, path = 0;
		for (char *q = b; q < b + n; q += strlen(q) + 1) {
			act |= !strcmp(q, "ACTION=add");
			sub |= !strcmp(q, "SUBSYSTEM=input");
			dn |= !strcmp(q, want);
			path |= !strncmp(q, "DEVPATH=/devices/", 17) && strstr(q, "/event") != NULL;
		}
		got = act && sub && dn && path;
	}
	CHECK(got, "no add uevent for event%d", k->n);
	snprintf(p, sizeof p, "/sys/class/input/event%d/device/uevent", k->n);
	fd = open(p, O_WRONLY | O_CLOEXEC);
	CHECK(fd >= 0 && write(fd, "change", 6) == 6, "write change to %s: %s", p, strerror(errno));
	if (fd >= 0) close(fd);
	got = 0;
	for (int tries = 0; tries < 8 && !got; tries++) {
		ssize_t n = recv(s, b, sizeof b - 1, 0);
		if (n <= 0) break;
		b[n] = 0;
		int act = 0, nm = 0, ev = 0;
		for (char *q = b; q < b + n; q += strlen(q) + 1) {
			act |= !strcmp(q, "ACTION=change");
			nm |= !strcmp(q, "NAME=\"AT Translated Set 2 keyboard\"");
			ev |= !strcmp(q, "EV=120013");
		}
		got = act && nm && ev;
	}
	CHECK(got, "no change uevent with NAME and EV for the keyboard");
	close(s);
}

int main(int argc, char **argv)
{
	int usb = argc > 1 && !strcmp(argv[1], "usb");
	struct stat st;
	CHECK(stat("/dev/input/event0", &st) == 0 && S_ISCHR(st.st_mode) && major(st.st_rdev) == 13 && minor(st.st_rdev) == 64,
	      "event0 not 13:64");
	CHECK(access("/sys/class/input/event0", F_OK) != 0, "event0 has a sysfs entry: udev would hand it to libinput");
	CHECK(stat("/dev/input/mice", &st) == 0 && major(st.st_rdev) == 13 && minor(st.st_rdev) == 63, "mice not 13:63");
	char b[4096];
	CHECK(rd("/sys/class/input/mice/dev", b, sizeof b) > 0 && !strcmp(b, "13:63\n"), "sys mice dev '%s'", b);

	DIR *dir = opendir("/dev/input");
	struct dirent *de;
	while (dir && (de = readdir(dir)) && ndev < 32) {
		int n;
		if (sscanf(de->d_name, "event%d", &n) != 1 || n == 0) continue;
		char p[64];
		snprintf(p, sizeof p, "/dev/input/event%d", n);
		dev_t_ *d = &devs[ndev];
		d->n = n;
		d->fd = open(p, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (d->fd < 0) continue;                     /* a device that left */
		ndev++;
		CHECK(fstat(d->fd, &st) == 0 && major(st.st_rdev) == 13 && (int)minor(st.st_rdev) == 64 + n, "%s rdev", p);
		CHECK(ioctl(d->fd, EVIOCGNAME(sizeof d->name), d->name) > 0, "%s EVIOCGNAME: %s", p, strerror(errno));
		CHECK(ioctl(d->fd, EVIOCGID, &d->id) == 0, "%s EVIOCGID", p);
		CHECK(ioctl(d->fd, EVIOCGBIT(0, sizeof d->ev), &d->ev) == (int)sizeof d->ev, "%s EVIOCGBIT(0)", p);
		check_sysfs(d);
	}
	if (dir) closedir(dir);

	dev_t_ *k = by_name("AT Translated Set 2 keyboard");
	dev_t_ *m = by_name("PS/2 Generic Mouse");
	dev_t_ *pb = by_name("Power Button");
	CHECK(k && m && pb, "devices: keyboard %d mouse %d power button %d of %d", !!k, !!m, !!pb, ndev);
	if (!k || !m || !pb) { for (int i = 0; i < ndev; i++) printf("  event%d '%s'\n", devs[i].n, devs[i].name); printf("FAIL\n"); return 1; }

	unsigned long kb[KEY_MAX / LBITS + 1], rel = 0, msc = 0, led = 0;
	char s[128];
	CHECK(k->id.bustype == 0x11 && k->id.vendor == 1 && k->id.product == 1 && k->id.version == 0xab41, "kbd id");
	CHECK(k->ev == 0x120013, "kbd ev %lx", k->ev);
	CHECK(ioctl(k->fd, EVIOCGBIT(EV_KEY, sizeof kb), kb) == 96 && test_bit(kb, KEY_A) && test_bit(kb, KEY_RIGHTCTRL) &&
	      !test_bit(kb, BTN_LEFT), "kbd key bits");
	CHECK(ioctl(k->fd, EVIOCGBIT(EV_MSC, 8), &msc) == 8 && msc == 1u << MSC_SCAN, "kbd msc %lx", msc);
	CHECK(ioctl(k->fd, EVIOCGBIT(EV_LED, 8), &led) == 8 && led == 7, "kbd led %lx", led);
	CHECK(ioctl(k->fd, EVIOCGPHYS(sizeof s), s) == 22 && !strcmp(s, "isa0060/serio0/input0"), "kbd phys");
	CHECK(ioctl(k->fd, EVIOCGUNIQ(sizeof s), s) < 0 && errno == ENOENT, "kbd uniq not ENOENT");
	int rep[2] = { 0, 0 };
	CHECK(ioctl(k->fd, EVIOCGREP, rep) == 0 && rep[0] == 250 && rep[1] == 33, "kbd rep %d %d", rep[0], rep[1]);
	snprintf(s, sizeof s, "/sys/class/input/event%d/device/uevent", k->n);
	CHECK(rd(s, b, sizeof b) > 0 && !strcmp(b, LINUX_KBD_UEVENT), "kbd uevent not Linux's:\n%s", b);

	CHECK(m->ev == 0x7, "mouse ev %lx", m->ev);
	CHECK(ioctl(m->fd, EVIOCGBIT(EV_REL, 8), &rel) == 8 && rel == 3, "mouse rel %lx", rel);
	CHECK(ioctl(m->fd, EVIOCGBIT(EV_KEY, sizeof kb), kb) == 96 && test_bit(kb, BTN_LEFT) && test_bit(kb, BTN_RIGHT) &&
	      test_bit(kb, BTN_MIDDLE) && !test_bit(kb, KEY_A), "mouse key bits");
	CHECK(ioctl(m->fd, EVIOCGREP, rep) < 0 && errno == ENOSYS, "mouse EVIOCGREP not ENOSYS");
	unsigned long prop = 0;
	CHECK(ioctl(m->fd, EVIOCGPROP(8), &prop) == 8 && prop == 1u << INPUT_PROP_POINTER, "mouse prop %lx", prop);
	snprintf(s, sizeof s, "/sys/class/input/event%d/device/uevent", m->n);
	CHECK(rd(s, b, sizeof b) > 0 && !strcmp(b, LINUX_MOUSE_UEVENT), "mouse uevent not Linux's:\n%s", b);
	snprintf(s, sizeof s, "/sys/class/input/event%d/device/uevent", pb->n);
	CHECK(rd(s, b, sizeof b) > 0 && !strcmp(b, LINUX_PWR_UEVENT), "power button uevent not Linux's:\n%s", b);
	CHECK(pb->ev == 0x3 && pb->id.bustype == 0x19 && pb->id.product == 1, "power button ev %lx", pb->ev);
	CHECK(ioctl(pb->fd, EVIOCGBIT(EV_KEY, sizeof kb), kb) == 96 && test_bit(kb, KEY_POWER), "power button key");

	if (usb) {
		int ukbd = 0, umouse = 0, utab = 0;
		for (int i = 0; i < ndev; i++) {
			if (devs[i].id.bustype != 3) continue;
			unsigned long r = 0;
			ioctl(devs[i].fd, EVIOCGBIT(EV_KEY, sizeof kb), kb);
			ioctl(devs[i].fd, EVIOCGBIT(EV_REL, 8), &r);
			if (devs[i].ev == 0x120013 && test_bit(kb, KEY_A)) ukbd++;
			if (devs[i].ev == 0x7 && (r & 3) == 3 && test_bit(kb, BTN_LEFT)) umouse++;
			unsigned long ab = 0;
			struct input_absinfo ax;
			if ((devs[i].ev & 0xb) == 0xb && ioctl(devs[i].fd, EVIOCGBIT(EV_ABS, 8), &ab) == 8 && ab == 3 &&
			    ioctl(devs[i].fd, EVIOCGABS(ABS_X), &ax) == 0 && ax.minimum == 0 && ax.maximum == 0x7fff &&
			    test_bit(kb, BTN_LEFT) && !(r & 3)) utab++;
			printf("usb: event%d '%s' %04x:%04x ev %lx\n", devs[i].n, devs[i].name, devs[i].id.vendor, devs[i].id.product, devs[i].ev);
		}
		CHECK(ukbd >= 1 && umouse >= 1 && utab >= 1, "usb keyboard %d, mouse %d, tablet (ABS_X/Y 0..32767) %d", ukbd, umouse, utab);
	}

	/* a key in through the i8042: Left Ctrl, then Right Ctrl (E0 1D); neither types anything */
	kfd = open("/dev/input/rawkbd", O_WRONLY | O_CLOEXEC);
	int e0 = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	CHECK(kfd >= 0 && e0 >= 0, "open rawkbd/event0: %s", strerror(errno));
	if (kfd < 0 || e0 < 0) { printf("FAIL\n"); return 1; }
	for (int i = 0; i < ndev; i++) drain(devs[i].fd);
	drain(e0);
	static const unsigned char ctrl[] = { 0x1D, 0x9D, 0xE0, 0x1D, 0xE0, 0x9D };
	struct timeval before;
	gettimeofday(&before, NULL);
	keys(ctrl, sizeof ctrl);
	char ev[2048];
	struct input_event first;
	events(k->fd, ev, sizeof ev, &first);
	CHECK(!strcmp(ev, "4:4:1d 1:1d:1 0:0:0 4:4:1d 1:1d:0 0:0:0 4:4:9d 1:61:1 0:0:0 4:4:9d 1:61:0 0:0:0 "),
	      "keyboard got '%s'", ev);
	CHECK(first.input_event_sec >= before.tv_sec - 1 && first.input_event_sec <= before.tv_sec + 2,
	      "realtime stamp %ld vs %ld", (long)first.input_event_sec, (long)before.tv_sec);
	for (int i = 0; i < ndev; i++)
		if (&devs[i] != k) {
			events(devs[i].fd, ev, sizeof ev, NULL);
			CHECK(!ev[0], "event%d '%s' got '%s'", devs[i].n, devs[i].name, ev);
		}
	events(e0, ev, sizeof ev, NULL);
	CHECK(strstr(ev, "1:1d:1 ") && strstr(ev, "1:1d:0 ") && strstr(ev, "1:61:1 "), "event0 got '%s'", ev);

	/* the clock a reader picks */
	int clk = CLOCK_MONOTONIC;
	CHECK(ioctl(k->fd, EVIOCSCLOCKID, &clk) == 0, "EVIOCSCLOCKID");
	struct timespec mono;
	clock_gettime(CLOCK_MONOTONIC, &mono);
	keys(ctrl, 2);
	events(k->fd, ev, sizeof ev, &first);
	CHECK(first.input_event_sec >= mono.tv_sec - 1 && first.input_event_sec <= mono.tv_sec + 2,
	      "monotonic stamp %ld vs %ld", (long)first.input_event_sec, (long)mono.tv_sec);
	clk = 2;
	CHECK(ioctl(k->fd, EVIOCSCLOCKID, &clk) < 0 && errno == EINVAL, "EVIOCSCLOCKID 2 not EINVAL");
	drain(e0);

	/* a grab: the grabber alone gets the keys, not event0, not another reader */
	char kp[64];
	snprintf(kp, sizeof kp, "/dev/input/event%d", k->n);
	int k2 = open(kp, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	CHECK(ioctl(k->fd, EVIOCGRAB, 1) == 0, "EVIOCGRAB: %s", strerror(errno));
	CHECK(ioctl(k2, EVIOCGRAB, 1) < 0 && errno == EBUSY, "second grab not EBUSY");
	keys(ctrl, 2);
	CHECK(events(k->fd, ev, sizeof ev, NULL) == 6, "grabber got '%s'", ev);
	events(k2, ev, sizeof ev, NULL);
	CHECK(!ev[0], "other reader got '%s' under a grab", ev);
	events(e0, ev, sizeof ev, NULL);
	CHECK(!ev[0], "event0 got '%s' under a grab", ev);
	CHECK(ioctl(k->fd, EVIOCGRAB, 0) == 0, "ungrab");
	keys(ctrl, 2);
	CHECK(events(k2, ev, sizeof ev, NULL) == 6, "after ungrab: '%s'", ev);
	events(e0, ev, sizeof ev, NULL);
	CHECK(strstr(ev, "1:1d:1 ") != NULL, "event0 after ungrab: '%s'", ev);
	close(k2);

	t_uevent(k);

	for (int i = 0; i < ndev; i++) close(devs[i].fd);
	close(e0);
	close(kfd);
	printf(fails ? "FAIL\n" : "OK\n");
	return fails != 0;
}
