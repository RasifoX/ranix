/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/* Host test of /dev/input/eventN and jsN (drivers/input/input_dev.c) with the
 * kernel's interfaces stubbed (tests/host_input_dev/stub.h):
 *   cc -Itests/host_input_dev tests/host_input_dev.c drivers/input/input_dev.c && ./a.out
 * A gamepad is added, opened as evdev and js, reports values, and leaves. A
 * keyboard is checked against what Linux 5.15 says for its AT keyboard: the
 * uevent text and modalias byte for byte, the ioctls' return values and
 * errors (EVIOCGNAME/PHYS/UNIQ/PROP/BIT sizes, GRAB, REVOKE, SCLOCKID, GREP),
 * autorepeat as value 2, and the uevents sent as devices come and go. */
#include <stdio.h>
#include <string.h>
#include "tests/host_input_dev/stub.h"
#include "include/kernel/input_dev.h"

uint64_t kernel_ticks = 5000;
int stub_nuevents;
char stub_uevents[64][1600];
void uevent_emit(const char *action, const char *devpath, const char *subsystem, const char *env, size_t envlen)
{
	if (stub_nuevents >= 64) return;
	char *o = stub_uevents[stub_nuevents++];
	int n = snprintf(o, 1600, "%s@%s %s\n", action, devpath, subsystem);
	if (envlen > (size_t)(1599 - n)) envlen = (size_t)(1599 - n);
	memcpy(o + n, env, envlen);
	o[n + (int)envlen] = 0;
}
int stub_locks, stub_wakes, stub_sleeps, stub_hidden[16], stub_nnodes;
char stub_names[16][16];
void *stub_priv[16];
vfs_fops_t *stub_fops[16];

void devfs_register_device_gid_priv(const char *name, mode_t mode, gid_t gid, dev_t rdev,
                                    vfs_fops_t *fops, void *priv)
{
	(void)mode; (void)gid; (void)rdev;
	strncpy(stub_names[stub_nnodes], name, 15);
	stub_priv[stub_nnodes] = priv;
	stub_fops[stub_nnodes++] = fops;
}
void devfs_set_hidden(const char *name, int hidden)
{
	for (int i = 0; i < stub_nnodes; i++) if (!strcmp(stub_names[i], name)) stub_hidden[i] = hidden;
}
static int node(const char *name)
{
	for (int i = 0; i < stub_nnodes; i++) if (!strcmp(stub_names[i], name)) return i;
	return -1;
}

static int fails, passes;
#define CHECK(name, cond) do { if (cond) passes++; else { fails++; printf("FAIL: %s\n", name); } } while (0)

struct js_event { uint32_t time; int16_t value; uint8_t type, number; };
#define IOR(t, nr, sz) (2u << 30 | (uint32_t)(sz) << 16 | (uint32_t)(t) << 8 | (nr))
#define IOW(t, nr, sz) (1u << 30 | (uint32_t)(sz) << 16 | (uint32_t)(t) << 8 | (nr))

static int open_node(const char *name, vfs_inode_t *in, vfs_file_t *f)
{
	int n = node(name);
	if (n < 0) return -1;
	in->priv = stub_priv[n];
	memset(f, 0, sizeof *f);
	return stub_fops[n]->open(in, f, 0);
}

static struct input_dev *pad(void)
{
	input_dev_info_t i;
	memset(&i, 0, sizeof i);
	strcpy(i.name, "Test Pad");
	i.bustype = 3; i.vendor = 0x046d; i.product = 0xc216; i.version = 0x0110;
	i.keybits[0x130 / 64] |= 1ULL << (0x130 % 64) | 1ULL << (0x131 % 64);   /* A, B */
	i.absbits = 1 << 0 | 1 << 1 | 1 << 0x10;
	i.absmin[0] = 0; i.absmax[0] = 255; i.absmin[1] = 0; i.absmax[1] = 255;
	i.absmin[0x10] = -1; i.absmax[0x10] = 1;
	i.joystick = 1;
	return input_dev_add(&i);
}

