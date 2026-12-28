/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * win_pad.c: game controllers for Windows programs, from /dev/input/event*.
 * Which button is which follows Documentation/input/gamepad.rst of Linux, a
 * specification of the interface, and the drivers' well-known habit that
 * controllers of the Xbox kind report X and Y by name and not by place.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "rxpad.h"
#define API __attribute__((visibility("default")))
#define BIT(a, n) ((a)[(n) / 8] >> ((n) % 8) & 1)

struct pad {
	int fd;                                 /* -1 = free */
	char node[32];
	rx_padinfo i;
	rx_padstate s;
	struct input_absinfo abs[ABS_CNT];
	unsigned char hasabs[ABS_CNT / 8 + 1];
	signed char btn[KEY_CNT - BTN_MISC];    /* number of a button, -1 = none */
	uint32_t down;                          /* directions of a cross made of buttons */
	uint32_t keys[(KEY_CNT + 31) / 32];
	int32_t val[ABS_CNT];
	int effect;
	int sony;                               /* X and Y by place */
};
static struct pad pads[RXPAD_SLOTS];
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int watch = -1, started;
static uint32_t nextid;
static int64_t looked;

static int64_t ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000ll + t.tv_nsec / 1000000; }

/* -32768..32767 out of the device's range, still when it is still */
static int32_t norm(const struct input_absinfo *a, int32_t v)
{
	int64_t lo = a->minimum, hi = a->maximum, n = v;
	if (hi <= lo) return 0;
	if (n < lo) n = lo;
	if (n > hi) n = hi;
	return (int32_t)((n - lo) * 65535 / (hi - lo) - 32768);
}
static int axis_code(const struct pad *p, int a)
{
	static const int code[RXPAD_AXES] = { ABS_X, ABS_Y, ABS_Z, ABS_RX, ABS_RY, ABS_RZ, ABS_THROTTLE, ABS_RUDDER };
	int c = code[a];
	if (a == RXA_SL0 && !BIT(p->hasabs, c)) c = BIT(p->hasabs, ABS_GAS) ? ABS_GAS : ABS_WHEEL;
	if (a == RXA_SL1 && !BIT(p->hasabs, c)) c = ABS_BRAKE;
	return BIT(p->hasabs, c) ? c : -1;
}
static int key(const struct pad *p, int k) { return p->keys[k / 32] >> (k % 32) & 1; }
static int hat_of(int x, int y) { static const int t[9] = { 31500, 0, 4500, 27000, -1, 9000, 22500, 18000, 13500 }; return t[((y > 0) - (y < 0) + 1) * 3 + (x > 0) - (x < 0) + 1]; }

