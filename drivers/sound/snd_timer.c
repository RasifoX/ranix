/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /dev/snd/timer: clocks a program can read and poll. Each PCM substream has
 * one that ticks once a period, which is how the programs sharing a device
 * through ALSA's dmix and dsnoop are woken: only the first of them owns the
 * PCM file. Two more belong to nobody: the system timer (one tick a
 * millisecond) and the high resolution one (one tick a nanosecond); a kernel
 * thread sleeps until the next of theirs is due.
 *
 * A file picks a clock (SELECT), says every how many ticks it wants an event
 * and whether again and again (PARAMS), and starts it. Events queue in the
 * file; ticks that were not read yet add up in one entry.
 */
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include "snd.h"

#define QUEUE_DEFAULT  128
#define QUEUE_MIN      32
#define QUEUE_MAX      1024
#define EVENT_NS_MIN   1000000ull        /* a program is woken once a millisecond at most */
#define SYSTEM_NS      1000000ull
#define TICKS_MAX      10000000u
#define FILTER_ALL     ((1u << (SND_TEV_MASTER + SND_TEV_RESUME + 1)) - 1)
#define FILTER_TICKS   (1u << SND_TEV_TICK)

typedef struct tuser {                   /* an open /dev/snd/timer */
	struct tuser *next;              /* on the same clock */
	struct snd_timer *t;
	int      stamped;                /* events with a time (TREAD) */
	int      running, lost_clock;
	uint32_t flags, every, filter;
	uint64_t left;                   /* ticks to the next event */
	uint64_t due_ns;                 /* the same, for the clocks of the thread */
	uint64_t last_ns;                /* resolution told last */
	snd_timer_tread_t *q;
	uint32_t qsize, qhead, qused;
	uint32_t lost, overrun;
	uint64_t stamp_ns;
	wait_queue_t wait;
} tuser_t;

typedef struct snd_timer {
	struct snd_timer *next;
	snd_timer_id_t id;
	char      name[40];
	snd_sub_t *sub;                  /* the stream it belongs to, or NULL */
	uint64_t  ns;                    /* length of a tick; a stream's: 0 until it has parameters */
	tuser_t  *users;
} snd_timer_t;

static snd_timer_t *timers;              /* in the order of their ids; the list under snd_lock */
static snd_timer_t  system_timer = { .id = { SND_TC_GLOBAL, 0, -1, SND_TG_SYSTEM, 0 }, .name = "system timer", .ns = SYSTEM_NS };
static snd_timer_t  hr_timer = { .id = { SND_TC_GLOBAL, 0, -1, SND_TG_HRTIMER, 0 }, .name = "HR timer", .ns = 1 };
static wait_queue_t clock_wait = WAIT_QUEUE_INIT;
static int clock_running;

/* ---- the clocks ---- */

static int id_order(const snd_timer_id_t *a, const snd_timer_id_t *b)
{
	if (a->dev_class != b->dev_class) return a->dev_class < b->dev_class ? -1 : 1;
	if (a->card != b->card) return a->card < b->card ? -1 : 1;
	if (a->device != b->device) return a->device < b->device ? -1 : 1;
	return a->subdevice < b->subdevice ? -1 : a->subdevice > b->subdevice;
}

static void timer_insert(snd_timer_t *t)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	snd_timer_t **at = &timers;
	while (*at && id_order(&(*at)->id, &t->id) < 0) at = &(*at)->next;
	t->next = *at;
	*at = t;
	spin_unlock_irq(&snd_lock, fl);
}

struct snd_timer *snd_timer_for_sub(snd_sub_t *s)
{
	snd_timer_t *t = kmalloc(sizeof *t);
	if (!t) return NULL;
	snd_pcm_t *p = s->pcm;
	t->id = (snd_timer_id_t){ SND_TC_PCM, 0, p->card->number, p->device, s->number << 1 | s->dir };
	t->sub = s;
	kout_t o;
	kout_init(&o, t->name, sizeof t->name);
	kout_s(&o, s->dir == SND_CAPTURE ? "PCM capture " : "PCM playback ");
	kout_u(&o, (uint64_t)t->id.card); kout_c(&o, '-');
	kout_u(&o, (uint64_t)t->id.device); kout_c(&o, '-');
	kout_u(&o, (uint64_t)t->id.subdevice);
	timer_insert(t);
	return t;
}

static void user_wake(tuser_t *u)
{
	wake_up(&u->wait);   /* who reads and who polls */
}