static void t_nodes_and_ioctls(struct input_dev *d)
{
	CHECK("added", d != 0);
	CHECK("nodes", node("input/event1") >= 0 && node("input/js0") >= 0 && !stub_hidden[node("input/event1")]);
	vfs_inode_t in; vfs_file_t f;
	CHECK("open ev", open_node("input/event1", &in, &f) == 0);
	vfs_fops_t *o = stub_fops[node("input/event1")];
	char name[64] = {0};
	CHECK("gname", o->ioctl(&f, IOR('E', 0x06, 64), (uint64_t)(uintptr_t)name) == 9 && !strcmp(name, "Test Pad"));
	uint16_t id[4];
	CHECK("gid", o->ioctl(&f, IOR('E', 0x02, 8), (uint64_t)(uintptr_t)id) == 0 && id[1] == 0x046d && id[2] == 0xc216);
	uint64_t ev = 0, abs = 0, keys[12] = {0};
	CHECK("gbit 0", o->ioctl(&f, IOR('E', 0x20, 8), (uint64_t)(uintptr_t)&ev) == 8 && ev == 0xB);
	CHECK("gbit abs", o->ioctl(&f, IOR('E', 0x23, 8), (uint64_t)(uintptr_t)&abs) == 8 && abs == 0x10003);
	CHECK("gbit key", o->ioctl(&f, IOR('E', 0x21, 96), (uint64_t)(uintptr_t)keys) == 96 && (keys[4] >> 48 & 3) == 3);
	int32_t ai[6];
	CHECK("gabs x", o->ioctl(&f, IOR('E', 0x40, 24), (uint64_t)(uintptr_t)ai) == 0 && ai[1] == 0 && ai[2] == 255);
	CHECK("gabs unset axis: zeros", o->ioctl(&f, IOR('E', 0x42, 24), (uint64_t)(uintptr_t)ai) == 0 && ai[2] == 0);
	CHECK("pad has no grep", o->ioctl(&f, 0x80084503, (uint64_t)(uintptr_t)ai) == -ENOSYS);
	CHECK("not readable yet", o->poll(&f) == 0x104);
	f.flags = O_NONBLOCK;
	struct input_event e[8];
	CHECK("eagain", o->read(&f, e, sizeof e) == -EAGAIN);

	input_dev_report(d, EV_ABS, 0, 200);
	input_dev_report(d, EV_KEY, 0x130, 1);
	input_dev_report(d, EV_KEY, 0x2c0, 1);          /* not a key it has: dropped */
	input_dev_sync(d);
	CHECK("readable", o->poll(&f) & 1);
	ssize_t n = o->read(&f, e, sizeof e);
	CHECK("frame", n == 3 * (ssize_t)sizeof e[0] && e[0].type == EV_ABS && e[0].value == 200 &&
	      e[1].type == EV_KEY && e[1].code == 0x130 && e[2].type == EV_SYN && e[2].code == 0 &&
	      e[0].time.tv_sec == 1005 && e[0].time.tv_usec == 250);   /* CLOCK_REALTIME by default */
	input_dev_report(d, EV_ABS, 0, 200);             /* unchanged: nothing */
	input_dev_sync(d);
	CHECK("no change no frame", o->read(&f, e, sizeof e) == -EAGAIN);
	uint64_t ks[12] = {0};
	o->ioctl(&f, IOR('E', 0x18, 96), (uint64_t)(uintptr_t)ks);
	CHECK("gkey", ks[0x130 / 64] >> (0x130 % 64) & 1);
	CHECK("gabs value", o->ioctl(&f, IOR('E', 0x40, 24), (uint64_t)(uintptr_t)ai) == 0 && ai[0] == 200);

	/* a reader that never reads: SYN_DROPPED, then fresh frames */
	for (int i = 0; i < 300; i++) { input_dev_report(d, EV_ABS, 1, i % 2 ? 10 : 20); input_dev_sync(d); }
	n = o->read(&f, e, sizeof e);
	CHECK("dropped", n > 0 && e[0].type == EV_SYN && e[0].code == 3);
	while (o->read(&f, e, sizeof e) > 0) ;
	CHECK("locks balanced", stub_locks == 0);
	o->close(&f);
}

