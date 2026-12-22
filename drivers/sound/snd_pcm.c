/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * PCM streams: the ring buffer between a program and the hardware, the two
 * positions in it, and the states a stream goes through. The file operations
 * on top are in snd_pcm_io.c.
 *
 * Positions are frame counts that wrap at boundary, a large multiple of the
 * ring's size, so a full ring and an empty one differ. The hardware's position
 * comes from the driver as an offset into the ring; it is read whenever
 * somebody asks and at every period interrupt, and as the hardware interrupts
 * at least once a lap, also for a program that asked for no wake-ups, no lap is
 * ever missed and no guess from the clock is needed.
 *
 * The state and the hardware's position are kept here and only copied into the
 * page a program can map. What the program writes in the other page is checked
 * at every use.
 *
 * Streams may be linked: then start, stop, pause and an xrun of one are those
 * of all.
 */
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/mm/buddy.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/mmu.h>
#include <kernel/mm/pmm.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <asm/mmu.h>
#include "snd.h"

#define NSEC         1000000000ull
#define POSITION_MAX 0x7fffffffffffffffull   /* a program computes with signed longs */

static const char *const state_names[] = {
	"OPEN", "SETUP", "PREPARED", "RUNNING", "XRUN", "DRAINING", "PAUSED", "SUSPENDED", "DISCONNECTED",
};
const char *snd_state_name(int state) { return state >= 0 && state <= SND_ST_DISCONNECTED ? state_names[state] : "?"; }

/* ---- positions ---- */

/* The program's position. It may be in a page the program writes: anything can be there. */
uint64_t snd_sub_appl(const snd_sub_t *s)
{
	uint64_t a = *(volatile uint64_t *)&s->control->appl_ptr;
	return a < s->boundary ? a : s->boundary ? a % s->boundary : 0;
}

void snd_sub_set_appl(snd_sub_t *s, uint64_t to)
{
	*(volatile uint64_t *)&s->control->appl_ptr = to >= s->boundary ? to - s->boundary : to;
	if (s->pcm->ops->moved && snd_sub_running(s)) s->pcm->ops->moved(s);
}

static uint64_t distance(const snd_sub_t *s, uint64_t from, uint64_t to)
{
	return to >= from ? to - from : to + s->boundary - from;
}

/* Frames a program can write (playback) or read (capture) now. More than the
 * ring holds when the hardware went on past the program. */
uint64_t snd_sub_avail(const snd_sub_t *s)
{
	uint64_t n = distance(s, snd_sub_appl(s), s->hw_ptr);
	if (s->dir == SND_CAPTURE) return n;
	n += s->buffer;
	return n >= s->boundary ? n - s->boundary : n;
}

int64_t snd_sub_filled(const snd_sub_t *s) { return (int64_t)s->buffer - (int64_t)snd_sub_avail(s); }

uint64_t snd_sub_frames_ns(const snd_sub_t *s, uint64_t frames)
{
	return s->rate ? frames / s->rate * NSEC + frames % s->rate * NSEC / s->rate : 0;
}

void snd_stamp(uint64_t mono, int type, snd_ts_t *ts)
{
	int64_t ms, mns, rs, rns;
	ranix_times_at(mono, &ms, &mns, &rs, &rns);
	ts->sec = type == SND_TSTAMP_REALTIME ? rs : ms;
	ts->nsec = type == SND_TSTAMP_REALTIME ? rns : mns;
}

/* The page programs map: state, position and when that was */
void snd_sub_publish(snd_sub_t *s)
{
	snd_mmap_status_t *p = s->status;
	p->suspended_state = s->suspended_state;
	if (s->sw.tstamp_mode && s->seen_ns) {
		snd_stamp(s->seen_ns, s->tstamp_type, &p->tstamp);
		uint64_t ns = snd_sub_frames_ns(s, s->laps * s->boundary + s->hw_ptr);
		p->audio_tstamp = (snd_ts_t){ (int64_t)(ns / NSEC), (int64_t)(ns % NSEC) };
	}
	__atomic_store_n(&p->hw_ptr, s->hw_ptr, __ATOMIC_RELEASE);
	__atomic_store_n(&p->state, s->state, __ATOMIC_RELEASE);
}

