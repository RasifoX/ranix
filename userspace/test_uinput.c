// SPDX-FileCopyrightText: 2026 RasifoX
// SPDX-License-Identifier: EUPL-1.2
/* /dev/uinput: devices a program makes, as Linux's uinput.
 *  - a keyboard (UI_DEV_SETUP): its eventN has the name, ids and bits it was
 *    given; a key written arrives as written, a second press of a held key and a
 *    key it does not have do not; a held key repeats (value 2) by itself; a light
 *    set on eventN is read back from uinput; the device goes with its file, a held
 *    key coming up first, and an open reader gets ENODEV;
 *  - a mouse made by the older write of struct uinput_user_dev: motion and buttons;
 *  - a gamepad (UI_ABS_SETUP): ranges, fuzz and flat read back, a move within the
 *    fuzz is dropped, and it has a jsN with its axes and buttons;
 *  - an absolute pointer (X, Y and three mouse buttons, a virtual machine's) has no jsN;
 *  - errors: create before setup, an empty name, min above max, an axis number out
 *    of range, setup after create, UI_GET_SYSNAME before create, a short write.
 * Root (or whoever may open /dev/uinput). Prints OK or FAIL lines. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/joystick.h>
#include <linux/uinput.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

static int fails;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL " __VA_ARGS__); printf(" (errno %d)\n", errno); fails++; } } while (0)
#define ERR(call, e) do { errno = 0; long r_ = (call); CHECK(r_ == -1 && errno == (e), #call ": %ld, want errno %d", r_, (e)); } while (0)

static int has(const unsigned char *bits, int n) { return bits[n / 8] >> (n % 8) & 1; }

static int ui_open(void)
{
	int fd = open("/dev/uinput", O_RDWR | O_NONBLOCK);
	CHECK(fd >= 0, "open /dev/uinput");
	return fd;
}

static void setup(int fd, const char *name, int product)
{
	struct uinput_setup s;
	memset(&s, 0, sizeof s);
	s.id.bustype = BUS_USB;
	s.id.vendor = 0x1209;
	s.id.product = (unsigned short)product;
	s.id.version = 3;
	strcpy(s.name, name);
	CHECK(ioctl(fd, UI_DEV_SETUP, &s) == 0, "UI_DEV_SETUP %s", name);
}

/* open the created device's node of that kind ("event" or "js"), -1 if it has none */
static int node_open(int fd, const char *kind)
{
	char sys[64] = "", path[128], dev[300] = "";
	int n = ioctl(fd, UI_GET_SYSNAME(sizeof sys), sys);
	CHECK(n > 0 && strncmp(sys, "input", 5) == 0, "UI_GET_SYSNAME: %d %s", n, sys);
	snprintf(path, sizeof path, "/sys/class/input/%s", sys);
	DIR *d = opendir(path);
	CHECK(d != NULL, "%s", path);
	if (!d) return -1;
	for (struct dirent *e; (e = readdir(d)); )
		if (strncmp(e->d_name, kind, strlen(kind)) == 0) snprintf(dev, sizeof dev, "/dev/input/%s", e->d_name);
	closedir(d);
	if (!dev[0]) return -1;
	for (int i = 0; i < 100; i++) {          /* where udev makes the node, it takes a moment */
		int r = open(dev, O_RDWR | O_NONBLOCK);
		if (r >= 0) return r;
		usleep(20000);
	}
	CHECK(0, "open %s", dev);
	return -1;
}

static void put(int fd, int type, int code, int value)
{
	struct input_event e = { .type = (unsigned short)type, .code = (unsigned short)code, .value = value };
	CHECK(write(fd, &e, sizeof e) == (ssize_t)sizeof e, "write event %d/%d", type, code);
}

/* the next event within ms that is no EV_SYN; type -1 for none */
static struct input_event next(int fd, int ms)
{
	struct input_event e = { .type = 0xffff };
	struct pollfd p = { .fd = fd, .events = POLLIN };
	while (poll(&p, 1, ms) > 0 && read(fd, &e, sizeof e) == (ssize_t)sizeof e)
		if (e.type != EV_SYN) return e;
	e.type = 0xffff;
	return e;
}

