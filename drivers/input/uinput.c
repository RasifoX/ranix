/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /dev/uinput: input devices made by a program, as Linux's drivers/input/misc/
 * uinput.c. The program says what the device has (UI_SET_*BIT, UI_DEV_SETUP,
 * UI_ABS_SETUP, or the older struct uinput_user_dev written whole), creates it,
 * and writes struct input_event records; readers of its /dev/input/eventN and
 * jsN cannot tell it from hardware. What the system sends the device (a lock
 * light) is read back from the same open. Closing it takes the device away.
 *
 * Keys also reach the console and event0, unless a reader grabbed the device,
 * marked as injected: software cannot pass for the person at the machine
 * (/dev/input/source). Root only (0600): whoever may write here can type
 * anywhere.
 *
 * Refused at setup, with EINVAL, for what no evdev node here carries: sounds,
 * force feedback and the multitouch axes.
 */
#include <kernel/input.h>
#include <kernel/input_dev.h>
#include <kernel/fs/devfs.h>
#include <kernel/sync.h>
#include <kernel/proc.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/errno.h>
#include <kernel/board.h>
#include <kernel/time.h>
#include <kernel/hal.h>
#include <kernel/poll.h>

#define UI_VERSION   5
#define UI_RING      16                 /* events to the program, as Linux's UINPUT_BUFFER_SIZE */
#define UI_ABS_CNT   64
#define UI_MT_FIRST  0x2f               /* ABS_MT_SLOT */

struct ui_id { uint16_t bustype, vendor, product, version; };
struct ui_setup { struct ui_id id; char name[80]; uint32_t ff_effects_max; };
struct ui_absinfo { int32_t value, min, max, fuzz, flat, res; };
struct ui_abs_setup { uint16_t code, pad; struct ui_absinfo a; };
struct ui_user_dev {
	char name[80];
	struct ui_id id;
	uint32_t ff_effects_max;
	int32_t absmax[UI_ABS_CNT], absmin[UI_ABS_CNT], absfuzz[UI_ABS_CNT], absflat[UI_ABS_CNT];
};

typedef struct uinput {
	mutex_t           lock;               /* setup, create, destroy, writes */
	input_dev_info_t  info;
	int32_t           absval[UI_ABS_CNT];
	uint32_t          evbits;             /* UI_SET_EVBIT: a type not set here is not the device's */
	int               ready;              /* it has a name: UI_DEV_CREATE may come */
	struct input_dev *dev;                /* created */
	spinlock_t        qlock;              /* the ring, and rep_* */
	wait_queue_t      wq;
	uint32_t          head, tail;
	struct input_event q[UI_RING];
	uint16_t          rep_code;           /* the key held longest since, 0 none */
	uint64_t          rep_at;
	struct uinput    *next;               /* g_rep_list: created with EV_REP */
} uinput_t;

/* the console's way in for a key that is no scan code (drivers/input/ps2/ps2.c);
 * nothing where the machine has no such console */
__attribute__((weak)) void input_console_key(uint16_t code, int down) { (void)code; (void)down; }

/* ---- a key held repeats (EV_REP): one thread for all, asleep with none held ---- */

static uinput_t    *g_rep_list;
static mutex_t      g_rep_lock = MUTEX_INIT;     /* the list; held while a repeat is sent */
static spinlock_t   g_rep_wlock = SPINLOCK_INIT;
static wait_queue_t g_rep_wq = WAIT_QUEUE_INIT;
static int          g_rep_kick, g_rep_started;

static void key_to_all(uinput_t *u, uint16_t code, int value)
{
	input_dev_report(u->dev, INPUT_EV_KEY, code, value);
	if (code < 0x100 && !input_dev_grabbed(u->dev)) input_console_key(code, value);
}

/* Send the repeats due; the tick the next one is due at, 0 for none */
static uint64_t rep_run(void)
{
	uint64_t next = 0;
	mutex_lock(&g_rep_lock);
	for (uinput_t *u = g_rep_list; u; u = u->next) {
		int delay, period;
		input_dev_rep(u->dev, &delay, &period);
		uint64_t f = spin_lock_irq(&u->qlock);
		uint16_t code = u->rep_code;
		int due = code && (int64_t)(kernel_ticks - u->rep_at) >= 0;
		if (due) {
			uint64_t t = (uint64_t)(period > 0 ? period : 33) * TIMER_HZ / 1000;
			u->rep_at = kernel_ticks + (t ? t : 1);
		}
		if (code && (!next || u->rep_at < next)) next = u->rep_at;
		spin_unlock_irq(&u->qlock, f);
		if (!due) continue;
		key_to_all(u, code, 2);
		input_dev_sync(u->dev);
	}
	mutex_unlock(&g_rep_lock);
	return next;
}