/* Whoever reads, writes or polls the stream. Under snd_lock (s->also) */
void snd_sub_wake(snd_sub_t *s)
{
	wake_up(&s->wait);
	if (s->also) wake_up(s->also);
}

/* ---- silence past the program's data ---- */

static void ring_silence(snd_sub_t *s, uint64_t at, uint64_t frames)
{
	uint32_t from = (uint32_t)(at % s->buffer);
	while (frames) {
		uint32_t n = s->buffer - from;
		if (n > frames) n = (uint32_t)frames;
		snd_format_silence(s->format, s->area + (size_t)from * s->frame_bytes, (size_t)n * s->frame_bytes);
		frames -= n;
		from = 0;
	}
}

/* What the hardware would play once the program's data ends. all: silence up to
 * the hardware's own position; otherwise as the program asked in sw_params. */
void snd_sub_quiet(snd_sub_t *s, int all)
{
	uint64_t appl = snd_sub_appl(s), moved = distance(s, s->quiet_from, appl);
	int64_t filled = snd_sub_filled(s);
	if (s->dir == SND_CAPTURE || (!all && !s->sw.silence_size)) return;
	all |= s->sw.silence_size >= s->boundary;
	s->quiet_len = moved < s->quiet_len ? s->quiet_len - moved : 0;
	s->quiet_from = appl;
	if (filled < 0) {                        /* it is past the data already: silence from where it is */
		uint64_t past = (uint64_t)-filled;
		s->quiet_len = s->quiet_len > past ? s->quiet_len - past : 0;
		s->quiet_from = s->hw_ptr;
		filled = 0;
	}
	uint64_t have = (uint64_t)filled + s->quiet_len, room = s->buffer > have ? s->buffer - have : 0, n = room;
	if (!all) {
		if (have >= s->sw.silence_threshold) return;
		n = s->sw.silence_size < room ? s->sw.silence_size : room;
	}
	if (n) ring_silence(s, s->quiet_from + s->quiet_len, n);
	s->quiet_len += n;
}

/* ---- the hardware's position ---- */

static void advance(snd_sub_t *s, uint32_t frames)
{
	s->hw_ptr += frames;
	if (s->hw_ptr < s->hw_base + s->buffer) return;
	s->hw_base += s->buffer;
	if (s->hw_base >= s->boundary) {
		s->hw_base = 0;
		s->hw_ptr -= s->boundary;
		s->laps++;
	}
}

/* What a driver that copies has moved since it was last asked; whether it did */
static int count_read(snd_sub_t *s)
{
	uint64_t step = s->moved - s->moved_seen;
	int any = step != 0;
	s->moved_seen = s->moved;
	s->seen_ns = mono_ns();
	for (; step > s->buffer; step -= s->buffer) advance(s, s->buffer);
	advance(s, (uint32_t)step);
	return any;
}

/* The driver's offset into hw_ptr. At the end of a period (irq) some
 * controllers still show a place just before it, and right after that one a
 * little behind the end just taken for done: within near frames both are the
 * end of the period. 1 when the hardware is further than at the last look. */
static int position_read(snd_sub_t *s, int irq)
{
	if (!s->pcm->ops->pointer) return count_read(s);
	uint32_t pos = s->pcm->ops->pointer(s), at = (uint32_t)(s->hw_ptr - s->hw_base);
	uint64_t now = mono_ns(), since = now - s->seen_ns;
	uint32_t near = s->period / 4 < s->rate / 1000 ? s->period / 4 : s->rate / 1000, in = pos % s->period;
	if (pos == SND_POS_XRUN) return -EPIPE;
	if (pos >= s->buffer) pos = 0;
	if (irq && in && s->period - in <= near) pos += s->period - in;
	if (pos >= s->buffer) pos = 0;
	uint32_t step = pos >= at ? pos - at : pos + s->buffer - at;
	if (step >= s->buffer - near && since < snd_sub_frames_ns(s, s->buffer / 2)) step = 0;
	s->seen_ns = now;
	advance(s, step);
	return step != 0;
}

static void sub_xrun(snd_sub_t *s)
{
	s->xruns++;
	snd_sub_stop(s, SND_ST_XRUN);
}

/* What the new position means: all played, run dry, or enough for who waits. A
 * ring found empty is no end yet while the hardware has not taken the next frame
 * from it: a program that just emptied it (RESET, a rewind) can still fill it. */
