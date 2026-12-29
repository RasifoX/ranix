/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Input devices with a node each: /dev/input/eventN (evdev) and /dev/input/jsN
 * (the joystick interface). See include/kernel/input_dev.h.
 *
 * evdev: struct input_event records, and the ioctls programs ask before they
 * trust a device (EVIOCGBIT, EVIOCGABS, EVIOCGNAME, EVIOCGID, EVIOCGKEY, ...),
 * which is what libevdev (libinput, Xorg), SDL, GLFW and Wine's winebus read.
 * js: 8-byte js_event records, buttons and axes numbered in code order, axes
 * scaled to -32767..32767, and on open one "init" event per button and axis.
 *
 * Each open is a client with its own queue and its own clock (EVIOCSCLOCKID:
 * realtime by default, as on Linux). A device's values are kept, so only
 * changes go out; a report ends with SYN_REPORT. A client that falls behind
 * loses its queue and gets SYN_DROPPED, as on Linux. Nodes are never
 * unregistered (devfs has no unregister): a device that leaves is hidden, and
 * its slot is reused once its last reader closes.
 */
#include <kernel/input_dev.h>
#include <kernel/input.h>
#include <kernel/fs/devfs.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/errno.h>
#include <kernel/time.h>
#include <kernel/board.h>
#include <kernel/uevent.h>
#include <kernel/sleep.h>
#include <kernel/poll.h>

#define IDEV_MAX  INPUT_DEV_MAX
#define CL_RING   256
#define FRAME_MAX 96                       /* ten slots with five values and their numbers fit */
#define MT_AXES   (INPUT_ABS_MT_LAST - INPUT_ABS_MT_FIRST + 1)

struct js_event { uint32_t time; int16_t value; uint8_t type, number; };

typedef struct ev_client {
	struct input_dev *dev;
	struct ev_client *next;
	int      js;
	int      clk;                          /* 0 realtime, 1 monotonic, 2 boottime */
	int      revoked;                      /* EVIOCREVOKE: this open is dead */
	uint32_t head, tail;
	struct input_event q[CL_RING];
	struct js_event    jq[CL_RING];
} ev_client_t;

typedef struct input_dev {
	input_dev_info_t info;
	uint64_t     evbits;
	char         ev_name[16], js_name[16];
	int          slot, number;             /* eventN = slot + 1, inputK = number */
	uint8_t      registered, present;
	int          opens;
	spinlock_t   lock;
	wait_queue_t wq;
	ev_client_t *clients, *grab;
	int32_t      absval[64];
	int          mtslots, mtslot;          /* 0: no slots; the one being reported (absval: the one readers know) */
	int32_t      mtval[INPUT_MT_SLOTS][MT_AXES];
	uint64_t     keystate[INPUT_DEV_KEYS / 64];
	uint32_t     ledstate, swstate;
	int          rep[2];                   /* REP_DELAY, REP_PERIOD in ms */
	struct input_event frame[FRAME_MAX];
	int          nframe;
} input_dev_t;

static input_dev_t *g_idev[IDEV_MAX];      /* made when a device first takes the slot, then kept */
static spinlock_t g_idev_lock = SPINLOCK_INIT;
static int g_input_seq;                    /* inputK numbers, never reused, as Linux's */
static vfs_fops_t evd_fops, jsd_fops;

static int bit(const uint64_t *b, uint32_t n) { return b[n / 64] >> (n % 64) & 1; }

static int any(const uint64_t *b, int words)
{
	for (int i = 0; i < words; i++) if (b[i]) return 1;
	return 0;
}

/* ---- the driver's side ---- */

static void name_node(char *out, const char *base, int n)
{
	int k = 0;
	while (base[k]) { out[k] = base[k]; k++; }
	if (n >= 10) out[k++] = (char)('0' + n / 10);
	out[k++] = (char)('0' + n % 10);
	out[k] = 0;
}

static void idev_uevent(input_dev_t *d, const char *action);