static void rep_thread(void)
{
	for (;;) {
		uint64_t next = rep_run();
		uint64_t f = spin_lock_irq(&g_rep_wlock);
		if (g_rep_kick) { g_rep_kick = 0; spin_unlock_irq(&g_rep_wlock, f); continue; }
		if (next) sleep_on_locked_until(&g_rep_wq, &g_rep_wlock, f, next);
		else      sleep_on_locked(&g_rep_wq, &g_rep_wlock, f);
	}
}

static void rep_wake(void)
{
	uint64_t f = spin_lock_irq(&g_rep_wlock);
	g_rep_kick = 1;
	spin_unlock_irq(&g_rep_wlock, f);
	wake_up(&g_rep_wq);
}

/* A key went down or up: as Linux's input core, the last one pressed repeats */
static void rep_key(uinput_t *u, uint16_t code, int value)
{
	int delay, period;
	if (!u->info.rep || value == 2) return;
	input_dev_rep(u->dev, &delay, &period);
	uint64_t f = spin_lock_irq(&u->qlock);
	if (value) {
		u->rep_code = code;
		u->rep_at = kernel_ticks + (uint64_t)(delay > 0 ? delay : 250) * TIMER_HZ / 1000;
	} else {
		u->rep_code = 0;
	}
	spin_unlock_irq(&u->qlock, f);
	if (value) rep_wake();
}

static void rep_add(uinput_t *u)
{
	mutex_lock(&g_rep_lock);
	u->next = g_rep_list;
	g_rep_list = u;
	int start = !g_rep_started;
	g_rep_started = 1;
	mutex_unlock(&g_rep_lock);
	if (start) proc_create("uinput_repeat", rep_thread);
}

static void rep_del(uinput_t *u)
{
	mutex_lock(&g_rep_lock);
	for (uinput_t **p = &g_rep_list; *p; p = &(*p)->next)
		if (*p == u) { *p = u->next; break; }
	mutex_unlock(&g_rep_lock);
}

/* ---- the device ---- */

/* What the system tells the device, for the program to read. The device's lock
 * is held, interrupts are off; a full ring drops its oldest. */
static void ui_event(void *ctx, uint16_t type, uint16_t code, int32_t value)
{
	uinput_t *u = ctx;
	int64_t ms, mn, rs, rn;
	ranix_times_at(mono_ns(), &ms, &mn, &rs, &rn);
	uint64_t f = spin_lock_irq(&u->qlock);
	struct input_event *e = &u->q[u->head];
	e->time.tv_sec = rs;
	e->time.tv_usec = rn / 1000;
	e->type = type;
	e->code = code;
	e->value = value;
	u->head = (u->head + 1) % UI_RING;
	if (u->head == u->tail) u->tail = (u->tail + 1) % UI_RING;
	spin_unlock_irq(&u->qlock, f);
	poll_src_wake(&u->wq, POLLIN_SET);
}

/* Linux's joydev_match: sticks and pads, not what is a touchpad, a tablet or a
 * screen by its keys */
static int is_joystick(const input_dev_info_t *i)
{
	const uint64_t *k = i->keybits;
	const int m = INPUT_BTN_LEFT / 64;
	#define HAS(c) (k[(c) / 64] >> ((c) % 64) & 1)
	if (HAS(INPUT_BTN_TOUCH) || HAS(0x140 /* BTN_DIGI */)) return 0;
	if (i->absbits & (1u << 0x00 | 1u << 0x02 | 1u << 0x08 | 1u << 0x06)) {   /* ABS_X, Z, WHEEL, THROTTLE */
		/* a virtual machine's pointer: X, Y and exactly the three mouse buttons */
		uint64_t rest = k[m] ^ 7ull << (INPUT_BTN_LEFT % 64);
		for (int w = 0; w < INPUT_DEV_KEYS / 64; w++) if (w != m) rest |= k[w];
		return i->absbits != 3 || rest || i->ledbits || i->swbits || i->rep || (i->relbits && !i->mscbits);
	}
	return HAS(0x120) || HAS(0x130) || HAS(0x2c0);   /* BTN_JOYSTICK, BTN_GAMEPAD, BTN_TRIGGER_HAPPY */
	#undef HAS
}