static int position_settle(snd_sub_t *s, int moved)
{
	uint64_t avail = snd_sub_avail(s), min = *(volatile uint64_t *)&s->control->avail_min;
	if (avail > s->avail_max) s->avail_max = avail;
	if (moved && s->state == SND_ST_DRAINING) {
		if (avail >= s->buffer) snd_sub_stop(s, SND_ST_SETUP);
	} else if (moved && avail >= s->sw.stop_threshold && (s->pcm->ops->pointer || s->delay <= 0)) {
		sub_xrun(s);                     /* with frames still on their way to the ear it is not dry yet */
		return -EPIPE;
	}
	/* who reads or writes may want more than who polls: it looks and sleeps again */
	if (avail >= min || (s->want && avail >= s->want)) snd_sub_wake(s);
	return 0;
}

static int position_update(snd_sub_t *s, int irq)
{
	int moved = position_read(s, irq);
	if (moved < 0) { sub_xrun(s); return moved; }
	snd_sub_quiet(s, s->state == SND_ST_DRAINING);
	int r = position_settle(s, moved);
	snd_sub_publish(s);
	return r;
}

int snd_sub_sync(snd_sub_t *s)
{
	switch (s->state) {
	case SND_ST_DRAINING:
		if (s->dir == SND_CAPTURE) return -EBADFD;
		/* fall through */
	case SND_ST_RUNNING:      return position_update(s, 0);
	case SND_ST_PREPARED: case SND_ST_PAUSED: return 0;
	case SND_ST_SUSPENDED:    return -ESTRPIPE;
	case SND_ST_XRUN:         return -EPIPE;
	case SND_ST_DISCONNECTED: return -ENODEV;
	}
	return -EBADFD;
}

void snd_pcm_period(snd_sub_t *s)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (snd_sub_running(s) && position_update(s, 1) == 0 && !s->no_wakeup && s->period) {
		uint64_t n = distance(s, s->tick_ptr, s->hw_ptr) / s->period;
		s->tick_ptr += n * s->period;
		if (s->tick_ptr >= s->boundary) s->tick_ptr -= s->boundary;
		if (n) snd_timer_tick(s->timer, (uint32_t)n, snd_sub_frames_ns(s, s->period));
	}
	spin_unlock_irq(&snd_lock, fl);
}

void snd_pcm_lost(snd_sub_t *s)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (snd_sub_running(s)) sub_xrun(s);
	spin_unlock_irq(&snd_lock, fl);
}

/* ---- for drivers that copy ---- */

/* A stream whose stop threshold is out of reach runs on whatever happens (dmix,
 * the sound servers): what is in the ring is played, new or not. */
uint64_t snd_sub_ready(const snd_sub_t *s)
{
	int64_t n = snd_sub_filled(s) - (int64_t)(s->moved - s->moved_seen);
	if (s->state != SND_ST_DRAINING && s->sw.stop_threshold > s->buffer)
		n = (int64_t)(s->buffer - s->buffer / 4) - s->delay;       /* a program that writes just ahead must find it unread */
	return n > 0 ? (uint64_t)n : 0;
}

/* The next piece of the ring in one, at most frames long, counted as moved */
static uint8_t *ring_next(snd_sub_t *s, uint32_t frames, uint32_t *n)
{
	uint32_t at = (uint32_t)(s->moved % s->buffer);
	*n = s->buffer - at < frames ? s->buffer - at : frames;
	s->moved += *n;
	return s->area + (size_t)at * s->frame_bytes;
}

void snd_sub_take(snd_sub_t *s, uint8_t *to, uint32_t frames)
{
	for (uint32_t n; frames; frames -= n, to += (size_t)n * s->frame_bytes) {
		const uint8_t *from = ring_next(s, frames, &n);
		memcpy(to, from, (size_t)n * s->frame_bytes);
	}
}

void snd_sub_give(snd_sub_t *s, const uint8_t *from, uint32_t frames)
{
	for (uint32_t n; frames; frames -= n, from += (size_t)n * s->frame_bytes) {
		uint8_t *to = ring_next(s, frames, &n);
		memcpy(to, from, (size_t)n * s->frame_bytes);
	}
}

/* ---- start, stop, pause: for all linked streams together ---- */