input_dev_t *input_dev_add(const input_dev_info_t *info)
{
	input_dev_t *fresh = kmalloc(sizeof(*fresh)), *d = 0;
	int slot = 0;
	uint64_t f = spin_lock_irq(&g_idev_lock);
	for (int i = 0; i < IDEV_MAX && !d; i++) {
		if (!g_idev[i]) { g_idev[i] = fresh; fresh = 0; }
		if (!g_idev[i]) break;             /* no memory for another */
		if (!g_idev[i]->present && !g_idev[i]->opens) { d = g_idev[i]; slot = i; }
	}
	if (d) {
		d->present = 1;
		d->number = g_input_seq++;
	}
	spin_unlock_irq(&g_idev_lock, f);
	kfree(fresh);
	if (!d) return 0;
	d->info = *info;
	d->info.name[sizeof d->info.name - 1] = 0;
	d->info.phys[sizeof d->info.phys - 1] = 0;
	d->info.uniq[sizeof d->info.uniq - 1] = 0;
	d->slot = slot;
	d->evbits = 1u << EV_SYN;
	if (any(d->info.keybits, INPUT_DEV_KEYS / 64)) d->evbits |= 1u << EV_KEY;
	if (d->info.relbits) d->evbits |= 1u << INPUT_EV_REL;
	if (d->info.absbits) d->evbits |= 1u << EV_ABS;
	if (d->info.mscbits) d->evbits |= 1u << INPUT_EV_MSC;
	if (d->info.swbits)  d->evbits |= 1u << INPUT_EV_SW;
	if (d->info.ledbits) d->evbits |= 1u << INPUT_EV_LED;
	if (d->info.rep)     d->evbits |= 1u << INPUT_EV_REP;
	d->rep[0] = 250;                                 /* Linux's input core defaults */
	d->rep[1] = 33;
	memset(d->absval, 0, sizeof d->absval);
	memset(d->keystate, 0, sizeof d->keystate);
	d->ledstate = d->swstate = 0;
	d->nframe = 0;
	d->grab = 0;
	for (int a = 0; a < 64; a++)                    /* a centred stick reads as centred */
		if (d->info.absbits >> a & 1) d->absval[a] = d->info.absmin[a] < 0 ? 0 : d->info.absmin[a];
	d->mtslots = d->mtslot = 0;
	if (d->info.absbits >> INPUT_ABS_MT_SLOT & 1) {
		int n = d->info.absmax[INPUT_ABS_MT_SLOT] + 1;
		d->mtslots = n < 1 ? 1 : n > INPUT_MT_SLOTS ? INPUT_MT_SLOTS : n;
	}
	memset(d->mtval, 0, sizeof d->mtval);
	for (int s = 0; s < INPUT_MT_SLOTS; s++) d->mtval[s][INPUT_ABS_MT_TRACKING_ID - INPUT_ABS_MT_FIRST] = -1;
	if (!d->registered) {
		d->lock = (spinlock_t)SPINLOCK_INIT;
		wait_queue_init(&d->wq);
		name_node(d->ev_name, "input/event", slot + 1);
		name_node(d->js_name, "input/js", slot);
		devfs_register_device_gid_priv(d->ev_name, S_IFCHR | 0660, DEVFS_GID_INPUT,
		                               (dev_t)(0x0D00 + 64 + slot + 1), &evd_fops, d);
		devfs_register_device_gid_priv(d->js_name, S_IFCHR | 0660, DEVFS_GID_INPUT,
		                               (dev_t)(0x0D00 + slot), &jsd_fops, d);
		d->registered = 1;
	}
	devfs_set_hidden(d->ev_name, 0);
	devfs_set_hidden(d->js_name, !d->info.joystick);
	idev_uevent(d, "add");
	return d;
}

/* Linux's input_defuzz_abs_event: noise around the last value is dropped, a small
 * move pulled towards it */
static int32_t defuzz(int32_t v, int32_t old, int32_t fuzz)
{
	int64_t d = (int64_t)v - old;
	if (d < 0) d = -d;
	if (fuzz <= 0) return v;
	if (d < fuzz / 2) return old;
	if (d < fuzz) return (int32_t)(((int64_t)old * 3 + v) / 4);
	if (d < (int64_t)fuzz * 2) return (int32_t)(((int64_t)old + v) / 2);
	return v;
}