static int ui_create(uinput_t *u)
{
	input_dev_info_t *i = &u->info;
	if (u->dev || !u->ready) return -EINVAL;
	/* codes of a type that was not asked for are not the device's */
	if (!(u->evbits >> INPUT_EV_KEY & 1)) memset(i->keybits, 0, sizeof i->keybits);
	if (!(u->evbits >> INPUT_EV_REL & 1)) i->relbits = 0;
	if (!(u->evbits >> INPUT_EV_ABS & 1)) i->absbits = 0;
	if (!(u->evbits >> INPUT_EV_MSC & 1)) i->mscbits = 0;
	if (!(u->evbits >> INPUT_EV_LED & 1)) i->ledbits = 0;
	if (!(u->evbits >> INPUT_EV_SW & 1))  i->swbits = 0;
	i->rep = u->evbits >> INPUT_EV_REP & 1;
	i->joystick = is_joystick(i);
	i->event = ui_event;
	i->ctx = u;
	u->head = u->tail = 0;
	u->dev = input_dev_add(i);
	if (!u->dev) return -ENOMEM;       /* every node is taken */
	for (uint16_t a = 0; a < UI_ABS_CNT; a++)
		if (i->absbits >> a & 1) input_dev_report(u->dev, INPUT_EV_ABS, a, u->absval[a]);
	input_dev_sync(u->dev);
	if (i->rep) rep_add(u);
	return 0;
}

static void ui_destroy(uinput_t *u)
{
	if (!u->dev) return;
	if (u->info.rep) rep_del(u);
	/* keys still down come up first, as Linux's input_unregister_device */
	int some = 0;
	for (uint16_t k = 0; k < INPUT_DEV_KEYS; k++)
		if (input_dev_key_held(u->dev, k)) { key_to_all(u, k, 0); some = 1; }
	if (some) input_dev_sync(u->dev);
	u->rep_code = 0;
	input_dev_gone(u->dev);            /* no event comes from it after this */
	uint64_t f = spin_lock_irq(&u->qlock);   /* a reader looks under it and then sleeps */
	u->dev = NULL;
	spin_unlock_irq(&u->qlock, f);
	u->ready = 0;
	poll_src_gone(&u->wq);
}

/* ---- setup ---- */

static int ui_axis(uinput_t *u, unsigned code, const struct ui_absinfo *a)
{
	int64_t range = (int64_t)a->max - a->min;
	if ((a->min || a->max) && range < 0) return -EINVAL;
	if (a->flat > range) return -EINVAL;
	u->info.absmin[code]  = a->min;
	u->info.absmax[code]  = a->max;
	u->info.absfuzz[code] = a->fuzz;
	u->info.absflat[code] = a->flat;
	u->info.absres[code]  = a->res;
	u->absval[code] = a->value;
	return 0;
}

static int ui_identity(uinput_t *u, const char name[80], const struct ui_id *id)
{
	if (!name[0]) return -EINVAL;
	memcpy(u->info.name, name, sizeof u->info.name);
	u->info.name[sizeof u->info.name - 1] = 0;
	u->info.bustype = id->bustype;
	u->info.vendor  = id->vendor;
	u->info.product = id->product;
	u->info.version = id->version;
	return 0;
}

/* The older setup: the whole description in one write */
static ssize_t ui_setup_write(uinput_t *u, const void *buf, size_t len)
{
	if (len != sizeof(struct ui_user_dev)) return -EINVAL;
	struct ui_user_dev *d = kmalloc(sizeof *d);
	if (!d) return -ENOMEM;
	ssize_t r = fop_copy_from(d, buf, sizeof *d) ? -EFAULT : 0;
	if (!r && d->ff_effects_max) r = -EINVAL;
	if (!r) r = ui_identity(u, d->name, &d->id);
	for (unsigned a = 0; a < UI_ABS_CNT && !r; a++) {
		struct ui_absinfo ai = { 0, d->absmin[a], d->absmax[a], d->absfuzz[a], d->absflat[a], 0 };
		if (u->info.absbits >> a & 1) r = ui_axis(u, a, &ai);
	}
	kfree(d);
	if (r) return r;
	u->ready = 1;
	return (ssize_t)len;
}