static void t_js(struct input_dev *d)
{
	vfs_inode_t in; vfs_file_t f;
	CHECK("open js", open_node("input/js0", &in, &f) == 0);
	vfs_fops_t *o = stub_fops[node("input/js0")];
	f.flags = O_NONBLOCK;
	uint8_t na = 0, nb = 0;
	o->ioctl(&f, IOR('j', 0x11, 1), (uint64_t)(uintptr_t)&na);
	o->ioctl(&f, IOR('j', 0x12, 1), (uint64_t)(uintptr_t)&nb);
	CHECK("js counts", na == 3 && nb == 2);
	struct js_event j[16];
	ssize_t n = o->read(&f, j, sizeof j);
	CHECK("js init", n == 5 * 8 && j[0].type == 0x81 && j[0].value == 1 && j[2].type == 0x82 &&
	      j[2].number == 0 && j[2].value > 18000);   /* X 200 of 0..255 */
	input_dev_report(d, EV_ABS, 0x10, -1);
	input_dev_report(d, EV_KEY, 0x131, 1);
	input_dev_sync(d);
	n = o->read(&f, j, sizeof j);
	CHECK("js events", n == 16 && j[0].type == 2 && j[0].number == 2 && j[0].value == -32767 &&
	      j[1].type == 1 && j[1].number == 1 && j[1].value == 1);
	uint8_t axmap[64];
	o->ioctl(&f, IOR('j', 0x32, 64), (uint64_t)(uintptr_t)axmap);
	CHECK("js axmap", axmap[0] == 0 && axmap[1] == 1 && axmap[2] == 0x10);
	o->close(&f);
}

static void t_gone(struct input_dev *d)
{
	vfs_inode_t in; vfs_file_t f;
	open_node("input/event1", &in, &f);
	vfs_fops_t *o = stub_fops[node("input/event1")];
	input_dev_gone(d);
	CHECK("hidden", stub_hidden[node("input/event1")] && stub_hidden[node("input/js0")]);
	struct input_event e[4];
	CHECK("read enodev", o->read(&f, e, sizeof e) == -ENODEV);
	CHECK("poll hup", (o->poll(&f) & 0x18) == 0x18);
	vfs_inode_t in2; vfs_file_t f2;
	CHECK("open gone", open_node("input/event1", &in2, &f2) == -ENODEV);
	struct input_dev *d2 = pad();                    /* slot 0 still held open: a new one */
	CHECK("second slot", d2 && d2 != d && node("input/event2") >= 0);
	o->close(&f);
	input_dev_gone(d2);
	struct input_dev *d3 = pad();                    /* both free: the first again */
	CHECK("slot reused", d3 == d && !stub_hidden[node("input/event1")] && stub_nnodes == 4);
}

/* Linux 5.15's "AT Translated Set 2 keyboard" (a VM's i8042), read from sysfs */
static const char *LINUX_KEY = "402000002 3803078f800d001 feffffdfffefffff fffffffffffffffe";
static const char *LINUX_UEVENT =
	"PRODUCT=11/1/1/ab41\nNAME=\"AT Translated Set 2 keyboard\"\nPHYS=\"isa0060/serio0/input0\"\n"
	"PROP=0\nEV=120013\nKEY=402000002 3803078f800d001 feffffdfffefffff fffffffffffffffe\n"
	"MSC=10\nLED=7\nMODALIAS=input:b0011v0001p0001eAB41-e0,1,4,11,14,k71,72,73,74,75,76,77,79,"
	"7A,7B,7C,7D,7E,7F,80,8C,8E,8F,9B,9C,9D,9E,9F,A3,A4,A5,A6,AC,AD,B7,B8,B9,C1,D9,E2,ram4,l0,1,2,sfw\n";

static struct input_dev *keyboard(void)
{
	input_dev_info_t i;
	memset(&i, 0, sizeof i);
	strcpy(i.name, "AT Translated Set 2 keyboard");
	strcpy(i.phys, "isa0060/serio0/input0");
	i.bustype = 0x11; i.vendor = 1; i.product = 1; i.version = 0xab41;
	unsigned long long w[4];
	sscanf(LINUX_KEY, "%llx %llx %llx %llx", &w[3], &w[2], &w[1], &w[0]);
	for (int k = 0; k < 4; k++) i.keybits[k] = w[k];
	i.mscbits = 1 << 4;                 /* MSC_SCAN */
	i.ledbits = 7;
	i.rep = 1;
	return input_dev_add(&i);
}