/* the state for programs, from what the device has said */
static void refresh(struct pad *p)
{
	rx_padstate s = { .packet = p->s.packet };
	for (int k = BTN_MISC; k < KEY_CNT; k++) if (p->btn[k - BTN_MISC] >= 0 && key(p, k)) s.buttons |= 1u << p->btn[k - BTN_MISC];
	for (int a = 0; a < RXPAD_AXES; a++) { int c = axis_code(p, a); if (c >= 0) s.axis[a] = norm(&p->abs[c], p->val[c]); }
	for (int h = 0; h < 4; h++) { int c = ABS_HAT0X + 2 * h; s.hat[h] = BIT(p->hasabs, c) ? hat_of(p->val[c], p->val[c + 1]) : -1; }
	int dx = key(p, BTN_DPAD_RIGHT) - key(p, BTN_DPAD_LEFT), dy = key(p, BTN_DPAD_DOWN) - key(p, BTN_DPAD_UP);
	if (dx || dy) s.hat[0] = hat_of(dx, dy);
	if (p->i.gamepad) {
		static const struct { int k; uint32_t b; } t[] = { { BTN_SOUTH, 0x1000 }, { BTN_EAST, 0x2000 }, { BTN_TL, 0x100 }, { BTN_TR, 0x200 }, { BTN_SELECT, 0x20 }, { BTN_START, 0x10 }, { BTN_MODE, 0x400 }, { BTN_THUMBL, 0x40 }, { BTN_THUMBR, 0x80 },
			{ BTN_DPAD_UP, 1 }, { BTN_DPAD_DOWN, 2 }, { BTN_DPAD_LEFT, 4 }, { BTN_DPAD_RIGHT, 8 } };
		for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (key(p, t[i].k)) s.xbuttons |= t[i].b;
		if (key(p, BTN_NORTH)) s.xbuttons |= p->sony ? 0x8000 : 0x4000;
		if (key(p, BTN_WEST)) s.xbuttons |= p->sony ? 0x4000 : 0x8000;
		int hx = p->val[ABS_HAT0X], hy = p->val[ABS_HAT0Y];
		if (BIT(p->hasabs, ABS_HAT0X)) s.xbuttons |= (hx < 0 ? 4 : hx > 0 ? 8 : 0) | (hy < 0 ? 1 : hy > 0 ? 2 : 0);
		s.lx = s.axis[RXA_X];
		s.ly = -1 - s.axis[RXA_Y];
		int rx = BIT(p->hasabs, ABS_RX) ? ABS_RX : ABS_Z, ry = BIT(p->hasabs, ABS_RY) ? ABS_RY : ABS_RZ;
		if (BIT(p->hasabs, rx)) s.rx = norm(&p->abs[rx], p->val[rx]);
		if (BIT(p->hasabs, ry)) s.ry = -1 - norm(&p->abs[ry], p->val[ry]);
		/* triggers: axes of their own, or only buttons */
		int lt = rx == ABS_RX && BIT(p->hasabs, ABS_Z) ? ABS_Z : BIT(p->hasabs, ABS_HAT2Y) ? ABS_HAT2Y : BIT(p->hasabs, ABS_BRAKE) ? ABS_BRAKE : -1, rt = rx == ABS_RX && BIT(p->hasabs, ABS_RZ) ? ABS_RZ : BIT(p->hasabs, ABS_HAT2X) ? ABS_HAT2X : BIT(p->hasabs, ABS_GAS) ? ABS_GAS : -1;
		s.lt = lt >= 0 ? (norm(&p->abs[lt], p->val[lt]) + 32768) >> 8 : key(p, BTN_TL2) ? 255 : 0;
		s.rt = rt >= 0 ? (norm(&p->abs[rt], p->val[rt]) + 32768) >> 8 : key(p, BTN_TR2) ? 255 : 0;
	}
	if (memcmp(&s, &p->s, sizeof s)) { s.packet++; p->s = s; }
}