static int is_mt(const input_dev_t *d, unsigned code)
{
	return d->mtslots && code >= INPUT_ABS_MT_FIRST && code <= INPUT_ABS_MT_LAST && (d->info.absbits >> code & 1);
}

static void frame_put(input_dev_t *d, uint16_t type, uint16_t code, int32_t value)
{
	if (d->nframe >= FRAME_MAX) return;
	struct input_event *e = &d->frame[d->nframe++];
	e->type = type;
	e->code = code;
	e->value = value;
}

/* A slot's axis: 1 when its value is new, with the slot's number in the frame
 * before it if the readers are at another. d->lock held. */
static int mt_report(input_dev_t *d, uint16_t code, int32_t *value)
{
	int32_t *v = &d->mtval[d->mtslot][code - INPUT_ABS_MT_FIRST];
	if (code != INPUT_ABS_MT_TRACKING_ID) *value = defuzz(*value, *v, d->info.absfuzz[code]);
	if (*v == *value || d->nframe + 2 > FRAME_MAX) return 0;
	*v = *value;
	if (d->absval[INPUT_ABS_MT_SLOT] != d->mtslot) {
		d->absval[INPUT_ABS_MT_SLOT] = d->mtslot;
		frame_put(d, EV_ABS, INPUT_ABS_MT_SLOT, d->mtslot);
	}
	return 1;
}

int input_dev_is_open(struct input_dev *d) { return d && __atomic_load_n(&d->opens, __ATOMIC_RELAXED) > 0; }

void input_dev_report(input_dev_t *d, uint16_t type, uint16_t code, int32_t value)
{
	if (!d) return;
	uint64_t f = spin_lock_irq(&d->lock);
	int pass = 0;
	switch (type) {
	case EV_KEY:
		if (code >= INPUT_DEV_KEYS || !bit(d->info.keybits, code)) break;
		if (value == 2) {             /* an autorepeat: passes and changes no state, */
			pass = 1;                 /* as Linux's input_get_disposition */
			break;
		}
		value = !!value;
		if (bit(d->keystate, code) != value) {   /* a press while held is dropped */
			pass = 1;
			if (value) d->keystate[code / 64] |= 1ULL << (code % 64);
			else       d->keystate[code / 64] &= ~(1ULL << (code % 64));
		}
		break;
	case INPUT_EV_REL:
		pass = code < 16 && (d->info.relbits >> code & 1) && value;
		break;
	case EV_ABS:
		if (d->mtslots && code == INPUT_ABS_MT_SLOT) {
			if (value >= 0 && value < d->mtslots) d->mtslot = value;
			break;
		}
		if (is_mt(d, code)) {
			pass = mt_report(d, code, &value);
			break;
		}
		if (code < 64) value = defuzz(value, d->absval[code], d->info.absfuzz[code]);
		if (code < 64 && (d->info.absbits >> code & 1) && d->absval[code] != value) {
			d->absval[code] = value;
			pass = 1;
		}
		break;
	case INPUT_EV_MSC:
		pass = code < 8 && (d->info.mscbits >> code & 1);
		break;
	case INPUT_EV_LED: case INPUT_EV_SW: {
		uint32_t caps = type == INPUT_EV_LED ? d->info.ledbits : d->info.swbits;
		uint32_t *st = type == INPUT_EV_LED ? &d->ledstate : &d->swstate;
		value = !!value;
		if (code < 32 && (caps >> code & 1) && (int32_t)(*st >> code & 1) != value) {
			*st ^= 1u << code;
			pass = 1;
		}
		break;
	}
	}
	if (pass && d->info.event && (type == INPUT_EV_LED || type == INPUT_EV_MSC))
		d->info.event(d->info.ctx, type, code, value);
	if (pass) frame_put(d, type, code, value);
	spin_unlock_irq(&d->lock, f);
}

/* js numbering: buttons and axes in code order */
static int js_index(const uint64_t *bits, uint32_t code)
{
	int n = 0;
	for (uint32_t i = 0; i < code; i++) n += bit(bits, i);
	return n;
}

static int16_t js_scale(const input_dev_t *d, uint16_t code, int32_t v)
{
	int64_t lo = d->info.absmin[code], hi = d->info.absmax[code];
	if (hi <= lo) return 0;
	int64_t s = (int64_t)(v - lo) * 65534 / (hi - lo) - 32767;
	return (int16_t)(s < -32767 ? -32767 : s > 32767 ? 32767 : s);
}