void snd_timer_drop(struct snd_timer *t)
{
	if (!t) return;
	uint64_t fl = spin_lock_irq(&snd_lock);
	snd_timer_t **at = &timers;
	while (*at && *at != t) at = &(*at)->next;
	if (*at) *at = t->next;
	for (tuser_t *u = t->users, *n; u; u = n) {
		n = u->next;
		u->t = NULL;
		u->next = NULL;
		u->running = 0;
		u->lost_clock = 1;
		user_wake(u);
	}
	spin_unlock_irq(&snd_lock, fl);
	kfree(t);
}

/* ---- events into a file's queue; snd_lock held ---- */

static void user_put(tuser_t *u, int event, uint64_t now, uint32_t val)
{
	if (event == SND_TEV_TICK && u->qused) {     /* ticks not read yet: one entry */
		snd_timer_tread_t *last = &u->q[(u->qhead + u->qused - 1) % u->qsize];
		if (last->event == SND_TEV_TICK) {
			last->val += val;
			last->tstamp.nsec = (int64_t)now;
			return;
		}
	}
	if (u->qused == u->qsize) { u->overrun++; return; }
	u->q[(u->qhead + u->qused++) % u->qsize] = (snd_timer_tread_t){ .event = event, .tstamp.nsec = (int64_t)now, .val = val };
}

static void user_event(tuser_t *u, int event, uint64_t now, uint64_t ns)
{
	if (!u->stamped || !(u->filter & 1u << event)) return;
	user_put(u, event, now, (uint32_t)ns);
	user_wake(u);
}

/* n ticks of a clock went by: an event for each file whose count is up */
static void user_tick(tuser_t *u, uint32_t n, uint64_t now, uint64_t ns)
{
	uint32_t every = u->every ? u->every : 1;
	if (!u->running) return;
	if (u->left > n) { u->left -= n; return; }
	uint64_t over = n - u->left;
	uint32_t ticks = (uint32_t)(every * (1 + over / every));
	u->left = every - over % every;
	u->stamp_ns = now;
	if (!(u->flags & SND_TP_AUTO)) u->running = 0;
	if (u->stamped && u->last_ns != ns && (u->filter & 1u << SND_TEV_RESOLUTION)) user_put(u, SND_TEV_RESOLUTION, now, (uint32_t)ns);
	u->last_ns = ns;
	if (!u->stamped || (u->filter & FILTER_TICKS)) user_put(u, SND_TEV_TICK, now, ticks);
	user_wake(u);
}

void snd_timer_tick(struct snd_timer *t, uint32_t n, uint64_t ns)
{
	if (!t) return;
	uint64_t now = mono_ns();
	t->ns = ns;
	for (tuser_t *u = t->users; u; u = u->next) user_tick(u, n, now, ns);
}

void snd_timer_event(struct snd_timer *t, int event, uint64_t ns)
{
	if (!t) return;
	uint64_t now = mono_ns();
	t->ns = ns;
	for (tuser_t *u = t->users; u; u = u->next) user_event(u, SND_TEV_MASTER + event, now, ns);
}

/* The thread behind the two free running clocks: every file on them has the
 * instant of its next event; a late wake-up counts all the ticks passed. */
static uint64_t clock_pass(snd_timer_t *t, uint64_t now, uint64_t next)
{
	for (tuser_t *u = t->users; u; u = u->next) {
		if (!u->running) continue;
		if (u->due_ns <= now) {
			uint64_t span = (uint64_t)u->every * t->ns, n = 1 + (now - u->due_ns) / span;
			u->left = 1;
			uint32_t every = u->every;
			u->every = 1;                /* as one tick that stands for n events */
			user_tick(u, 1, now, t->ns);
			u->every = every;
			if (u->qused && n * every > 1) {
				snd_timer_tread_t *last = &u->q[(u->qhead + u->qused - 1) % u->qsize];
				if (last->event == SND_TEV_TICK) last->val += (uint32_t)(n * every - 1);
			}
			u->due_ns += n * span;
		}
		if (u->running && u->due_ns < next) next = u->due_ns;
	}
	return next;
}

static void clock_thread(void)
{
	for (;;) {
		uint64_t fl = spin_lock_irq(&snd_lock);
		uint64_t now = mono_ns(), next = clock_pass(&hr_timer, now, clock_pass(&system_timer, now, ~0ull));
		if (next == ~0ull) sleep_on_locked(&clock_wait, &snd_lock, fl);
		else sleep_on_locked_until_ns(&clock_wait, &snd_lock, fl, next);
	}
}

/* ---- ioctls ---- */

static uint64_t timer_ns(const snd_timer_t *t)
{
	const snd_sub_t *s = t->sub;
	if (!s) return t->ns;
	return s->rate ? (uint64_t)s->period * 1000000000ull / s->rate : 0;
}