static void drop(struct pad *p) { close(p->fd); p->fd = -1; memset(&p->i, 0, sizeof p->i); }
/* everything the device says by itself is asked again: after opening, and when events were lost */
static void ask(struct pad *p)
{
	unsigned char k[KEY_CNT / 8 + 1] = { 0 };
	ioctl(p->fd, EVIOCGKEY(sizeof k), k);
	for (int i = 0; i < KEY_CNT; i++) if (BIT(k, i)) p->keys[i / 32] |= 1u << (i % 32); else p->keys[i / 32] &= ~(1u << (i % 32));
	for (int i = 0; i < ABS_CNT; i++) if (BIT(p->hasabs, i) && ioctl(p->fd, EVIOCGABS(i), &p->abs[i]) >= 0) p->val[i] = p->abs[i].value;
}
static void open_node(const char *node)
{
	struct pad *p = NULL;
	char path[64];
	if (strlen(node) >= sizeof p->node) return;
	unsigned char keys[KEY_CNT / 8 + 1] = { 0 }, ev[EV_CNT / 8 + 1] = { 0 }, ff[FF_CNT / 8 + 1] = { 0 }, abs[ABS_CNT / 8 + 1] = { 0 };
	struct input_id id;
	for (int i = 0; i < RXPAD_SLOTS; i++) if (pads[i].fd >= 0 && !strcmp(pads[i].node, node)) return;
	for (int i = 0; i < RXPAD_SLOTS && !p; i++) if (pads[i].fd < 0) p = &pads[i];
	if (!p) return;
	snprintf(path, sizeof path, "/dev/input/%.31s", node);
	int fd = open(path, O_RDWR | O_NONBLOCK | O_CLOEXEC), rw = fd >= 0;
	if (fd < 0) fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) return;
	if (ioctl(fd, EVIOCGBIT(0, sizeof ev), ev) < 0 || ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) < 0 || ioctl(fd, EVIOCGID, &id) < 0) { close(fd); return; }
	ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abs), abs);
	int game = BIT(keys, BTN_SOUTH) && (BIT(abs, ABS_X) || BIT(keys, BTN_DPAD_UP)), joy = 0;
	for (int k = BTN_JOYSTICK; k < BTN_DIGI; k++) if (BIT(keys, k)) joy = 1;
	if (!game && !(joy && BIT(abs, ABS_X)) && !BIT(keys, BTN_TRIGGER_HAPPY)) { close(fd); return; }
	memset(p, 0, sizeof *p);
	p->fd = fd;
	snprintf(p->node, sizeof p->node, "%.31s", node);
	if (ioctl(fd, EVIOCGNAME(sizeof p->i.name - 1), p->i.name) < 0) strcpy(p->i.name, "Game controller");
	p->i.bus = id.bustype; p->i.vendor = id.vendor; p->i.product = id.product; p->i.version = id.version;
	p->i.gamepad = (uint32_t)game;
	p->i.id = ++nextid;
	p->sony = id.vendor == 0x054c || id.vendor == 0x057e;
	memcpy(p->hasabs, abs, sizeof abs);
	memset(p->btn, -1, sizeof p->btn);
	/* buttons in the device's order: those of a joystick first, then all others */
	int n = 0;
	for (int k = BTN_JOYSTICK; k < BTN_DIGI && n < RXPAD_BUTTONS; k++) if (BIT(keys, k)) p->btn[k - BTN_MISC] = (signed char)n++;
	for (int k = BTN_TRIGGER_HAPPY; k < KEY_CNT && n < RXPAD_BUTTONS; k++) if (BIT(keys, k)) p->btn[k - BTN_MISC] = (signed char)n++;
	for (int k = BTN_MISC; k < BTN_MOUSE && n < RXPAD_BUTTONS; k++) if (BIT(keys, k)) p->btn[k - BTN_MISC] = (signed char)n++;
	p->i.buttons = (uint32_t)n;
	for (int a = 0; a < RXPAD_AXES; a++) if (axis_code(p, a) >= 0) p->i.axes |= 1u << a;
	for (int h = 0; h < 4; h++) if (BIT(abs, ABS_HAT0X + 2 * h)) p->i.hats++;
	if (!p->i.hats && BIT(keys, BTN_DPAD_UP)) p->i.hats = 1;
	p->effect = -1;
	if (rw && BIT(ev, EV_FF) && ioctl(fd, EVIOCGBIT(EV_FF, sizeof ff), ff) >= 0 && BIT(ff, FF_RUMBLE)) p->i.rumble = 1;
	ask(p);
	refresh(p);
}
static void look(void)
{
	char b[4096] __attribute__((aligned(8)));
	int news = !started;
	started = 1;
	if (watch < 0) { watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC); if (watch >= 0) inotify_add_watch(watch, "/dev/input", IN_CREATE | IN_ATTRIB | IN_DELETE); }
	while (watch >= 0 && read(watch, b, sizeof b) > 0) news = 1;
	/* without inotify, and for rights that come late */
	int64_t t = ms();
	if (watch < 0 && t - looked > 2000) news = 1;
	if (!news) return;
	looked = t;
	DIR *d = opendir("/dev/input");
	if (!d) return;
	for (struct dirent *e; (e = readdir(d)); ) if (!strncmp(e->d_name, "event", 5)) open_node(e->d_name);
	closedir(d);
}
static void drain(struct pad *p)
{
	struct input_event e[64];
	int any = 0;
	for (;;) {
		ssize_t n = read(p->fd, e, sizeof e);
		if (n < 0) { if (errno == EINTR) continue; if (errno != EAGAIN) { drop(p); return; } break; }
		if (n < (ssize_t)sizeof *e) break;
		for (int i = 0; i < (int)(n / (ssize_t)sizeof *e); i++) {
			any = 1;
			if (e[i].type == EV_KEY && e[i].code < KEY_CNT) { if (e[i].value) p->keys[e[i].code / 32] |= 1u << (e[i].code % 32); else p->keys[e[i].code / 32] &= ~(1u << (e[i].code % 32)); }
			else if (e[i].type == EV_ABS && e[i].code < ABS_CNT) p->val[e[i].code] = e[i].value;
			else if (e[i].type == EV_SYN && e[i].code == SYN_DROPPED) ask(p);
		}
	}
	if (any) refresh(p);
}