static void cl_push_js(input_dev_t *d, ev_client_t *c, const struct input_event *e, uint8_t init)
{
	struct js_event j;
	if (e->type != EV_KEY && e->type != EV_ABS) return;
	j.time = (uint32_t)(kernel_ticks * 1000 / TIMER_HZ);
	if (e->type == EV_KEY) {
		j.type = 1 | init;
		j.number = (uint8_t)js_index(d->info.keybits, e->code);
		j.value = (int16_t)(e->value != 0);
	} else {
		j.type = 2 | init;
		j.number = (uint8_t)js_index(&d->info.absbits, e->code);
		j.value = js_scale(d, e->code, e->value);
	}
	uint32_t next = (c->head + 1) % CL_RING;
	if (next == c->tail) c->tail = (c->tail + 1) % CL_RING;   /* js keeps the newest */
	c->jq[c->head] = j;
	c->head = next;
}

/* One event into an evdev client's queue; d->lock held */
static void cl_put(ev_client_t *c, const struct input_event *e)
{
	c->q[c->head] = *e;
	c->head = (c->head + 1) % CL_RING;
}

/* the time of a frame on the three clocks a client can pick */
typedef struct { int64_t sec[3], usec[3]; } ev_time_t;

static void ev_now(ev_time_t *t)
{
	int64_t ms, mn, rs, rn, bs, bn;
	ranix_times_at(mono_ns(), &ms, &mn, &rs, &rn);
	clock_boot_offset(&bs, &bn);
	bs += ms; bn += mn;
	if (bn >= 1000000000LL) { bs++; bn -= 1000000000LL; }
	t->sec[0] = rs; t->usec[0] = rn / 1000;
	t->sec[1] = ms; t->usec[1] = mn / 1000;
	t->sec[2] = bs; t->usec[2] = bn / 1000;
}

/* One frame and its SYN_REPORT into an evdev client; d->lock held. */
static void cl_push_ev(input_dev_t *d, ev_client_t *c, const ev_time_t *t)
{
	uint32_t used = (c->head - c->tail) % CL_RING;
	struct input_event syn = { .type = EV_SYN, .code = 0, .value = 0 };
	syn.time.tv_sec = t->sec[c->clk];
	syn.time.tv_usec = t->usec[c->clk];
	if (used + (uint32_t)d->nframe + 1 >= CL_RING) {
		c->tail = c->head;                     /* fell behind: start over */
		syn.code = 3;                          /* SYN_DROPPED */
		cl_put(c, &syn);
		return;
	}
	for (int i = 0; i < d->nframe; i++) {
		struct input_event e = d->frame[i];
		e.time = syn.time;
		cl_put(c, &e);
	}
	cl_put(c, &syn);
}

void input_dev_sync(input_dev_t *d)
{
	if (!d) return;
	ev_time_t t;
	ev_now(&t);
	uint64_t f = spin_lock_irq(&d->lock);
	int some = d->nframe > 0;
	for (ev_client_t *c = d->clients; c && some; c = c->next) {
		if ((d->grab && d->grab != c) || c->revoked) continue;
		if (!c->js) { cl_push_ev(d, c, &t); continue; }
		for (int i = 0; i < d->nframe; i++) cl_push_js(d, c, &d->frame[i], 0);
	}
	d->nframe = 0;
	spin_unlock_irq(&d->lock, f);
	if (some) poll_src_wake(&d->wq, POLLIN_SET);
}

void input_dev_gone(input_dev_t *d)
{
	if (!d) return;
	idev_uevent(d, "remove");
	devfs_set_hidden(d->ev_name, 1);
	devfs_set_hidden(d->js_name, 1);
	uint64_t f = spin_lock_irq(&d->lock);
	d->info.event = NULL;                  /* its owner may go now */
	spin_unlock_irq(&d->lock, f);
	f = spin_lock_irq(&g_idev_lock);
	d->present = 0;
	spin_unlock_irq(&g_idev_lock, f);
	poll_src_gone(&d->wq);
}