/* UI_SET_*BIT: nr 100 EV, 101 KEY, 102 REL, 103 ABS, 104 MSC, 105 LED, 106 SND,
 * 107 FF, 109 SW, 110 PROP */
static int ui_setbit(uinput_t *u, unsigned nr, uint64_t n)
{
	input_dev_info_t *i = &u->info;
	switch (nr) {
	case 100:
		if (n > 0x1f || n == INPUT_EV_SND || n == INPUT_EV_FF) return -EINVAL;
		u->evbits |= 1u << n;
		return 0;
	case 101: if (n >= INPUT_DEV_KEYS) return -EINVAL; input_dev_setkey(i, (unsigned)n); return 0;
	case 102: if (n > 0x0f) return -EINVAL; i->relbits |= (uint16_t)(1u << n); return 0;
	case 103: if (n >= UI_MT_FIRST) return -EINVAL; i->absbits |= 1ull << n; return 0;
	case 104: if (n > 0x07) return -EINVAL; i->mscbits |= (uint8_t)(1u << n); return 0;
	case 105: if (n > 0x0f) return -EINVAL; i->ledbits |= (uint16_t)(1u << n); return 0;
	case 109: if (n > 0x10) return -EINVAL; i->swbits |= 1u << n; return 0;
	case 110: if (n > 0x1f) return -EINVAL; i->propbits |= 1u << n; return 0;
	}
	return -EINVAL;
}

static int ui_set_phys(uinput_t *u, const char *from)
{
	char s[sizeof u->info.phys];
	for (size_t n = 0; ; n++) {
		if (n == sizeof s - 1) { s[n] = 0; break; }
		if (copy_from_user(&s[n], from + n, 1)) return -EFAULT;
		if (!s[n]) break;
	}
	strcpy(u->info.phys, s);
	return 0;
}

static int ui_sysname(uinput_t *u, void *to, size_t cap)
{
	char s[24] = "input", t[12];
	int k = 0, n = 5, v;
	if (!u->dev) return -ENOENT;
	v = input_dev_number(u->dev);
	do { t[k++] = (char)('0' + v % 10); v /= 10; } while (v);
	while (k) s[n++] = t[--k];
	s[n++] = 0;
	if (!cap) return -EINVAL;
	if ((size_t)n > cap) n = (int)cap;
	return copy_to_user(to, s, (size_t)n) ? -EFAULT : n;
}

static int ui_ioctl_locked(uinput_t *u, uint32_t cmd, uint64_t arg)
{
	void *ua = (void *)(uintptr_t)arg;
	unsigned nr = cmd & 0xff;
	size_t size = cmd >> 16 & 0x3fff;
	if ((cmd >> 8 & 0xff) != 'U') return -EINVAL;
	switch (nr) {
	case 1: return ui_create(u);
	case 2: ui_destroy(u); return 0;
	case 3: {
		struct ui_setup s;
		if (u->dev || size != sizeof s) return -EINVAL;
		if (copy_from_user(&s, ua, sizeof s)) return -EFAULT;
		if (s.ff_effects_max) return -EINVAL;
		int r = ui_identity(u, s.name, &s.id);
		if (!r) u->ready = 1;
		return r;
	}
	case 4: {
		struct ui_abs_setup s;
		if (u->dev || size != sizeof s) return -EINVAL;
		if (copy_from_user(&s, ua, sizeof s)) return -EFAULT;
		if (s.code >= UI_ABS_CNT) return -ERANGE;
		if (s.code >= UI_MT_FIRST) return -EINVAL;
		int r = ui_axis(u, s.code, &s.a);
		if (!r) u->info.absbits |= 1ull << s.code;
		return r;
	}
	case 44: return ui_sysname(u, ua, size);
	case 45: { uint32_t v = UI_VERSION; return copy_to_user(ua, &v, 4) ? -EFAULT : 0; }
	case 108: return u->dev ? -EINVAL : ui_set_phys(u, ua);
	}
	return u->dev ? -EINVAL : ui_setbit(u, nr, arg);
}