static void begin(void) { pthread_mutex_lock(&lock); if (!started) for (int i = 0; i < RXPAD_SLOTS; i++) pads[i].fd = -1; look(); }
static int RX_SYSV api_info(int slot, rx_padinfo *o)
{
	int r = 0;
	if (slot < 0 || slot >= RXPAD_SLOTS) return 0;
	begin();
	if (pads[slot].fd >= 0) drain(&pads[slot]);
	if (pads[slot].fd >= 0) { *o = pads[slot].i; r = 1; }
	pthread_mutex_unlock(&lock);
	return r;
}
static int RX_SYSV api_state(int slot, rx_padstate *o)
{
	int r = 0;
	if (slot < 0 || slot >= RXPAD_SLOTS) return 0;
	begin();
	if (pads[slot].fd >= 0) drain(&pads[slot]);
	if (pads[slot].fd >= 0) { *o = pads[slot].s; r = 1; }
	pthread_mutex_unlock(&lock);
	return r;
}
static int RX_SYSV api_rumble(int slot, uint32_t low, uint32_t high)
{
	int r = 0;
	if (slot < 0 || slot >= RXPAD_SLOTS) return 0;
	begin();
	struct pad *p = &pads[slot];
	if (p->fd >= 0) {
		r = 1;
		if (p->i.rumble) {
			struct ff_effect e = { .type = FF_RUMBLE, .id = (__s16)p->effect, .replay = { .length = 0xffff } };
			e.u.rumble.strong_magnitude = (__u16)(low > 65535 ? 65535 : low);
			e.u.rumble.weak_magnitude = (__u16)(high > 65535 ? 65535 : high);
			if (ioctl(p->fd, EVIOCSFF, &e) >= 0) { p->effect = e.id; struct input_event v = { .type = EV_FF, .code = (__u16)e.id, .value = low || high }; if (write(p->fd, &v, sizeof v) < 0) r = 1; }
		}
	}
	pthread_mutex_unlock(&lock);
	return r;
}
static int RX_SYSV api_wait(int t)
{
	struct pollfd f[RXPAD_SLOTS + 1];
	int n = 0;
	begin();
	for (int i = 0; i < RXPAD_SLOTS; i++) if (pads[i].fd >= 0) f[n++] = (struct pollfd){ pads[i].fd, POLLIN, 0 };
	if (watch >= 0) f[n++] = (struct pollfd){ watch, POLLIN, 0 };
	pthread_mutex_unlock(&lock);
	return poll(f, (nfds_t)n, t) > 0;
}
static const rx_pad_t table = { api_info, api_state, api_rumble, api_wait };
API const rx_pad_t *rx_pad(void) { return &table; }