static snd_timer_t *timer_find(const snd_timer_id_t *id)
{
	for (snd_timer_t *t = timers; t; t = t->next)
		if (id_order(&t->id, id) == 0) return t;
	return NULL;
}

static void user_unbind(tuser_t *u)
{
	u->running = 0;
	if (!u->t) return;
	tuser_t **at = &u->t->users;
	while (*at && *at != u) at = &(*at)->next;
	if (*at) *at = u->next;
	u->t = NULL;
	u->next = NULL;
}

static int timer_select(tuser_t *u, void *arg)
{
	snd_timer_select_t sel;
	if (copy_from_user(&sel, arg, sizeof sel)) return -EFAULT;
	if (sel.id.dev_class == SND_TC_GLOBAL) sel.id.card = -1;
	uint64_t fl = spin_lock_irq(&snd_lock);
	user_unbind(u);
	snd_timer_t *t = timer_find(&sel.id);
	if (t) {
		u->t = t;
		u->next = t->users;
		t->users = u;
		u->every = 1;
		u->flags = 0;
		u->filter = FILTER_TICKS;
		u->qhead = u->qused = 0;
		u->lost_clock = 0;
	}
	spin_unlock_irq(&snd_lock, fl);
	return t ? 0 : -ENODEV;
}

static int timer_params(tuser_t *u, void *arg)
{
	snd_timer_params_t p;
	if (copy_from_user(&p, arg, sizeof p)) return -EFAULT;
	if (p.queue_size && (p.queue_size < QUEUE_MIN || p.queue_size > QUEUE_MAX)) return -EINVAL;
	if (p.filter & ~FILTER_ALL) return -EINVAL;
	uint32_t size = p.queue_size ? p.queue_size : u->qsize;
	snd_timer_tread_t *q = size == u->qsize ? NULL : kmalloc(size * sizeof *q);
	if (size != u->qsize && !q) return -ENOMEM;
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = u->t ? 0 : -EBADFD;
	if (!r && !u->t->sub && (!p.ticks || p.ticks * u->t->ns < EVENT_NS_MIN)) r = -EINVAL;
	if (!r) {
		u->running = 0;
		u->flags = p.flags;
		u->every = p.ticks ? p.ticks : 1;
		u->filter = p.filter ? p.filter : u->filter;
		if (q) { snd_timer_tread_t *old = u->q; u->q = q; u->qsize = size; q = old; }
		u->qhead = u->qused = 0;
		if (p.flags & SND_TP_EARLY) { user_put(u, u->stamped ? SND_TEV_EARLY : SND_TEV_TICK, 0, 0); user_wake(u); }
	}
	spin_unlock_irq(&snd_lock, fl);
	kfree(q);
	if (r) return r;
	p.queue_size = size;
	return copy_to_user(arg, &p, sizeof p) ? -EFAULT : 0;
}

/* START and CONTINUE, STOP and PAUSE: the second of each keeps the count. START
 * of one that runs begins anew. */
static int timer_run(tuser_t *u, int event)
{
	int on = event == SND_TEV_START || event == SND_TEV_CONTINUE, r = 0, clock = 0;
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (!u->t) r = -EBADFD;
	else if (event != SND_TEV_START && on == u->running) r = -EBUSY;
	else {
		uint64_t now = mono_ns(), ns = timer_ns(u->t);
		if (event == SND_TEV_START || !u->left) { u->left = u->every; u->lost = 0; u->last_ns = 0; }
		u->running = on;
		u->due_ns = now + u->left * u->t->ns;
		u->stamp_ns = now;
		clock = on && !u->t->sub;
		user_event(u, event, now, on ? ns : 0);
	}
	int first = clock && !clock_running;
	if (first) clock_running = 1;
	spin_unlock_irq(&snd_lock, fl);
	if (first) proc_create("snd_clock", clock_thread);
	else if (clock) wake_up(&clock_wait);
	return r;
}

static int timer_info(tuser_t *u, void *arg)
{
	snd_timer_info_t i;
	memset(&i, 0, sizeof i);
	uint64_t fl = spin_lock_irq(&snd_lock);
	snd_timer_t *t = u->t;
	if (t) {
		i.flags = t->sub ? SND_TF_SLAVE : 0;
		i.card = t->id.card;
		strcpy(i.id, t->sub ? "PCM" : t == &hr_timer ? "hrtimer" : "system");
		strcpy(i.name, t->name);
		i.resolution = timer_ns(t);
	}
	spin_unlock_irq(&snd_lock, fl);
	return !t ? -EBADFD : copy_to_user(arg, &i, sizeof i) ? -EFAULT : 0;
}