int input_dev_key_held(input_dev_t *d, unsigned code)
{
	return d && code < INPUT_DEV_KEYS && bit(d->keystate, code);
}

int input_dev_grabbed(input_dev_t *d)
{
	return d && __atomic_load_n(&d->grab, __ATOMIC_RELAXED) != 0;
}

void input_dev_rep(input_dev_t *d, int *delay, int *period)
{
	*delay = d ? d->rep[0] : 250;
	*period = d ? d->rep[1] : 33;
}

void input_dev_set_leds(unsigned leds)
{
	for (int i = 0; i < IDEV_MAX; i++) {
		input_dev_t *d = g_idev[i];
		if (!d || !d->present || !d->info.ledbits) continue;
		for (uint16_t l = 0; l < 3; l++) input_dev_report(d, INPUT_EV_LED, l, leds >> l & 1);
		input_dev_sync(d);
	}
}

/* ---- for /sys (drivers/input/input_sysfs.c) ---- */

input_dev_t *input_dev_slot(int slot)
{
	if (slot < 0 || slot >= IDEV_MAX || !g_idev[slot] || !g_idev[slot]->present) return 0;
	return g_idev[slot];
}
int input_dev_number(input_dev_t *d) { return d->number; }
int input_dev_event_index(input_dev_t *d) { return d->slot + 1; }
const input_dev_info_t *input_dev_info(input_dev_t *d) { return &d->info; }
uint64_t input_dev_evbits(input_dev_t *d) { return d->evbits; }

/* ---- Linux's text for a device: drivers/input/input.c ---- */

static int put_s(char *o, int cap, int n, const char *s)
{
	while (*s && n < cap - 1) o[n++] = *s++;
	return n;
}

static int put_hex(char *o, int cap, int n, uint64_t v, int upper, int width)
{
	const char *h = upper ? "0123456789ABCDEF" : "0123456789abcdef";
	char t[16];
	int k = 0;
	do { t[k++] = h[v & 15]; v >>= 4; } while (v);
	while (k < width) t[k++] = '0';
	while (k && n < cap - 1) o[n++] = t[--k];
	return n;
}

/* input_print_bitmap: the words from the highest set one down, "%lx" each,
 * one space apart; "0" when none is set. max is the type's *_MAX. */
int input_dev_bitmap_text(char *o, const uint64_t *bits, int max)
{
	int n = 0, started = 0, cap = 256;
	for (int i = (max + 63) / 64 - 1; i >= 0; i--) {
		if (!bits[i] && !started) continue;
		if (started) o[n++] = ' ';
		n = put_hex(o, cap, n, bits[i], 0, 1);
		started = 1;
	}
	if (!started) o[n++] = '0';
	o[n] = 0;
	return n;
}

static int modalias_bits(char *o, int cap, int n, char letter, const uint64_t *bits, int from, int max)
{
	if (n < cap - 1) o[n++] = letter;
	for (int i = from; i < max; i++)
		if (bit(bits, (uint32_t)i)) {
			n = put_hex(o, cap, n, (uint64_t)i, 1, 1);
			if (n < cap - 1) o[n++] = ',';
		}
	return n;
}

int input_dev_modalias(input_dev_t *d, char *o, int cap)
{
	const input_dev_info_t *in = &d->info;
	uint64_t z[2] = { 0, 0 }, ev = d->evbits, rel = in->relbits, abs = in->absbits, msc = in->mscbits;
	uint64_t led = in->ledbits, sw = in->swbits;
	int n = put_s(o, cap, 0, "input:b");
	n = put_hex(o, cap, n, in->bustype, 1, 4);
	n = put_s(o, cap, n, "v"); n = put_hex(o, cap, n, in->vendor, 1, 4);
	n = put_s(o, cap, n, "p"); n = put_hex(o, cap, n, in->product, 1, 4);
	n = put_s(o, cap, n, "e"); n = put_hex(o, cap, n, in->version, 1, 4);
	n = put_s(o, cap, n, "-");
	n = modalias_bits(o, cap, n, 'e', &ev, 0, 0x1f);
	n = modalias_bits(o, cap, n, 'k', in->keybits, 0x71, 0x2ff);     /* KEY_MIN_INTERESTING */
	n = modalias_bits(o, cap, n, 'r', &rel, 0, 0x0f);
	n = modalias_bits(o, cap, n, 'a', &abs, 0, 0x3f);
	n = modalias_bits(o, cap, n, 'm', &msc, 0, 0x07);
	n = modalias_bits(o, cap, n, 'l', &led, 0, 0x0f);
	n = modalias_bits(o, cap, n, 's', z, 0, 0x07);
	n = modalias_bits(o, cap, n, 'f', z, 0, 0x7f);
	n = modalias_bits(o, cap, n, 'w', &sw, 0, 0x10);
	o[n] = 0;
	return n;
}