/* cmd to every stream of the group, at one instant where the driver can */
static int group_trigger(snd_sub_t *s, int cmd, int running_only)
{
	snd_sub_t *list[SND_PCM_SUBS * 2];
	int n = 0, same = 1, r = 0;
	snd_sub_t *t = s;
	do {
		if (!running_only || snd_sub_running(t)) {
			if (n == (int)(sizeof list / sizeof list[0])) return -EINVAL;
			list[n++] = t;
		}
		same &= t->pcm->card == s->pcm->card;
		t = t->link;
	} while (t != s);
	if (n > 1 && same && s->pcm->ops->trigger_group) return s->pcm->ops->trigger_group(list, n, cmd);
	for (int i = 0; i < n && !r; i++) {
		r = list[i]->pcm->ops->trigger(list[i], cmd);
		if (r && cmd == SND_TRIG_START)          /* none runs if one cannot */
			while (i-- > 0) list[i]->pcm->ops->trigger(list[i], SND_TRIG_STOP);
	}
	return r;
}

static void set_state(snd_sub_t *s, int state, uint64_t now)
{
	s->state = state;
	s->trigger_ns = now;
	snd_sub_publish(s);
	snd_sub_wake(s);
}

static int has_data(const snd_sub_t *s)
{
	return s->dir == SND_CAPTURE || s->sw.stop_threshold >= s->boundary || snd_sub_filled(s) > 0;
}

int snd_sub_start(snd_sub_t *s)
{
	snd_sub_t *t = s;
	do {
		if (t->state != SND_ST_PREPARED) return -EBADFD;
		if (!has_data(t)) return -EPIPE;
		snd_sub_quiet(t, 0);
		t = t->link;
	} while (t != s);
	int r = group_trigger(s, SND_TRIG_START, 0);
	if (r) return r;
	uint64_t now = mono_ns();
	do {
		t->seen_ns = now;
		t->tick_ptr = t->hw_ptr;
		set_state(t, SND_ST_RUNNING, now);
		snd_timer_event(t->timer, SND_TEV_START, snd_sub_frames_ns(t, t->period));
		t = t->link;
	} while (t != s);
	return 0;
}

void snd_sub_stop(snd_sub_t *s, int state)
{
	uint64_t now = mono_ns();
	group_trigger(s, SND_TRIG_STOP, 1);
	snd_sub_t *t = s;
	do {
		int was = t->state;
		if (was != SND_ST_OPEN && was != SND_ST_DISCONNECTED && was != state) {
			set_state(t, state, now);
			if (was == SND_ST_RUNNING || was == SND_ST_DRAINING || was == SND_ST_PAUSED)
				snd_timer_event(t->timer, SND_TEV_STOP, 0);
		}
		t = t->link;
	} while (t != s);
}

int snd_sub_pause(snd_sub_t *s, int on)
{
	int from = on ? SND_ST_RUNNING : SND_ST_PAUSED;
	snd_sub_t *t = s;
	do {
		if (t->state == SND_ST_OPEN || !(t->hw.info & SND_INFO_PAUSE)) return -ENOSYS;
		if (t->state != from) return -EBADFD;
		t = t->link;
	} while (t != s);
	if (on && snd_sub_sync(s) < 0) return s->state == SND_ST_XRUN ? -EPIPE : -EBADFD;
	int r = group_trigger(s, on ? SND_TRIG_PAUSE : SND_TRIG_RELEASE, 0);
	if (r) return r;
	uint64_t now = mono_ns();
	do {
		t->seen_ns = now;
		set_state(t, on ? SND_ST_PAUSED : SND_ST_RUNNING, now);
		snd_timer_event(t->timer, on ? SND_TEV_PAUSE : SND_TEV_CONTINUE, on ? 0 : snd_sub_frames_ns(t, t->period));
		t = t->link;
	} while (t != s);
	return 0;
}

/* ---- the ring's memory ---- */

/* A page of the ring somebody still has mapped */
static int ring_mapped(const snd_sub_t *s)
{
	for (uint32_t off = 0; s->area && off < s->area_bytes; off += PAGE_SIZE)
		if (__atomic_load_n(&paddr_to_page(s->area_phys + off)->refcount, __ATOMIC_RELAXED) > 1) return 1;
	return 0;
}