static void t_keyboard(void)
{
	int before = stub_nuevents;
	struct input_dev *d = keyboard();
	CHECK("kbd added", d != 0);
	char t[1600];
	input_dev_uevent_text(d, t, sizeof t);
	CHECK("uevent text as Linux", !strcmp(t, LINUX_UEVENT));
	if (strcmp(t, LINUX_UEVENT)) printf("got:\n%s\nwant:\n%s\n", t, LINUX_UEVENT);
	input_dev_bitmap_text(t, (uint64_t[]){0}, 0x0f);
	CHECK("empty bitmap is 0", !strcmp(t, "0"));
	CHECK("two uevents on add", stub_nuevents == before + 2 &&
	      !strncmp(stub_uevents[before], "add@/devices/virtual/input/input", 32) &&
	      strstr(stub_uevents[before], " input\nPRODUCT=11/1/1/ab41") &&
	      strstr(stub_uevents[before + 1], "/event2 input\nMAJOR=13\nMINOR=66\nDEVNAME=input/event2\n"));

	vfs_inode_t in; vfs_file_t f, f2;
	CHECK("kbd open", open_node("input/event2", &in, &f) == 0);
	vfs_fops_t *o = stub_fops[node("input/event2")];
	f.flags = O_NONBLOCK;
	char b[256];
	uint64_t bits[16];
	CHECK("gname 4: cut, 4", o->ioctl(&f, IOR('E', 0x06, 4), (uint64_t)(uintptr_t)b) == 4 && !memcmp(b, "AT T", 4));
	CHECK("gname 256: 29", o->ioctl(&f, IOR('E', 0x06, 256), (uint64_t)(uintptr_t)b) == 29);
	CHECK("gphys 22", o->ioctl(&f, IOR('E', 0x07, 256), (uint64_t)(uintptr_t)b) == 22 && !strcmp(b, "isa0060/serio0/input0"));
	CHECK("guniq enoent", o->ioctl(&f, IOR('E', 0x08, 256), (uint64_t)(uintptr_t)b) == -ENOENT);
	CHECK("gprop 8", o->ioctl(&f, IOR('E', 0x09, 200), (uint64_t)(uintptr_t)bits) == 8 && bits[0] == 0);
	CHECK("gbit ev 8, 120013", o->ioctl(&f, IOR('E', 0x20, 200), (uint64_t)(uintptr_t)bits) == 8 && bits[0] == 0x120013);
	CHECK("gbit ev 1 byte", o->ioctl(&f, IOR('E', 0x20, 1), (uint64_t)(uintptr_t)bits) == 1);
	CHECK("gbit key 96", o->ioctl(&f, IOR('E', 0x21, 200), (uint64_t)(uintptr_t)bits) == 96);
	static const struct { int type, size; } sz[] = { {2, 8}, {3, 8}, {4, 8}, {5, 8}, {0x11, 8}, {0x12, 8}, {0x15, 16},
	                                                {0x14, -EINVAL}, {0x16, -EINVAL}, {0x17, -EINVAL}, {6, -EINVAL} };
	for (unsigned k = 0; k < sizeof sz / sizeof sz[0]; k++) {
		int r = o->ioctl(&f, IOR('E', 0x20 + sz[k].type, 200), (uint64_t)(uintptr_t)bits);
		if (r != sz[k].size) printf("gbit type %#x: %d, Linux %d\n", sz[k].type, r, sz[k].size);
		CHECK("gbit sizes as Linux", r == sz[k].size);
	}
	CHECK("gbit msc", o->ioctl(&f, IOR('E', 0x24, 8), (uint64_t)(uintptr_t)bits) == 8 && bits[0] == 0x10);
	CHECK("gkey 96", o->ioctl(&f, IOR('E', 0x18, 200), (uint64_t)(uintptr_t)bits) == 96);
	CHECK("gled 8 gsw 8 gsnd 8", o->ioctl(&f, IOR('E', 0x19, 200), (uint64_t)(uintptr_t)bits) == 8 &&
	      o->ioctl(&f, IOR('E', 0x1b, 200), (uint64_t)(uintptr_t)bits) == 8 &&
	      o->ioctl(&f, IOR('E', 0x1a, 200), (uint64_t)(uintptr_t)bits) == 8);
	int32_t ai[6];
	CHECK("gabs no axes: einval", o->ioctl(&f, IOR('E', 0x40, 24), (uint64_t)(uintptr_t)ai) == -EINVAL);
	CHECK("gmtslots einval", o->ioctl(&f, IOR('E', 0x0a, 32), (uint64_t)(uintptr_t)ai) == -EINVAL);
	int rep[2] = {0, 0}, v;
	CHECK("grep 250 33", o->ioctl(&f, 0x80084503, (uint64_t)(uintptr_t)rep) == 0 && rep[0] == 250 && rep[1] == 33);
	rep[0] = 400; rep[1] = 40;
	CHECK("srep", o->ioctl(&f, 0x40084503, (uint64_t)(uintptr_t)rep) == 0);
	int dl, pe;
	input_dev_rep(d, &dl, &pe);
	CHECK("srep taken", dl == 400 && pe == 40);
	CHECK("gversion", o->ioctl(&f, 0x80044501, (uint64_t)(uintptr_t)&v) == 0 && v == 0x10001);
	CHECK("bad nr einval", o->ioctl(&f, IOR('E', 0xff, 4), (uint64_t)(uintptr_t)&v) == -EINVAL);
	CHECK("bad type einval", o->ioctl(&f, IOR('F', 0x01, 4), (uint64_t)(uintptr_t)&v) == -EINVAL);
	CHECK("read 10 einval", o->read(&f, b, 10) == -EINVAL);

	/* keys: a press, a press again while held (dropped, as Linux), an
	 * autorepeat (2), a release */
	struct input_event e[16];
	input_dev_report(d, 4, 4, 0x1e);
	input_dev_report(d, EV_KEY, 30, 1);
	input_dev_sync(d);
	CHECK("held", input_dev_key_held(d, 30) && !input_dev_key_held(d, 31));
	input_dev_report(d, EV_KEY, 30, 1);
	input_dev_sync(d);
	input_dev_report(d, EV_KEY, 30, 2);
	input_dev_sync(d);
	input_dev_report(d, EV_KEY, 30, 0);
	input_dev_report(d, EV_KEY, 0x110, 1);          /* BTN_LEFT: not on a keyboard */
	input_dev_sync(d);
	ssize_t n = o->read(&f, e, sizeof e);
	CHECK("msc, key 1, key 2, key 0", n == 7 * (ssize_t)sizeof e[0] &&
	      e[0].type == 4 && e[0].code == 4 && e[0].value == 0x1e && e[1].type == 1 && e[1].value == 1 &&
	      e[2].type == 0 && e[3].type == 1 && e[3].value == 2 && e[4].type == 0 &&
	      e[5].type == 1 && e[5].value == 0 && e[6].type == 0);

	/* LEDs: changes only; set on every device that has them */
	input_dev_set_leds(2);
	n = o->read(&f, e, sizeof e);
	CHECK("caps lock led", n == 2 * (ssize_t)sizeof e[0] && e[0].type == 0x11 && e[0].code == 1 && e[0].value == 1);
	CHECK("gled", o->ioctl(&f, IOR('E', 0x19, 8), (uint64_t)(uintptr_t)bits) == 8 && bits[0] == 2);
	input_dev_set_leds(2);
	CHECK("led unchanged: nothing", o->read(&f, e, sizeof e) == -EAGAIN);

	/* write: an LED as a compositor sets it */
	struct input_event w[2] = { { .type = 0x11, .code = 0, .value = 1 }, { .type = 0, .code = 0, .value = 0 } };
	CHECK("write 48", o->write(&f, w, sizeof w) == (ssize_t)sizeof w);
	n = o->read(&f, e, sizeof e);
	CHECK("written led comes back", n == 2 * (ssize_t)sizeof e[0] && e[0].type == 0x11 && e[0].code == 0);

	/* the clock: monotonic, boottime, realtime; others EINVAL */
	v = 1; CHECK("clock mono", o->ioctl(&f, 0x400445a0, (uint64_t)(uintptr_t)&v) == 0);
	input_dev_report(d, EV_KEY, 30, 1); input_dev_sync(d);
	n = o->read(&f, e, sizeof e);
	CHECK("mono time", n > 0 && e[0].time.tv_sec == 5 && e[0].time.tv_usec == 250);
	v = 7; CHECK("clock boot", o->ioctl(&f, 0x400445a0, (uint64_t)(uintptr_t)&v) == 0);
	input_dev_report(d, EV_KEY, 30, 0); input_dev_sync(d);
	n = o->read(&f, e, sizeof e);
	CHECK("boot time", n > 0 && e[0].time.tv_sec == 7);
	v = 2; CHECK("clock 2 einval", o->ioctl(&f, 0x400445a0, (uint64_t)(uintptr_t)&v) == -EINVAL);
	v = 4; CHECK("clock 4 einval", o->ioctl(&f, 0x400445a0, (uint64_t)(uintptr_t)&v) == -EINVAL);
	v = 0; CHECK("clock real", o->ioctl(&f, 0x400445a0, (uint64_t)(uintptr_t)&v) == 0);

	/* grab: as Linux, even the grabber cannot grab twice */
	CHECK("ungrab ungrabbed einval", o->ioctl(&f, 0x40044590, 0) == -EINVAL);
	CHECK("grab", o->ioctl(&f, 0x40044590, 1) == 0 && input_dev_grabbed(d));
	CHECK("grab again ebusy", o->ioctl(&f, 0x40044590, 1) == -EBUSY);
	CHECK("open 2", open_node("input/event2", &in, &f2) == 0);
	f2.flags = O_NONBLOCK;
	CHECK("other grab ebusy", o->ioctl(&f2, 0x40044590, 1) == -EBUSY);
	CHECK("other ungrab einval", o->ioctl(&f2, 0x40044590, 0) == -EINVAL);
	input_dev_report(d, EV_KEY, 31, 1); input_dev_sync(d);
	CHECK("grabbed: other gets nothing", o->read(&f2, e, sizeof e) == -EAGAIN);
	CHECK("grabbed: grabber gets it", o->read(&f, e, sizeof e) > 0);
	CHECK("ungrab", o->ioctl(&f, 0x40044590, 0) == 0 && !input_dev_grabbed(d));

	/* revoke: EINVAL with an argument; then dead for this open only */
	CHECK("revoke 1 einval", o->ioctl(&f2, 0x40044591, 1) == -EINVAL);
	CHECK("revoke", o->ioctl(&f2, 0x40044591, 0) == 0);
	CHECK("revoke again enodev", o->ioctl(&f2, 0x40044591, 0) == -ENODEV);
	CHECK("revoked read enodev", o->read(&f2, e, sizeof e) == -ENODEV);
	CHECK("revoked poll hup", (o->poll(&f2) & 0x18) == 0x18);
	input_dev_report(d, EV_KEY, 31, 0); input_dev_sync(d);
	CHECK("the other open lives", o->read(&f, e, sizeof e) > 0);
	o->close(&f2);

	before = stub_nuevents;
	input_dev_gone(d);
	CHECK("two uevents on remove, node first", stub_nuevents == before + 2 &&
	      strstr(stub_uevents[before], "remove@/devices/virtual/input/input") && strstr(stub_uevents[before], "/event2 input") &&
	      !strstr(stub_uevents[before + 1], "/event2 input"));
	o->close(&f);
	CHECK("locks balanced", stub_locks == 0);
}