/* input_dev_uevent: the keys inputK's uevent file and events carry */
/* What the device can do, a line per type it has: "EV=120013", each after pre */
static int put_bitmaps(input_dev_t *d, char *o, int cap, int n, const char *pre)
{
	const input_dev_info_t *in = &d->info;
	const uint64_t prop = in->propbits, rel = in->relbits, msc = in->mscbits, led = in->ledbits, sw = in->swbits;
	const struct { const char *name; int type; const uint64_t *bits; int max; } maps[] = {
		{ "PROP=", -1, &prop, 0x1f },              { "EV=", -1, &d->evbits, 0x1f },
		{ "KEY=", EV_KEY, in->keybits, 0x2ff },    { "REL=", INPUT_EV_REL, &rel, 0x0f },
		{ "ABS=", EV_ABS, &in->absbits, 0x3f },    { "MSC=", INPUT_EV_MSC, &msc, 0x07 },
		{ "LED=", INPUT_EV_LED, &led, 0x0f },      { "SW=", INPUT_EV_SW, &sw, 0x10 },
	};
	char b[256];
	for (unsigned i = 0; i < sizeof(maps) / sizeof(maps[0]); i++) {
		if (maps[i].type >= 0 && !(d->evbits >> maps[i].type & 1)) continue;
		input_dev_bitmap_text(b, maps[i].bits, maps[i].max);
		n = put_s(o, cap, n, pre); n = put_s(o, cap, n, maps[i].name);
		n = put_s(o, cap, n, b);   n = put_s(o, cap, n, "\n");
	}
	return n;
}

int input_dev_uevent_text(input_dev_t *d, char *o, int cap)
{
	const input_dev_info_t *in = &d->info;
	int n = put_s(o, cap, 0, "PRODUCT=");
	n = put_hex(o, cap, n, in->bustype, 0, 1); n = put_s(o, cap, n, "/");
	n = put_hex(o, cap, n, in->vendor, 0, 1);  n = put_s(o, cap, n, "/");
	n = put_hex(o, cap, n, in->product, 0, 1); n = put_s(o, cap, n, "/");
	n = put_hex(o, cap, n, in->version, 0, 1);
	n = put_s(o, cap, n, "\nNAME=\""); n = put_s(o, cap, n, in->name); n = put_s(o, cap, n, "\"\n");
	if (in->phys[0]) { n = put_s(o, cap, n, "PHYS=\""); n = put_s(o, cap, n, in->phys); n = put_s(o, cap, n, "\"\n"); }
	if (in->uniq[0]) { n = put_s(o, cap, n, "UNIQ=\""); n = put_s(o, cap, n, in->uniq); n = put_s(o, cap, n, "\"\n"); }
	n = put_bitmaps(d, o, cap, n, "");
	n = put_s(o, cap, n, "MODALIAS=");
	n += input_dev_modalias(d, o + n, cap - n);
	n = put_s(o, cap, n, "\n");
	o[n] = 0;
	return n;
}

/* The node's own uevent: MAJOR, MINOR, DEVNAME */
int input_dev_node_uevent(input_dev_t *d, int js, char *o, int cap)
{
	int n = put_s(o, cap, 0, "MAJOR=13\nMINOR=");
	int minor = js ? d->slot : 64 + d->slot + 1;
	char t[4]; int k = 0;
	do { t[k++] = (char)('0' + minor % 10); minor /= 10; } while (minor);
	while (k) o[n++] = t[--k];
	n = put_s(o, cap, n, "\nDEVNAME=");
	n = put_s(o, cap, n, js ? d->js_name : d->ev_name);
	n = put_s(o, cap, n, "\n");
	o[n] = 0;
	return n;
}