static void expect(int fd, int type, int code, int value, const char *what)
{
	struct input_event e = next(fd, 1000);
	CHECK(e.type == type && e.code == code && e.value == value, "%s: got %d/%d/%d, want %d/%d/%d",
	      what, (short)e.type, e.code, e.value, type, code, value);
}

static void keyboard(void)
{
	int u = ui_open(), rep[2] = { 0, 0 };
	if (u < 0) return;
	unsigned v = 0;
	CHECK(ioctl(u, UI_GET_VERSION, &v) == 0 && v >= 4, "UI_GET_VERSION %u", v);
	ERR(ioctl(u, UI_DEV_CREATE), EINVAL);
	char early[16];
	ERR(ioctl(u, UI_GET_SYSNAME(sizeof early), early), ENOENT);
	CHECK(!ioctl(u, UI_SET_EVBIT, EV_KEY) && !ioctl(u, UI_SET_EVBIT, EV_LED) && !ioctl(u, UI_SET_EVBIT, EV_REP), "UI_SET_EVBIT");
	for (int k = KEY_ESC; k <= KEY_SPACE; k++) if (ioctl(u, UI_SET_KEYBIT, k)) CHECK(0, "UI_SET_KEYBIT %d", k);
	CHECK(!ioctl(u, UI_SET_LEDBIT, LED_CAPSL) && !ioctl(u, UI_SET_LEDBIT, LED_NUML), "UI_SET_LEDBIT");
	CHECK(!ioctl(u, UI_SET_PHYS, "test/input7"), "UI_SET_PHYS");
	setup(u, "Ranix test keyboard", 1);
	CHECK(ioctl(u, UI_DEV_CREATE) == 0, "UI_DEV_CREATE");
	ERR(ioctl(u, UI_SET_KEYBIT, KEY_F1), EINVAL);
	struct uinput_setup again = { .name = "again" };
	ERR(ioctl(u, UI_DEV_SETUP, &again), EINVAL);

	int e = node_open(u, "event");
	if (e < 0) { close(u); return; }
	char s[80] = "";
	struct input_id id;
	unsigned char b[96] = { 0 };
	CHECK(ioctl(e, EVIOCGNAME(sizeof s), s) > 0 && !strcmp(s, "Ranix test keyboard"), "name %s", s);
	CHECK(ioctl(e, EVIOCGPHYS(sizeof s), s) > 0 && !strcmp(s, "test/input7"), "phys %s", s);
	CHECK(!ioctl(e, EVIOCGID, &id) && id.bustype == BUS_USB && id.vendor == 0x1209 && id.product == 1 && id.version == 3, "ids");
	CHECK(ioctl(e, EVIOCGBIT(0, sizeof b), b) > 0 && has(b, EV_KEY) && has(b, EV_LED) && has(b, EV_REP) && !has(b, EV_REL), "event types");
	CHECK(ioctl(e, EVIOCGBIT(EV_KEY, sizeof b), b) > 0 && has(b, KEY_A) && !has(b, KEY_F1), "keys");
	CHECK(node_open(u, "js") < 0, "a keyboard has no jsN");

	CHECK(!ioctl(e, EVIOCGRAB, 1), "EVIOCGRAB");          /* nothing typed here reaches the console */
	put(u, EV_KEY, KEY_A, 1); put(u, EV_SYN, 0, 0);
	put(u, EV_KEY, KEY_A, 1); put(u, EV_KEY, KEY_F1, 1); put(u, EV_SYN, 0, 0);
	put(u, EV_KEY, KEY_A, 0); put(u, EV_SYN, 0, 0);
	expect(e, EV_KEY, KEY_A, 1, "press");
	expect(e, EV_KEY, KEY_A, 0, "release, with the second press and the unknown key gone");

	CHECK(!ioctl(e, EVIOCGREP, rep) && rep[0] == 250 && rep[1] == 33, "repeat %d/%d", rep[0], rep[1]);
	put(u, EV_KEY, KEY_B, 1); put(u, EV_SYN, 0, 0);
	expect(e, EV_KEY, KEY_B, 1, "held key");
	expect(e, EV_KEY, KEY_B, 2, "its first repeat");
	expect(e, EV_KEY, KEY_B, 2, "its second repeat");
	put(u, EV_KEY, KEY_B, 0); put(u, EV_SYN, 0, 0);
	struct input_event k;
	while ((k = next(e, 300)).type == EV_KEY && k.value == 2) { }
	CHECK(k.type == EV_KEY && k.code == KEY_B && k.value == 0, "the repeating key comes up");
	CHECK(next(e, 400).type == 0xffff, "no repeat after it is up");

	struct input_event none;
	ERR(read(u, &none, sizeof none), EAGAIN);
	put(e, EV_LED, LED_CAPSL, 1); put(e, EV_SYN, 0, 0);
	expect(u, EV_LED, LED_CAPSL, 1, "a light set on the device");
	expect(e, EV_LED, LED_CAPSL, 1, "and seen by its readers");
	ERR(write(u, &none, 3), EINVAL);

	put(u, EV_KEY, KEY_C, 1); put(u, EV_SYN, 0, 0);
	expect(e, EV_KEY, KEY_C, 1, "key held at the end");
	close(u);
	k = next(e, 1000);
	CHECK(k.type == 0xffff || (k.type == EV_KEY && k.code == KEY_C && k.value != 1), "after the device: %d/%d/%d", k.type, k.code, k.value);
	while (next(e, 0).type != 0xffff) { }
	ERR(read(e, &none, sizeof none), ENODEV);
	struct pollfd p = { .fd = e, .events = POLLIN };
	CHECK(poll(&p, 1, 0) == 1 && (p.revents & (POLLHUP | POLLERR)), "poll says it is gone: %#x", p.revents);
	close(e);
}