static void times_of(uint64_t mono, snd_ts_t *ts)
{
	ts->sec = (int64_t)(mono / 1000000000ull);
	ts->nsec = (int64_t)(mono % 1000000000ull);
}

static int timer_status(tuser_t *u, void *arg)
{
	snd_timer_status_t s;
	memset(&s, 0, sizeof s);
	uint64_t fl = spin_lock_irq(&snd_lock);
	int there = u->t != NULL;
	if (there) {
		times_of(u->stamp_ns, &s.tstamp);
		s.resolution = (uint32_t)timer_ns(u->t);
		s.lost = u->lost;
		s.overrun = u->overrun;
		s.queue = u->qused;
	}
	spin_unlock_irq(&snd_lock, fl);
	return !there ? -EBADFD : copy_to_user(arg, &s, sizeof s) ? -EFAULT : 0;
}

static int timer_next(void *arg)
{
	snd_timer_id_t id;
	if (copy_from_user(&id, arg, sizeof id)) return -EFAULT;
	uint64_t fl = spin_lock_irq(&snd_lock);
	snd_timer_t *t = timers;
	while (t && id.dev_class >= 0 && id_order(&t->id, &id) <= 0) t = t->next;
	if (t) id = t->id;
	else id = (snd_timer_id_t){ -1, 0, -1, -1, -1 };
	spin_unlock_irq(&snd_lock, fl);
	return copy_to_user(arg, &id, sizeof id) ? -EFAULT : 0;
}

static int timer_ginfo(void *arg)
{
	snd_timer_ginfo_t g;
	if (copy_from_user(&g, arg, sizeof g)) return -EFAULT;
	snd_timer_id_t id = g.tid;
	memset(&g, 0, sizeof g);
	g.tid = id;
	uint64_t fl = spin_lock_irq(&snd_lock);
	snd_timer_t *t = timer_find(&id);
	if (t) {
		g.card = t->id.card;
		g.flags = t->sub ? SND_TF_SLAVE : 0;
		strcpy(g.id, t->sub ? "PCM" : t == &hr_timer ? "hrtimer" : "system");
		strcpy(g.name, t->name);
		g.resolution = timer_ns(t);
		for (tuser_t *u = t->users; u; u = u->next) g.clients++;
	}
	spin_unlock_irq(&snd_lock, fl);
	return !t ? -ENODEV : copy_to_user(arg, &g, sizeof g) ? -EFAULT : 0;
}

static int timer_gstatus(void *arg)
{
	snd_timer_gstatus_t g;
	if (copy_from_user(&g, arg, sizeof g)) return -EFAULT;
	snd_timer_id_t id = g.tid;
	memset(&g, 0, sizeof g);
	g.tid = id;
	uint64_t fl = spin_lock_irq(&snd_lock);
	snd_timer_t *t = timer_find(&id);
	if (t) { g.resolution = timer_ns(t); g.num = g.resolution; g.den = 1000000000ull; }
	spin_unlock_irq(&snd_lock, fl);
	return !t ? -ENODEV : copy_to_user(arg, &g, sizeof g) ? -EFAULT : 0;
}

static int timer_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t uarg)
{
	tuser_t *u = file->priv;
	void *arg = (void *)(uintptr_t)uarg;
	int32_t v;
	switch (cmd) {
	case SNDTIMER_PVERSION:
		v = SND_TIMER_VERSION;
		return copy_to_user(arg, &v, sizeof v) ? -EFAULT : 0;
	case SNDTIMER_TREAD: case SNDTIMER_TREAD64:
		if (u->t) return -EBUSY;
		if (copy_from_user(&v, arg, sizeof v)) return -EFAULT;
		u->stamped = v != 0;
		return 0;
	case SNDTIMER_NEXT:     return timer_next(arg);
	case SNDTIMER_GINFO:    return timer_ginfo(arg);
	case SNDTIMER_GSTATUS:  return timer_gstatus(arg);
	case SNDTIMER_GPARAMS:  return -ENOSYS;      /* no clock here changes its pace */
	case SNDTIMER_SELECT:   return timer_select(u, arg);
	case SNDTIMER_INFO:     return timer_info(u, arg);
	case SNDTIMER_PARAMS:   return timer_params(u, arg);
	case SNDTIMER_STATUS:   return timer_status(u, arg);
	case SNDTIMER_START:    return timer_run(u, SND_TEV_START);
	case SNDTIMER_STOP:     return timer_run(u, SND_TEV_STOP);
	case SNDTIMER_CONTINUE: return timer_run(u, SND_TEV_CONTINUE);
	case SNDTIMER_PAUSE:    return timer_run(u, SND_TEV_PAUSE);
	}
	return -ENOTTY;
}