int input_dev_devpath(input_dev_t *d, int node, char *o, int cap);

/* /proc/bus/input/devices: a paragraph per device, the text programs older than
 * /sys/class/input look an event node up in. cap when it did not all fit. */
int input_dev_proc_devices(char *o, int cap)
{
	int n = 0;
	for (int s = 0; s < IDEV_MAX; s++) {
		input_dev_t *d = input_dev_slot(s);
		if (!d) continue;
		const input_dev_info_t *in = &d->info;
		char path[64];
		int keys = 0;
		for (int w = 0; w < 4; w++) keys |= in->keybits[w] != 0;   /* below BTN_MISC: a keyboard's */
		input_dev_devpath(d, 0, path, sizeof path);
		n = put_s(o, cap, n, "I: Bus=");    n = put_hex(o, cap, n, in->bustype, 0, 4);
		n = put_s(o, cap, n, " Vendor=");   n = put_hex(o, cap, n, in->vendor, 0, 4);
		n = put_s(o, cap, n, " Product=");  n = put_hex(o, cap, n, in->product, 0, 4);
		n = put_s(o, cap, n, " Version=");  n = put_hex(o, cap, n, in->version, 0, 4);
		n = put_s(o, cap, n, "\nN: Name=\""); n = put_s(o, cap, n, in->name);
		n = put_s(o, cap, n, "\"\nP: Phys=");  n = put_s(o, cap, n, in->phys);
		n = put_s(o, cap, n, "\nS: Sysfs=");   n = put_s(o, cap, n, path);
		n = put_s(o, cap, n, "\nU: Uniq=");    n = put_s(o, cap, n, in->uniq);
		n = put_s(o, cap, n, "\nH: Handlers=");
		if (keys) n = put_s(o, cap, n, "kbd ");
		n = put_s(o, cap, n, d->ev_name + 6); n = put_s(o, cap, n, " ");
		if (in->joystick) { n = put_s(o, cap, n, d->js_name + 6); n = put_s(o, cap, n, " "); }
		n = put_s(o, cap, n, "\n");
		n = put_bitmaps(d, o, cap, n, "B: ");
		n = put_s(o, cap, n, "\n");
	}
	return n >= cap - 1 ? cap : n;
}

/* The device's place in /sys/devices, as its events name it */
int input_dev_devpath(input_dev_t *d, int node, char *o, int cap)
{
	int n = put_s(o, cap, 0, "/devices/virtual/input/input");
	char t[12]; int k = 0, v = d->number;
	do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (k) o[n++] = t[--k];
	if (node == 1) { n = put_s(o, cap, n, "/"); n = put_s(o, cap, n, d->ev_name + 6); }
	if (node == 2) { n = put_s(o, cap, n, "/"); n = put_s(o, cap, n, d->js_name + 6); }
	o[n] = 0;
	return n;
}

/* Devices added before the network is up (the PS/2 ones, at interrupt set-up)
 * send nothing: udev finds them with udevadm trigger, as it finds Linux's
 * boot-time devices. input_core_init turns the events on. */
static int g_uevents_on;
void input_dev_uevents_start(void) { g_uevents_on = 1; }

/* Linux's order: the device, then its nodes on add; the nodes first on remove */
static void idev_uevent(input_dev_t *d, const char *action)
{
	if (!g_uevents_on) return;
	char *env = kmalloc(1536);
	if (!env) return;
	char path[64];
	int rm = action[0] == 'r';
	for (int step = 0; step < 3; step++) {
		int node = rm ? (step == 0 ? 2 : step == 1 ? 1 : 0) : (step == 0 ? 0 : step == 1 ? 1 : 2);
		if (node == 2 && !d->info.joystick) continue;
		int n = node ? input_dev_node_uevent(d, node == 2, env, 1536) : input_dev_uevent_text(d, env, 1536);
		input_dev_devpath(d, node, path, sizeof path);
		uevent_emit(action, path, "input", env, (size_t)n);
	}
	kfree(env);
}

#include "input_dev_fops.c"