static void ring_free(snd_sub_t *s)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	uint64_t phys = s->area_phys;
	int had = s->area != NULL;
	s->area = NULL;
	s->area_phys = 0;
	s->area_bytes = 0;
	spin_unlock_irq(&snd_lock, fl);
	if (had) pmm_free_block(phys, s->area_order);
}

static int ring_alloc(snd_sub_t *s, uint32_t bytes)
{
	int order = 0;
	while (((uint32_t)PAGE_SIZE << order) < bytes) order++;
	if (s->area && s->area_order != order) ring_free(s);
	if (!s->area) {
		void *p = buddy_alloc(order);
		if (!p) return -ENOMEM;
		s->area_order = order;
		s->area_phys = (uint64_t)p;
		s->area_bytes = (uint32_t)PAGE_SIZE << order;
		s->area = (uint8_t *)PHYS_TO_VIRT(p);
	}
	memset(s->area, 0, s->area_bytes);
	return 0;
}

/* ---- parameters ---- */

static void positions_clear(snd_sub_t *s)
{
	s->hw_ptr = s->hw_base = s->tick_ptr = s->laps = 0;
	s->moved = s->moved_seen = 0;
	s->quiet_from = s->quiet_len = 0;
	s->avail_max = 0;
	s->delay = 0;
	s->seen_ns = s->trigger_ns = 0;
	*(volatile uint64_t *)&s->control->appl_ptr = 0;
}

static void params_take(snd_sub_t *s, const snd_hw_params_t *p)
{
	static const int bytes_of_mask = 32;
	s->access = s->format = 0;
	for (int i = 0; i < bytes_of_mask; i++)
		if (p->masks[SND_P_ACCESS].bits[0] >> i & 1) s->access = i;
	for (int i = 0; i < 2 * bytes_of_mask; i++)
		if (p->masks[SND_P_FORMAT].bits[i / 32] >> (i % 32) & 1) s->format = i;
	s->rate = snd_params_value(p, SND_P_RATE);
	s->channels = snd_params_value(p, SND_P_CHANNELS);
	s->sample_bits = snd_params_value(p, SND_P_SAMPLE_BITS);
	s->frame_bytes = snd_params_value(p, SND_P_FRAME_BITS) / 8;
	s->period = snd_params_value(p, SND_P_PERIOD_SIZE);
	s->periods = snd_params_value(p, SND_P_PERIODS);
	s->buffer = snd_params_value(p, SND_P_BUFFER_SIZE);
	s->period_us = snd_params_value(p, SND_P_PERIOD_TIME);
	s->msbits = p->msbits;
	s->no_wakeup = (p->flags & SND_HWP_NO_WAKEUP) && (s->hw.info & SND_INFO_NO_WAKEUP);
	s->boundary = s->buffer;
	while (s->boundary * 2 <= POSITION_MAX - s->buffer) s->boundary *= 2;
	memset(&s->sw, 0, sizeof s->sw);
	s->sw.period_step = 1;
	s->sw.avail_min = s->period;
	s->sw.start_threshold = 1;
	s->sw.stop_threshold = s->buffer;
	s->sw.boundary = s->boundary;
	*(volatile uint64_t *)&s->control->avail_min = s->period;
}

/* cfg held: a state in which the parameters may change, and nobody in the ring */
static int may_configure(snd_sub_t *s, int free_only)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	int ok = s->state == SND_ST_SETUP || s->state == SND_ST_PREPARED || (!free_only && s->state == SND_ST_OPEN);
	int r = s->state == SND_ST_DISCONNECTED ? -ENODEV : !ok ? -EBADFD : s->area_users ? -EBUSY : 0;
	spin_unlock_irq(&snd_lock, fl);
	return r ? r : ring_mapped(s) ? -EBADFD : 0;
}

/* The machine sleeps, or is about to: nothing is set up until it is back */
static int asleep;                       /* snd_lock */
static wait_queue_t awake = WAIT_QUEUE_INIT;

static void wait_awake(void)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	while (asleep) {
		sleep_on_locked(&awake, &snd_lock, fl);
		fl = spin_lock_irq(&snd_lock);
	}
	spin_unlock_irq(&snd_lock, fl);
}

static void enter_state(snd_sub_t *s, int state)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (s->state != SND_ST_DISCONNECTED) s->state = state;
	snd_sub_publish(s);
	spin_unlock_irq(&snd_lock, fl);
}