/* ---- the file ---- */

static int timer_open(vfs_inode_t *in, vfs_file_t *file, int flags)
{
	(void)in;
	(void)flags;
	tuser_t *u = kmalloc(sizeof *u);
	if (!u) return -ENOMEM;
	u->q = kmalloc(QUEUE_DEFAULT * sizeof *u->q);
	if (!u->q) { kfree(u); return -ENOMEM; }
	u->qsize = QUEUE_DEFAULT;
	wait_queue_init(&u->wait);
	file->priv = u;
	return 0;
}

static int timer_close(vfs_file_t *file)
{
	tuser_t *u = file->priv;
	uint64_t fl = spin_lock_irq(&snd_lock);
	user_unbind(u);
	spin_unlock_irq(&snd_lock, fl);
	kfree(u->q);
	kfree(u);
	return 0;
}

static ssize_t timer_read(vfs_file_t *file, void *buf, size_t len)
{
	tuser_t *u = file->priv;
	size_t unit = u->stamped ? sizeof(snd_timer_tread_t) : sizeof(snd_timer_read_t), done = 0;
	while (len - done >= unit) {
		uint64_t fl = spin_lock_irq(&snd_lock);
		if (!u->qused) {
			if (done || u->lost_clock || (file->flags & O_NONBLOCK) || task_has_actionable_signal()) {
				spin_unlock_irq(&snd_lock, fl);
				if (done) break;
				return u->lost_clock ? -ENODEV : (file->flags & O_NONBLOCK) ? -EAGAIN : -EINTR;
			}
			sleep_on_locked(&u->wait, &snd_lock, fl);
			continue;
		}
		snd_timer_tread_t e = u->q[u->qhead];
		uint64_t ns = u->t ? timer_ns(u->t) : u->last_ns;
		u->qhead = (u->qhead + 1) % u->qsize;
		u->qused--;
		spin_unlock_irq(&snd_lock, fl);
		times_of((uint64_t)e.tstamp.nsec, &e.tstamp);
		snd_timer_read_t plain = { (uint32_t)ns, e.val };
		if (fop_copy_to((uint8_t *)buf + done, u->stamped ? (void *)&e : (void *)&plain, unit)) return done ? (ssize_t)done : -EFAULT;
		done += unit;
	}
	return (ssize_t)done;
}

static int timer_poll(vfs_file_t *file)
{
	tuser_t *u = file->priv;
	return (u->qused ? SND_POLL_IN : 0) | (u->lost_clock ? SND_POLL_ERR : 0);
}

static wait_queue_t *timer_poll_src(vfs_file_t *file) { return &((tuser_t *)file->priv)->wait; }

static vfs_fops_t timer_fops = {
	.open = timer_open, .close = timer_close, .read = timer_read, .poll = timer_poll, .poll_src = timer_poll_src, .ioctl = timer_ioctl,
};

void snd_timer_init(void)
{
	static int done;
	if (done) return;
	done = 1;
	timer_insert(&system_timer);
	timer_insert(&hr_timer);
	snd_node_add(NULL, "timer", SND_NODE_TIMER, SND_MINOR_TIMER, 0, NULL, &timer_fops);
}

void snd_timer_list(kout_t *o)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	for (snd_timer_t *t = timers; t; t = t->next) {
		if (t->sub) {
			kout_c(o, 'P');
			kout_u(o, (uint64_t)t->id.card); kout_c(o, '-');
			kout_u(o, (uint64_t)t->id.device); kout_c(o, '-');
			kout_u(o, (uint64_t)t->id.subdevice);
		} else {
			kout_c(o, 'G');
			kout_u(o, (uint64_t)t->id.device);
		}
		kout_s(o, ": "); kout_s(o, t->name); kout_s(o, " :");
		uint64_t ns = timer_ns(t);
		if (ns) {
			kout_c(o, ' '); kout_u(o, ns / 1000); kout_c(o, '.');
			for (uint32_t d = 100; d; d /= 10) kout_c(o, (char)('0' + ns % 1000 / d % 10));
			kout_s(o, "us");
		}
		if (t->sub) kout_s(o, " SLAVE");
		else { kout_s(o, " ("); kout_u(o, TICKS_MAX); kout_s(o, " ticks)"); }
		kout_c(o, '\n');
	}
	spin_unlock_irq(&snd_lock, fl);
}