static void t_mouse(void)
{
	input_dev_info_t i;
	memset(&i, 0, sizeof i);
	strcpy(i.name, "PS/2 Generic Mouse");
	i.keybits[0x110 / 64] |= 7ULL << (0x110 % 64);
	i.relbits = 3;
	struct input_dev *d = input_dev_add(&i);
	vfs_inode_t in; vfs_file_t f;
	CHECK("mouse open", open_node("input/event2", &in, &f) == 0);
	f.flags = O_NONBLOCK;
	vfs_fops_t *o = stub_fops[node("input/event2")];
	uint64_t ev = 0;
	CHECK("mouse ev 7", o->ioctl(&f, IOR('E', 0x20, 8), (uint64_t)(uintptr_t)&ev) == 8 && ev == 7);
	struct input_event e[8];
	for (int k = 0; k < 2; k++) {                   /* the same motion twice: both go */
		input_dev_report(d, 2, 0, 3);
		input_dev_report(d, 2, 1, 0);               /* no motion: nothing */
		input_dev_report(d, 2, 8, 1);               /* REL_WHEEL: not this mouse's */
		input_dev_sync(d);
	}
	ssize_t n = o->read(&f, e, sizeof e);
	CHECK("rel every time", n == 4 * (ssize_t)sizeof e[0] && e[0].type == 2 && e[0].code == 0 && e[0].value == 3 &&
	      e[2].type == 2 && e[2].value == 3);
	o->close(&f);
	input_dev_gone(d);
}

int main(void)
{
	input_dev_uevents_start();
	struct input_dev *d = pad();
	t_nodes_and_ioctls(d);
	t_js(d);
	int u = stub_nuevents;
	t_gone(d);
	CHECK("joystick: input, event and js uevents", u >= 3 && strstr(stub_uevents[2], "/js0 input\nMAJOR=13\nMINOR=0\nDEVNAME=input/js0"));
	t_keyboard();
	t_mouse();
	if (fails) for (int k = 0; k < stub_nuevents; k++) printf("uevent %d: %.120s\n", k, stub_uevents[k]);
	printf("input_dev: %d passed, %d failed\n", passes, fails);
	if (!fails) printf("ALL PASS\n");
	return fails != 0;
}