int snd_sub_hw_params(snd_sub_t *s, snd_hw_params_t *p)
{
	const snd_pcm_ops_t *ops = s->pcm->ops;
	wait_awake();
	mutex_lock(&s->cfg);
	int r = may_configure(s, 0), set = s->state != SND_ST_OPEN;
	if (!r) r = snd_params_choose(s, p);
	if (!r && set && ops->hw_free) ops->hw_free(s);
	if (!r) {
		enter_state(s, SND_ST_OPEN);
		r = ring_alloc(s, snd_params_value(p, SND_P_BUFFER_BYTES));
		if (!r) {
			params_take(s, p);
			positions_clear(s);
			r = ops->hw_params(s);
		}
		if (!r) enter_state(s, SND_ST_SETUP);
		else { ring_free(s); s->rate = s->buffer = s->period = 0; }
	}
	mutex_unlock(&s->cfg);
	return r;
}

int snd_sub_hw_free(snd_sub_t *s)
{
	wait_awake();
	mutex_lock(&s->cfg);
	int r = may_configure(s, 1);
	if (!r) {
		enter_state(s, SND_ST_OPEN);
		if (s->pcm->ops->hw_free) s->pcm->ops->hw_free(s);
		ring_free(s);
		s->rate = s->buffer = s->period = 0;
	}
	mutex_unlock(&s->cfg);
	return r;
}

static int may_prepare(const snd_sub_t *s)
{
	return s->state == SND_ST_DISCONNECTED ? -ENODEV : s->state == SND_ST_OPEN ? -EBADFD : snd_sub_running(s) ? -EBUSY : 0;
}

static int prepare_one(snd_sub_t *s)
{
	mutex_lock(&s->cfg);
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = may_prepare(s);
	if (!r && s->state == SND_ST_PAUSED) snd_sub_stop(s, SND_ST_SETUP);
	spin_unlock_irq(&snd_lock, fl);
	if (!r) r = s->pcm->ops->prepare(s);
	if (!r) {
		fl = spin_lock_irq(&snd_lock);
		positions_clear(s);
		if (s->state != SND_ST_DISCONNECTED) s->state = SND_ST_PREPARED;
		snd_sub_quiet(s, 0);
		snd_sub_publish(s);
		spin_unlock_irq(&snd_lock, fl);
	}
	mutex_unlock(&s->cfg);
	return r;
}

/* Linked streams start together, so one call makes all of them ready. Another's
 * file may be closed while we sleep: its card is held, and it no longer counts. */
int snd_sub_prepare(snd_sub_t *s)
{
	snd_sub_t *list[SND_PCM_SUBS * 2], *t = s;
	int n = 0, r = 0;
	wait_awake();
	uint64_t fl = spin_lock_irq(&snd_lock);
	do {
		if (!r) r = may_prepare(t);
		device_get(&t->pcm->card->dev);
		list[n++] = t;                   /* pcm_link keeps a group this small */
		t = t->link;
	} while (t != s && n < (int)(sizeof list / sizeof list[0]));
	spin_unlock_irq(&snd_lock, fl);
	for (int i = 0; i < n; i++) {
		int one = r ? r : prepare_one(list[i]);
		if (one != -EBADFD || i == 0) r = one;
		snd_card_put(list[i]->pcm->card);
	}
	return r;
}

/* ---- open and close ---- */

static int shared_pages(snd_sub_t *s)
{
	void *a = buddy_alloc(0), *b = buddy_alloc(0);
	if (!a || !b) {
		if (a) buddy_free((uint64_t)a, 0);
		if (b) buddy_free((uint64_t)b, 0);
		return -ENOMEM;
	}
	s->status_phys = (uint64_t)a;
	s->control_phys = (uint64_t)b;
	s->status = (snd_mmap_status_t *)PHYS_TO_VIRT(a);
	s->control = (snd_mmap_control_t *)PHYS_TO_VIRT(b);
	memset(s->status, 0, PAGE_SIZE);
	memset(s->control, 0, PAGE_SIZE);
	return 0;
}

static void shared_pages_free(snd_sub_t *s)
{
	pmm_free((void *)s->status_phys);
	pmm_free((void *)s->control_phys);
	s->status = NULL;
	s->control = NULL;
}