/* ---- the file ---- */

static int ui_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	(void)in; (void)flags;
	uinput_t *u = kmalloc(sizeof *u);
	if (!u) return -ENOMEM;
	memset(u, 0, sizeof *u);
	u->lock = (mutex_t)MUTEX_INIT;
	u->qlock = (spinlock_t)SPINLOCK_INIT;
	wait_queue_init(&u->wq);
	f->priv = u;
	return 0;
}

static int ui_close(vfs_file_t *f)
{
	uinput_t *u = f->priv;
	if (!u) return 0;
	ui_destroy(u);
	kfree(u);
	f->priv = NULL;
	return 0;
}

static int ui_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t arg)
{
	uinput_t *u = f->priv;
	mutex_lock(&u->lock);
	int r = ui_ioctl_locked(u, cmd, arg);
	mutex_unlock(&u->lock);
	return r;
}

static ssize_t ui_events_write(uinput_t *u, const void *buf, size_t len)
{
	struct input_event e;
	size_t done = 0;
	if (len < sizeof e) return -EINVAL;
	for (; done + sizeof e <= len; done += sizeof e) {
		if (fop_copy_from(&e, (const uint8_t *)buf + done, sizeof e)) return done ? (ssize_t)done : -EFAULT;
		if (e.type == INPUT_EV_SYN) {
			if (e.code == 0) input_dev_sync(u->dev);
		} else if (e.type == INPUT_EV_KEY) {
			if (e.code >= INPUT_DEV_KEYS || !(u->info.keybits[e.code / 64] >> (e.code % 64) & 1)) continue;
			int v = e.value == 2 ? 2 : !!e.value;
			if (v != 2 && input_dev_key_held(u->dev, e.code) == v) continue;   /* no change */
			key_to_all(u, e.code, v);
			rep_key(u, e.code, v);
		} else {
			input_dev_report(u->dev, e.type, e.code, e.value);
		}
	}
	return (ssize_t)done;
}

static ssize_t ui_write(vfs_file_t *f, const void *buf, size_t len)
{
	uinput_t *u = f->priv;
	if (!len) return 0;
	mutex_lock(&u->lock);
	ssize_t r = u->dev ? ui_events_write(u, buf, len) : ui_setup_write(u, buf, len);
	mutex_unlock(&u->lock);
	return r;
}

static ssize_t ui_read(vfs_file_t *f, void *buf, size_t len)
{
	uinput_t *u = f->priv;
	struct input_event k[UI_RING];
	size_t n = 0, max = len / sizeof k[0];
	if (len && !max) return -EINVAL;
	uint64_t fl = spin_lock_irq(&u->qlock);
	while (u->head == u->tail) {
		int err = !u->dev ? -ENODEV : f->flags & O_NONBLOCK ? -EAGAIN : !max ? 0 : task_has_actionable_signal() ? -EINTR : 1;
		if (err <= 0) { spin_unlock_irq(&u->qlock, fl); return err; }
		sleep_on_locked(&u->wq, &u->qlock, fl);
		fl = spin_lock_irq(&u->qlock);
	}
	for (; u->tail != u->head && n < max && n < UI_RING; u->tail = (u->tail + 1) % UI_RING) k[n++] = u->q[u->tail];
	spin_unlock_irq(&u->qlock, fl);
	return fop_copy_to(buf, k, n * sizeof k[0]) ? -EFAULT : (ssize_t)(n * sizeof k[0]);
}

static int ui_poll(vfs_file_t *f)
{
	uinput_t *u = f->priv;
	return (u->head != u->tail ? POLLIN_SET : 0) | POLLOUT_SET;
}
static struct poll_src *ui_poll_src(vfs_file_t *f) { return &((uinput_t *)f->priv)->wq; }

static vfs_fops_t ui_fops = {
	.open = ui_open, .close = ui_close, .read = ui_read, .write = ui_write, .ioctl = ui_ioctl,
	.poll = ui_poll, .poll_src = ui_poll_src,
};

void uinput_init(void)
{
	devfs_register_device("uinput", S_IFCHR | 0600, (dev_t)(10 << 8 | 223), &ui_fops);
}