static void mouse(void)
{
	int u = ui_open();
	if (u < 0) return;
	struct uinput_user_dev d;
	memset(&d, 0, sizeof d);
	ERR(write(u, &d, sizeof d), EINVAL);          /* no name */
	ERR(write(u, &d, 100), EINVAL);
	strcpy(d.name, "Ranix test mouse");
	d.id.bustype = BUS_VIRTUAL;
	ioctl(u, UI_SET_EVBIT, EV_KEY); ioctl(u, UI_SET_EVBIT, EV_REL);
	for (int b = BTN_LEFT; b <= BTN_MIDDLE; b++) ioctl(u, UI_SET_KEYBIT, b);
	ioctl(u, UI_SET_RELBIT, REL_X); ioctl(u, UI_SET_RELBIT, REL_Y); ioctl(u, UI_SET_RELBIT, REL_WHEEL);
	ioctl(u, UI_SET_PROPBIT, INPUT_PROP_POINTER);
	CHECK(write(u, &d, sizeof d) == (ssize_t)sizeof d, "write uinput_user_dev");
	CHECK(ioctl(u, UI_DEV_CREATE) == 0, "create the mouse");
	int e = node_open(u, "event");
	if (e >= 0) {
		ioctl(e, EVIOCGRAB, 1);
		put(u, EV_REL, REL_X, 7); put(u, EV_REL, REL_Y, -3); put(u, EV_KEY, BTN_LEFT, 1); put(u, EV_SYN, 0, 0);
		expect(e, EV_REL, REL_X, 7, "motion x");
		expect(e, EV_REL, REL_Y, -3, "motion y");
		expect(e, EV_KEY, BTN_LEFT, 1, "button");
		CHECK(node_open(u, "js") < 0, "a mouse has no jsN");
	}
	CHECK(ioctl(u, UI_DEV_DESTROY) == 0, "UI_DEV_DESTROY");
	struct input_event none;
	ERR(read(u, &none, sizeof none), ENODEV);
	if (e >= 0) close(e);
	close(u);
}

static void axis(int u, int code, int min, int max, int fuzz, int flat)
{
	struct uinput_abs_setup a = { .code = (unsigned short)code, .absinfo = { .minimum = min, .maximum = max, .fuzz = fuzz, .flat = flat } };
	CHECK(ioctl(u, UI_ABS_SETUP, &a) == 0, "UI_ABS_SETUP %d", code);
}