static int sub_begin(snd_sub_t *s)
{
	int r = shared_pages(s);
	if (r) return r;
	s->state = SND_ST_OPEN;
	s->rate = s->buffer = s->period = 0;
	s->boundary = 0;
	s->tstamp_type = SND_TSTAMP_REALTIME;
	s->xruns = 0;
	s->want = 0;
	s->link = s;
	memset(&s->hw, 0, sizeof s->hw);
	memset(&s->sw, 0, sizeof s->sw);
	positions_clear(s);
	r = s->pcm->ops->open(s);
	if (r) shared_pages_free(s);
	return r;
}

/* snd_reg_lock held. A free substream, or with O_APPEND the one that is open:
 * dmix's programs share it. */
static int sub_take(snd_pcm_t *p, int dir, int flags, snd_sub_t **out)
{
	if (flags & O_APPEND) {
		if (p->nsubs[dir] != 1) return -EINVAL;
		if (!p->subs[dir][0].users || p->subs[dir][0].closing) return -EBADFD;
		*out = &p->subs[dir][0];
		(*out)->users++;
		return 0;
	}
	for (int i = 0; i < p->nsubs[dir]; i++) {
		snd_sub_t *s = &p->subs[dir][i];
		if (s->users) continue;
		int r = sub_begin(s);
		if (r) return r;
		s->users = 1;
		s->pid = task_current() ? task_current()->tgid : 0;
		*out = s;
		return 0;
	}
	return -EAGAIN;
}

/* Waits for a substream to be free, unless told not to */
int snd_sub_open(snd_pcm_t *p, int dir, int flags, snd_sub_t **out)
{
	for (;;) {
		mutex_lock(&snd_reg_lock);
		int r = p->card->gone ? -ENODEV : sub_take(p, dir, flags, out);
		if (r == 0) snd_card_get(p->card);
		mutex_unlock(&snd_reg_lock);
		if (r != -EAGAIN) return r;
		if (flags & O_NONBLOCK) return -EBUSY;
		if (task_has_actionable_signal()) return -EINTR;
		task_sleep_until(kernel_ticks + TIMER_HZ / 20);
	}
}

static void unlink_sub(snd_sub_t *s)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	snd_sub_t *t = s;
	while (t->link != s) t = t->link;
	t->link = s->link;
	s->link = s;
	spin_unlock_irq(&snd_lock, fl);
}

/* The last user's end takes as long as the driver needs (a USB device is asked to
 * stop), with nothing locked that others need: until it is over the substream
 * counts as taken. */
static void sub_end(snd_sub_t *s)
{
	unlink_sub(s);
	uint64_t fl = spin_lock_irq(&snd_lock);
	int set = s->state != SND_ST_OPEN;
	if (snd_sub_running(s) || s->state == SND_ST_PAUSED) snd_sub_stop(s, SND_ST_SETUP);
	if (s->state != SND_ST_DISCONNECTED) s->state = SND_ST_OPEN;
	spin_unlock_irq(&snd_lock, fl);
	if (set && s->pcm->ops->hw_free) s->pcm->ops->hw_free(s);
	ring_free(s);
	if (s->pcm->ops->close) s->pcm->ops->close(s);
	shared_pages_free(s);
	s->rate = s->buffer = s->period = 0;
}

void snd_sub_close(snd_sub_t *s)
{
	snd_card_t *c = s->pcm->card;
	mutex_lock(&snd_reg_lock);
	int last = s->users == 1;
	if (last) s->closing = 1;
	else s->users--;
	mutex_unlock(&snd_reg_lock);
	if (last) {
		sub_end(s);
		mutex_lock(&snd_reg_lock);
		s->users = s->closing = 0;
		mutex_unlock(&snd_reg_lock);
	}
	snd_card_put(c);
}

/* ---- devices ---- */

snd_pcm_t *snd_pcm_new(snd_card_t *c, int device, const char *id, int nplay, int ncap,
                       const snd_pcm_ops_t *ops, void *priv)
{
	snd_pcm_t *p = kmalloc(sizeof *p);
	if (!p || nplay > SND_PCM_SUBS || ncap > SND_PCM_SUBS) { kfree(p); return NULL; }
	p->card = c;
	p->device = device;
	strncpy(p->id, id, sizeof p->id - 1);
	strncpy(p->name, id, sizeof p->name - 1);
	p->ops = ops;
	p->priv = priv;
	p->nsubs[SND_PLAYBACK] = nplay;
	p->nsubs[SND_CAPTURE] = ncap;
	for (int d = 0; d < 2; d++) {
		if (!p->nsubs[d]) continue;
		p->subs[d] = kmalloc((size_t)p->nsubs[d] * sizeof(snd_sub_t));
		if (!p->subs[d]) { p->nsubs[d] = 0; snd_pcm_free(p); return NULL; }
		for (int i = 0; i < p->nsubs[d]; i++) {
			snd_sub_t *s = &p->subs[d][i];
			s->pcm = p;
			s->dir = d;
			s->number = i;
			s->link = s;
			wait_queue_init(&s->wait);
			s->timer = snd_timer_for_sub(s);
		}
	}
	snd_pcm_t **at = &c->pcms;
	while (*at && (*at)->device < device) at = &(*at)->next;
	p->next = *at;
	*at = p;
	return p;
}

void snd_pcm_free(snd_pcm_t *p)
{
	for (int d = 0; d < 2; d++) {
		for (int i = 0; i < p->nsubs[d]; i++) snd_timer_drop(p->subs[d][i].timer);
		kfree(p->subs[d]);
	}
	kfree(p);
}

/* The hardware left: streams end where they are, and whoever waits is told */
void snd_pcm_gone(snd_pcm_t *p)
{
	for (int d = 0; d < 2; d++) {
		for (int i = 0; i < p->nsubs[d]; i++) {
			snd_sub_t *s = &p->subs[d][i];
			uint64_t fl = spin_lock_irq(&snd_lock);
			struct snd_timer *t = s->timer;
			s->timer = NULL;
			if (s->users) {
				if (snd_sub_running(s) || s->state == SND_ST_PAUSED) s->pcm->ops->trigger(s, SND_TRIG_STOP);
				set_state(s, SND_ST_DISCONNECTED, mono_ns());
			}
			spin_unlock_irq(&snd_lock, fl);
			snd_timer_drop(t);
		}
	}
}

void snd_pcm_hold(int on)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	asleep = on;
	spin_unlock_irq(&snd_lock, fl);
	if (!on) wake_up(&awake);
}

/* What is ready or runs stops where it is, and its program hears of it at its next
 * call: -ESTRPIPE. Nobody is setting up a stream any more once cfg was free. */
void snd_pcm_suspend(snd_pcm_t *p)
{
	for (int d = 0; d < 2; d++) {
		for (int i = 0; i < p->nsubs[d]; i++) {
			snd_sub_t *s = &p->subs[d][i];
			mutex_lock(&s->cfg);
			uint64_t fl = spin_lock_irq(&snd_lock);
			int was = s->state;
			if (s->users && was != SND_ST_OPEN && was != SND_ST_SETUP && was != SND_ST_SUSPENDED && was != SND_ST_DISCONNECTED) {
				if (snd_sub_running(s)) p->ops->trigger(s, SND_TRIG_STOP);
				s->suspended_state = was;
				set_state(s, SND_ST_SUSPENDED, mono_ns());
				snd_timer_event(s->timer, SND_TEV_SUSPEND, 0);
			}
			spin_unlock_irq(&snd_lock, fl);
			mutex_unlock(&s->cfg);
		}
	}
}

int snd_pcm_fill_info(snd_pcm_t *p, snd_pcm_info_t *i)
{
	int dir = i->stream;
	uint32_t sub = i->subdevice;
	if (dir != SND_PLAYBACK && dir != SND_CAPTURE) return -EINVAL;
	if (!p->nsubs[dir]) return -ENOENT;
	if (sub >= (uint32_t)p->nsubs[dir]) return -ENXIO;
	memset(i, 0, sizeof *i);
	i->card = p->card->number;
	i->device = (uint32_t)p->device;
	i->subdevice = sub;
	i->stream = dir;
	strcpy(i->id, p->id);
	strcpy(i->name, p->name);
	kout_t o;
	kout_init(&o, i->subname, sizeof i->subname);
	kout_s(&o, "subdevice #");
	kout_u(&o, sub);
	i->subdevices_count = (uint32_t)p->nsubs[dir];
	for (int k = 0; k < p->nsubs[dir]; k++) i->subdevices_avail += !p->subs[dir][k].users;
	return 0;
}