static void gamepad(void)
{
	int u = ui_open();
	if (u < 0) return;
	struct uinput_abs_setup bad = { .code = ABS_X, .absinfo = { .minimum = 10, .maximum = -10 } };
	ERR(ioctl(u, UI_ABS_SETUP, &bad), EINVAL);
	bad.code = ABS_CNT;
	ERR(ioctl(u, UI_ABS_SETUP, &bad), ERANGE);
	ioctl(u, UI_SET_EVBIT, EV_KEY); ioctl(u, UI_SET_EVBIT, EV_ABS);
	ioctl(u, UI_SET_KEYBIT, BTN_SOUTH); ioctl(u, UI_SET_KEYBIT, BTN_EAST);
	axis(u, ABS_X, -32768, 32767, 16, 128);
	axis(u, ABS_Y, -32768, 32767, 16, 128);
	setup(u, "Ranix test gamepad", 2);
	CHECK(ioctl(u, UI_DEV_CREATE) == 0, "create the gamepad");
	int e = node_open(u, "event"), j = node_open(u, "js");
	CHECK(j >= 0, "a gamepad has a jsN");
	if (e >= 0) {
		struct input_absinfo a;
		CHECK(!ioctl(e, EVIOCGABS(ABS_X), &a) && a.minimum == -32768 && a.maximum == 32767 && a.fuzz == 16 && a.flat == 128, "axis as set up");
		put(u, EV_ABS, ABS_X, 1000); put(u, EV_SYN, 0, 0);
		put(u, EV_ABS, ABS_X, 1004); put(u, EV_SYN, 0, 0);       /* within half the fuzz */
		put(u, EV_ABS, ABS_X, 2000); put(u, EV_KEY, BTN_SOUTH, 1); put(u, EV_SYN, 0, 0);
		expect(e, EV_ABS, ABS_X, 1000, "stick");
		expect(e, EV_ABS, ABS_X, 2000, "stick again, the noise dropped");
		expect(e, EV_KEY, BTN_SOUTH, 1, "button");
	}
	if (j >= 0) {
		unsigned char axes = 0, buttons = 0;
		CHECK(!ioctl(j, JSIOCGAXES, &axes) && axes == 2 && !ioctl(j, JSIOCGBUTTONS, &buttons) && buttons == 2, "jsN: %d axes, %d buttons", axes, buttons);
		struct js_event v;
		int seen = 0;
		while (read(j, &v, sizeof v) == (ssize_t)sizeof v) if ((v.type & ~JS_EVENT_INIT) == JS_EVENT_BUTTON && v.number == 0 && v.value == 1) seen = 1;
		CHECK(seen, "jsN tells the button");
		close(j);
	}
	if (e >= 0) close(e);
	close(u);
}

static void pointer(void)
{
	int u = ui_open();
	if (u < 0) return;
	ioctl(u, UI_SET_EVBIT, EV_KEY); ioctl(u, UI_SET_EVBIT, EV_ABS);
	for (int b = BTN_LEFT; b <= BTN_MIDDLE; b++) ioctl(u, UI_SET_KEYBIT, b);
	axis(u, ABS_X, 0, 32767, 0, 0);
	axis(u, ABS_Y, 0, 32767, 0, 0);
	setup(u, "Ranix test pointer", 3);
	CHECK(ioctl(u, UI_DEV_CREATE) == 0, "create the pointer");
	CHECK(node_open(u, "js") < 0, "an absolute pointer has no jsN");
	close(u);
}

int main(void)
{
	setvbuf(stdout, NULL, _IONBF, 0);
	if (access("/dev/uinput", F_OK)) { puts("FAIL no /dev/uinput"); return 1; }
	keyboard();
	mouse();
	gamepad();
	pointer();
	for (int i = 0; i < 40; i++) {               /* every slot comes back */
		int u = ui_open();
		if (u < 0) break;
		ioctl(u, UI_SET_EVBIT, EV_KEY); ioctl(u, UI_SET_KEYBIT, KEY_A);
		setup(u, "Ranix test again", 4);
		if (ioctl(u, UI_DEV_CREATE)) { CHECK(0, "device %d", i); close(u); break; }
		close(u);
	}
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
