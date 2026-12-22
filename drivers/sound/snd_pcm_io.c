/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /dev/snd/pcmC*D*{p,c}: what a program does with a PCM stream. Samples go
 * through write and read calls (WRITEI, READI, write(2), read(2)) or straight
 * into the mapped ring; the positions through SYNC_PTR or the two mapped pages.
 */
#include <kernel/hal.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/mm/pmm.h>
#include <kernel/proc.h>
#include <kernel/time.h>
#include <asm/mmu.h>
#include "snd.h"

#define NSEC        1000000000ull
#define STALL_NS    (10 * NSEC)          /* a running stream that has not moved this long is broken */
#define ATS_DEFAULT 1u                   /* the time a STATUS_EXT answers with: the ring's */

typedef struct {
	snd_sub_t *s;
	uint32_t   user_version;
} pcm_file_t;

/* ---- samples in and out ---- */

/* What a transfer finds in this state: 0 it may go on, or why not */
static int xfer_state(const snd_sub_t *s)
{
	switch (s->state) {
	case SND_ST_PREPARED: case SND_ST_RUNNING: case SND_ST_PAUSED: return 0;
	case SND_ST_DRAINING:     return s->dir == SND_CAPTURE ? 0 : -EBADFD;
	case SND_ST_XRUN:         return -EPIPE;
	case SND_ST_SUSPENDED:    return -ESTRPIPE;
	case SND_ST_DISCONNECTED: return -ENODEV;
	}
	return -EBADFD;
}

/* How long the hardware may take for a whole ring, and some */
static uint64_t stall_ns(const snd_sub_t *s)
{
	uint64_t lap = 2 * snd_sub_frames_ns(s, s->buffer);
	return lap > STALL_NS ? lap : STALL_NS;
}

/* Sleeps until want frames can go, the state ends the transfer, a signal, or a
 * hardware that stands still. Called and returns with snd_lock held. */
static int wait_room(snd_sub_t *s, uint64_t want, uint64_t *fl)
{
	uint64_t seen = s->hw_ptr, end = mono_ns() + stall_ns(s);
	for (;;) {
		int r = xfer_state(s);
		if (r || snd_sub_avail(s) >= want) return r;
		if (s->state == SND_ST_DRAINING) return 0;
		if (task_has_actionable_signal()) return -EINTR;
		if (s->hw_ptr != seen || !snd_sub_running(s)) { seen = s->hw_ptr; end = mono_ns() + stall_ns(s); }
		else if (mono_ns() >= end) return -EIO;
		s->want = want;
		sleep_on_locked_until_ns(&s->wait, &snd_lock, *fl, end);
		*fl = spin_lock_irq(&snd_lock);
		s->want = 0;
		if (snd_sub_running(s) && (r = snd_sub_sync(s)) < 0) return r;
	}
}

/* n frames between the ring and the program's memory, done frames into it */
static int user_copy(snd_sub_t *s, uint8_t *ring, uint64_t done, uint32_t n, void *user)
{
	uint8_t *u = (uint8_t *)user + done * s->frame_bytes;
	size_t bytes = (size_t)n * s->frame_bytes;
	return s->dir == SND_CAPTURE ? (int)fop_copy_to(u, ring, bytes) : (int)fop_copy_from(ring, u, bytes);
}

/* Frames moved, or an errno when none were */
int64_t snd_sub_transfer(snd_sub_t *s, uint64_t frames, int nonblock, snd_copy_t copy, void *ctx)
{
	uint64_t done = 0, fl = spin_lock_irq(&snd_lock);
	int r = xfer_state(s);
	if (!r && s->dir == SND_CAPTURE && s->state == SND_ST_PREPARED && frames >= s->sw.start_threshold) r = snd_sub_start(s);
	while (!r && done < frames) {
		if (snd_sub_running(s) && (r = snd_sub_sync(s)) < 0) break;
		uint64_t avail = snd_sub_avail(s), left = frames - done;
		if (!avail) {
			if (s->state == SND_ST_DRAINING) { snd_sub_stop(s, SND_ST_SETUP); break; }
			if (nonblock) { r = -EAGAIN; break; }
			uint64_t min = *(volatile uint64_t *)&s->control->avail_min, want = left < min ? left : min;
			r = wait_room(s, want ? (want < s->buffer ? want : s->buffer) : 1, &fl);
			continue;
		}
		uint64_t appl = snd_sub_appl(s);
		uint32_t at = (uint32_t)(appl % s->buffer), n = s->buffer - at;
		if (n > avail) n = (uint32_t)avail;
		if (n > left) n = (uint32_t)left;
		s->area_users++;                 /* the ring stays while we copy with the lock open */
		spin_unlock_irq(&snd_lock, fl);
		int bad = copy(s, s->area + (size_t)at * s->frame_bytes, done, n, ctx);
		fl = spin_lock_irq(&snd_lock);
		s->area_users--;
		if (bad) { r = -EFAULT; break; }
		r = xfer_state(s);
		if (r) break;
		snd_sub_set_appl(s, appl + n);
		done += n;
		avail = snd_sub_avail(s);
		if (avail > s->avail_max) s->avail_max = avail;
		if (s->dir == SND_PLAYBACK && s->state == SND_ST_PREPARED && snd_sub_filled(s) >= (int64_t)s->sw.start_threshold)
			r = snd_sub_start(s);
	}
	if (snd_sub_running(s)) snd_sub_quiet(s, 0);
	spin_unlock_irq(&snd_lock, fl);
	return done ? (int64_t)done : r;
}

int snd_sub_wait(snd_sub_t *s, uint32_t frames)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = snd_sub_running(s) ? snd_sub_sync(s) : 0;
	if (r >= 0) r = wait_room(s, frames, &fl);
	spin_unlock_irq(&snd_lock, fl);
	return r;
}

/* WRITEI and READI: the stream has one direction, whichever of the two names it */
static int pcm_xferi(vfs_file_t *f, snd_sub_t *s, void *arg)
{
	snd_xferi_t x;
	if (s->state == SND_ST_OPEN) return -EBADFD;
	if (copy_from_user(&x, arg, sizeof x)) return -EFAULT;
	if (s->access != SND_ACCESS_RW_I && s->access != SND_ACCESS_MMAP_I) return -EINVAL;
	x.result = x.frames ? snd_sub_transfer(s, x.frames, (f->flags & O_NONBLOCK) != 0, user_copy, (void *)(uintptr_t)x.buf) : 0;
	if (copy_to_user(arg, &x.result, sizeof x.result)) return -EFAULT;
	return x.result < 0 ? (int)x.result : 0;
}

static ssize_t pcm_rw(vfs_file_t *f, void *buf, size_t len, int dir)
{
	snd_sub_t *s = ((pcm_file_t *)f->priv)->s;
	if (s->state == SND_ST_DISCONNECTED) return -ENODEV;
	if (s->dir != dir) return -EINVAL;
	if (s->state == SND_ST_OPEN || !s->frame_bytes) return -EBADFD;
	if (len % s->frame_bytes) return -EINVAL;
	int64_t n = snd_sub_transfer(s, len / s->frame_bytes, (f->flags & O_NONBLOCK) != 0, user_copy, buf);
	return n < 0 ? (ssize_t)n : (ssize_t)(n * s->frame_bytes);
}

static ssize_t pcm_read(vfs_file_t *f, void *buf, size_t len) { return pcm_rw(f, buf, len, SND_CAPTURE); }
static ssize_t pcm_write(vfs_file_t *f, const void *buf, size_t len) { return pcm_rw(f, (void *)(uintptr_t)buf, len, SND_PLAYBACK); }

/* ---- drain and drop ---- */

static int playing_out(snd_sub_t *s)
{
	snd_sub_t *t = s;
	do {
		if (t->state == SND_ST_DRAINING && t->dir == SND_PLAYBACK) return 1;
		t = t->link;
	} while (t != s);
	return 0;
}

/* Sets the end going: playback runs on until all it has is played, a capture
 * stops and keeps what was recorded for reading. */
static int drain_begin(snd_sub_t *s)
{
	if (s->state == SND_ST_PAUSED) snd_sub_pause(s, 0);
	if (s->state == SND_ST_PREPARED && s->dir == SND_PLAYBACK && snd_sub_filled(s) > 0) {
		int r = snd_sub_start(s);
		if (r) return r;
	}
	if ((s->state == SND_ST_XRUN || s->state == SND_ST_PREPARED) && s->dir == SND_PLAYBACK) snd_sub_stop(s, SND_ST_SETUP);
	if (s->state != SND_ST_RUNNING) return 0;
	if (s->dir == SND_CAPTURE) {
		snd_sub_sync(s);
		if (s->state == SND_ST_RUNNING) snd_sub_stop(s, snd_sub_avail(s) ? SND_ST_DRAINING : SND_ST_SETUP);
		return 0;
	}
	snd_sub_t *t = s;
	do {
		if (t->state == SND_ST_RUNNING && t->dir == SND_PLAYBACK) {
			t->state = SND_ST_DRAINING;
			snd_sub_quiet(t, 1);
			snd_sub_publish(t);
		}
		t = t->link;
	} while (t != s);
	return 0;
}

/* A program that must not wait is told to come again, whatever is left to play */
int snd_sub_drain(snd_sub_t *s, int nonblock)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = 0;
	if (s->state == SND_ST_DISCONNECTED) r = -ENODEV;
	else if (s->state == SND_ST_OPEN || s->state == SND_ST_SUSPENDED) r = -EBADFD;
	else r = drain_begin(s);
	if (!r && nonblock) r = -EAGAIN;
	uint64_t seen = s->hw_ptr, end = mono_ns() + stall_ns(s);
	while (!r && playing_out(s)) {
		if (task_has_actionable_signal()) { r = -EINTR; break; }
		if (s->hw_ptr != seen) { seen = s->hw_ptr; end = mono_ns() + stall_ns(s); }
		else if (mono_ns() >= end) { snd_sub_stop(s, SND_ST_SETUP); r = -EIO; break; }
		/* the last of it ends between two period interrupts: look then, too */
		int64_t left = snd_sub_filled(s);
		uint64_t till = mono_ns() + snd_sub_frames_ns(s, left > 0 ? (uint64_t)left : 1) + NSEC / 1000;
		sleep_on_locked_until_ns(&s->wait, &snd_lock, fl, till < end ? till : end);
		fl = spin_lock_irq(&snd_lock);
		if (snd_sub_running(s)) snd_sub_sync(s);
	}
	if (!r && s->state == SND_ST_DISCONNECTED) r = -ENODEV;
	spin_unlock_irq(&snd_lock, fl);
	return r;
}

int snd_sub_drop(snd_sub_t *s)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = s->state == SND_ST_OPEN ? -EBADFD : s->state == SND_ST_DISCONNECTED ? -ENODEV : 0;
	if (!r) snd_sub_stop(s, SND_ST_SETUP);
	spin_unlock_irq(&snd_lock, fl);
	return r;
}

/* ---- status ---- */

static int64_t sub_delay(const snd_sub_t *s)
{
	int64_t n = s->dir == SND_CAPTURE ? (int64_t)snd_sub_avail(s) : snd_sub_filled(s);
	return n + s->delay;
}

static int pcm_status(snd_sub_t *s, void *arg, int ext)
{
	snd_pcm_status_t st;
	uint32_t want = 0;
	if (ext) {
		if (copy_from_user(&st, arg, sizeof st)) return -EFAULT;
		want = st.audio_tstamp_data;
	}
	memset(&st, 0, sizeof st);
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (snd_sub_running(s)) snd_sub_sync(s);
	st.state = s->state;
	st.suspended_state = s->suspended_state;
	if (s->state != SND_ST_OPEN) {
		uint64_t now = snd_sub_running(s) && s->seen_ns ? s->seen_ns : mono_ns();
		if (s->trigger_ns) snd_stamp(s->trigger_ns, s->tstamp_type, &st.trigger_tstamp);
		if (s->sw.tstamp_mode) {
			snd_stamp(now, s->tstamp_type, &st.tstamp);
			uint64_t ns = snd_sub_frames_ns(s, s->laps * s->boundary + s->hw_ptr);
			st.audio_tstamp = (snd_ts_t){ (int64_t)(ns / NSEC), (int64_t)(ns % NSEC) };
			st.driver_tstamp = st.tstamp;
		}
		st.appl_ptr = snd_sub_appl(s);
		st.hw_ptr = s->hw_ptr;
		st.avail = snd_sub_avail(s);
		if (snd_sub_running(s)) st.delay = sub_delay(s);
		st.avail_max = s->avail_max;
		s->avail_max = 0;
	}
	spin_unlock_irq(&snd_lock, fl);
	st.audio_tstamp_data = ext ? (want & 0x1f) | (1u | ATS_DEFAULT << 1) << 16 : 0;
	return copy_to_user(arg, &st, sizeof st) ? -EFAULT : 0;
}

static int pcm_delay(snd_sub_t *s, void *arg)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = snd_sub_sync(s);
	int64_t d = r ? 0 : sub_delay(s);
	spin_unlock_irq(&snd_lock, fl);
	return r ? r : copy_to_user(arg, &d, sizeof d) ? -EFAULT : 0;
}

/* The two positions in one call, for programs without the mapped pages */
static int pcm_sync_ptr(snd_sub_t *s, void *arg)
{
	snd_sync_ptr_t p;
	if (copy_from_user(&p, arg, sizeof p)) return -EFAULT;
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = p.flags & SND_SYNC_HWSYNC ? snd_sub_sync(s) : s->state == SND_ST_DISCONNECTED ? -ENODEV : 0;
	if (!r && !(p.flags & SND_SYNC_APPL) && s->boundary) {
		if (p.c.control.appl_ptr >= s->boundary) r = -EINVAL;
		else snd_sub_set_appl(s, p.c.control.appl_ptr);
	}
	if (!r) {
		if (!(p.flags & SND_SYNC_AVAIL_MIN)) *(volatile uint64_t *)&s->control->avail_min = p.c.control.avail_min;
		if (snd_sub_running(s)) snd_sub_quiet(s, 0);
		memset(&p.s, 0, sizeof p.s);
		memset(&p.c, 0, sizeof p.c);
		p.c.control.appl_ptr = snd_sub_appl(s);
		p.c.control.avail_min = *(volatile uint64_t *)&s->control->avail_min;
		snd_sub_publish(s);
		p.s.status = *s->status;
	}
	spin_unlock_irq(&snd_lock, fl);
	return r ? r : copy_to_user(arg, &p, sizeof p) ? -EFAULT : 0;
}

/* The program's position back over data the hardware has not reached, or on
 * past room it leaves as it is. The count that was possible goes back, or the
 * reason why none was. */
static int pcm_seek(snd_sub_t *s, void *arg, int forward)
{
	uint64_t frames, zero = 0;
	if (copy_from_user(&frames, arg, sizeof frames) || copy_to_user(arg, &zero, sizeof zero)) return -EFAULT;
	if (!frames) return 0;
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = snd_sub_sync(s);
	if (!r) {
		int64_t can = forward ? (int64_t)snd_sub_avail(s) : snd_sub_filled(s);
		if (s->dir == SND_CAPTURE && !forward) can = (int64_t)s->buffer - (int64_t)snd_sub_avail(s);
		uint64_t appl = snd_sub_appl(s);
		if (can < 0) can = 0;
		if (frames > (uint64_t)can) frames = (uint64_t)can;
		snd_sub_set_appl(s, forward ? appl + frames : appl >= frames ? appl - frames : appl + s->boundary - frames);
		snd_sub_quiet(s, 0);
	}
	spin_unlock_irq(&snd_lock, fl);
	if (r) frames = (uint64_t)(int64_t)r;
	return copy_to_user(arg, &frames, sizeof frames) ? -EFAULT : r;
}

/* ---- parameters ---- */

static int pcm_hw_refine(snd_sub_t *s, void *arg)
{
	snd_hw_params_t *p = kmalloc(sizeof *p);
	if (!p) return -ENOMEM;
	int r = copy_from_user(p, arg, sizeof *p) ? -EFAULT : snd_params_refine(s, p);
	if (!r && copy_to_user(arg, p, sizeof *p)) r = -EFAULT;
	kfree(p);
	return r;
}

static int pcm_hw_params(snd_sub_t *s, void *arg)
{
	snd_hw_params_t *p = kmalloc(sizeof *p);
	if (!p) return -ENOMEM;
	int r = copy_from_user(p, arg, sizeof *p) ? -EFAULT : snd_sub_hw_params(s, p);
	if (!r && copy_to_user(arg, p, sizeof *p)) r = -EFAULT;
	kfree(p);
	return r;
}

static int pcm_sw_params(snd_sub_t *s, void *arg)
{
	snd_sw_params_t p;
	if (copy_from_user(&p, arg, sizeof p)) return -EFAULT;
	if (p.tstamp_mode < 0 || p.tstamp_mode > 1 || !p.avail_min) return -EINVAL;
	int typed = p.proto >= SND_VERSION(2, 0, 12);
	if (typed && p.tstamp_type >= SND_TSTAMP_TYPES) return -EINVAL;
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = s->state == SND_ST_DISCONNECTED ? -ENODEV : s->state == SND_ST_OPEN ? -EBADFD : 0;
	if (!r && (p.silence_size >= s->boundary ? p.silence_threshold != 0
	                                         : p.silence_size > p.silence_threshold || p.silence_threshold > s->buffer)) r = -EINVAL;
	if (!r) {
		p.boundary = s->boundary;
		s->sw = p;
		if (typed) s->tstamp_type = (int)p.tstamp_type;
		*(volatile uint64_t *)&s->control->avail_min = p.avail_min;
		if (snd_sub_running(s)) {
			snd_sub_quiet(s, 0);
			snd_sub_wake(s);
		}
		snd_sub_publish(s);
	}
	spin_unlock_irq(&snd_lock, fl);
	return r ? r : copy_to_user(arg, &p, sizeof p) ? -EFAULT : 0;
}

static int pcm_channel_info(snd_sub_t *s, void *arg)
{
	snd_channel_info_t i;
	if (copy_from_user(&i, arg, sizeof i)) return -EFAULT;
	if (s->state == SND_ST_OPEN) return -EBADFD;
	if (i.channel >= s->channels) return -EINVAL;
	i.offset = 0;
	i.first = i.channel * s->sample_bits;
	i.step = s->channels * s->sample_bits;
	return copy_to_user(arg, &i, sizeof i) ? -EFAULT : 0;
}

/* ---- linked streams ---- */

static int pcm_link(snd_sub_t *s, int fd)
{
	vfs_file_t *f = fget(task_current()->fds, fd);
	if (!f) return -EBADFD;
	snd_sub_t *t = f->inode && f->inode->fops == &snd_pcm_fops ? ((pcm_file_t *)f->priv)->s : NULL;
	int r = !t ? -EBADFD : t == s ? -EINVAL : 0;
	if (!r) {
		uint64_t fl = spin_lock_irq(&snd_lock);
		int n = 1;
		for (snd_sub_t *u = s->link; u != s; u = u->link) n++;
		if (s->state == SND_ST_OPEN || s->state != t->state) r = -EBADFD;
		else if (t->link != t) r = -EALREADY;
		else if (n >= SND_PCM_SUBS * 2) r = -EINVAL;
		else { t->link = s->link; s->link = t; }
		spin_unlock_irq(&snd_lock, fl);
	}
	fput(f);
	return r;
}

static int pcm_unlink(snd_sub_t *s)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = s->link == s ? -EALREADY : 0;
	snd_sub_t *t = s;
	while (t->link != s) t = t->link;
	t->link = s->link;
	s->link = s;
	spin_unlock_irq(&snd_lock, fl);
	return r;
}

/* ---- the file ---- */

static int pcm_open(vfs_inode_t *in, vfs_file_t *f, int flags)
{
	pcm_file_t *pf = kmalloc(sizeof *pf);
	if (!pf) return -ENOMEM;
	mutex_lock(&snd_reg_lock);               /* the card stays while we wait for a free substream */
	snd_node_t *n = snd_node_of(in->rdev);
	snd_pcm_t *p = n ? n->obj : NULL;
	int dir = n ? n->dir : 0;
	int r = p ? snd_card_get(p->card) : -ENODEV;
	mutex_unlock(&snd_reg_lock);
	if (!r) {
		snd_card_t *c = p->card;
		r = snd_sub_open(p, dir, flags, &pf->s);
		snd_card_put(c);
	}
	if (r) { kfree(pf); return r; }
	f->priv = pf;
	return 0;
}

static int pcm_close(vfs_file_t *f)
{
	pcm_file_t *pf = f->priv;
	snd_sub_close(pf->s);
	kfree(pf);
	return 0;
}

static int pcm_poll(vfs_file_t *f)
{
	snd_sub_t *s = ((pcm_file_t *)f->priv)->s;
	int ok = s->dir == SND_CAPTURE ? SND_POLL_IN : SND_POLL_OUT, r;
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (snd_sub_running(s)) snd_sub_sync(s);
	uint64_t avail = s->boundary ? snd_sub_avail(s) : 0;
	switch (s->state) {
	case SND_ST_RUNNING: case SND_ST_PREPARED: case SND_ST_PAUSED:
		r = avail >= *(volatile uint64_t *)&s->control->avail_min ? ok : 0;
		break;
	case SND_ST_DRAINING:
		r = s->dir == SND_PLAYBACK ? 0 : avail ? ok : ok | SND_POLL_ERR;
		break;
	default:
		r = ok | SND_POLL_ERR;
	}
	spin_unlock_irq(&snd_lock, fl);
	return r;
}

static wait_queue_t *pcm_poll_src(vfs_file_t *f) { return &((pcm_file_t *)f->priv)->s->wait; }

static int put_int(void *arg, int32_t v) { return copy_to_user(arg, &v, sizeof v) ? -EFAULT : 0; }

static int pcm_info(snd_sub_t *s, void *arg)
{
	snd_pcm_info_t i;
	i.stream = s->dir;
	i.subdevice = (uint32_t)s->number;
	int r = snd_pcm_fill_info(s->pcm, &i);
	return r ? r : copy_to_user(arg, &i, sizeof i) ? -EFAULT : 0;
}

/* The calls that change the state and take no argument, or an int in arg */
static int pcm_control(vfs_file_t *f, snd_sub_t *s, uint32_t cmd, uint64_t arg)
{
	if (cmd == SNDPCM_PREPARE) return snd_sub_prepare(s);
	if (cmd == SNDPCM_DRAIN) return snd_sub_drain(s, (f->flags & O_NONBLOCK) != 0);
	if (cmd == SNDPCM_DROP) return snd_sub_drop(s);
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = s->state == SND_ST_DISCONNECTED ? -ENODEV : 0;
	if (!r) {
		switch (cmd) {
		case SNDPCM_START:
			r = snd_sub_start(s);
			break;
		case SNDPCM_PAUSE:
			r = snd_sub_pause(s, arg != 0);
			break;
		case SNDPCM_HWSYNC:
			r = snd_sub_sync(s);
			break;
		case SNDPCM_RESET:
			r = snd_sub_running(s) || s->state == SND_ST_PREPARED || s->state == SND_ST_PAUSED ? snd_sub_sync(s) : -EBADFD;
			if (s->state == SND_ST_DRAINING) r = -EBADFD;
			if (!r) snd_sub_set_appl(s, s->hw_ptr);
			break;
		case SNDPCM_XRUN:
			if (s->state == SND_ST_RUNNING) snd_sub_stop(s, SND_ST_XRUN);
			else if (s->state != SND_ST_XRUN) r = -EBADFD;
			break;
		case SNDPCM_RESUME:                      /* no driver keeps a stream through a sleep: prepare it */
			r = s->state == SND_ST_SUSPENDED ? -ENOSYS : -EBADFD;
			break;
		}
	}
	spin_unlock_irq(&snd_lock, fl);
	return r;
}

static int pcm_ioctl(vfs_file_t *f, uint32_t cmd, uint64_t uarg)
{
	pcm_file_t *pf = f->priv;
	snd_sub_t *s = pf->s;
	void *arg = (void *)(uintptr_t)uarg;
	int32_t v;
	if (s->state == SND_ST_DISCONNECTED) return -ENODEV;
	switch (cmd) {
	case SNDPCM_PVERSION:     return put_int(arg, SND_PCM_VERSION);
	case SNDPCM_INFO:         return pcm_info(s, arg);
	case SNDPCM_TSTAMP: case SNDPCM_TTSTAMP:
		if (copy_from_user(&v, arg, sizeof v)) return -EFAULT;
		if (v < 0 || v >= SND_TSTAMP_TYPES) return -EINVAL;
		s->tstamp_type = v;
		return 0;
	case SNDPCM_USER_PVERSION:
		return copy_from_user(&pf->user_version, arg, sizeof v) ? -EFAULT : 0;
	case SNDPCM_HW_REFINE:    return pcm_hw_refine(s, arg);
	case SNDPCM_HW_PARAMS:    return pcm_hw_params(s, arg);
	case SNDPCM_HW_FREE:      return snd_sub_hw_free(s);
	case SNDPCM_SW_PARAMS:    return pcm_sw_params(s, arg);
	case SNDPCM_STATUS:       return pcm_status(s, arg, 0);
	case SNDPCM_STATUS_EXT:   return pcm_status(s, arg, 1);
	case SNDPCM_DELAY:        return pcm_delay(s, arg);
	case SNDPCM_SYNC_PTR:     return pcm_sync_ptr(s, arg);
	case SNDPCM_CHANNEL_INFO: return pcm_channel_info(s, arg);
	case SNDPCM_REWIND:       return pcm_seek(s, arg, 0);
	case SNDPCM_FORWARD:      return pcm_seek(s, arg, 1);
	case SNDPCM_WRITEI: case SNDPCM_READI: return pcm_xferi(f, s, arg);
	case SNDPCM_WRITEN: case SNDPCM_READN:
		return s->state == SND_ST_OPEN ? -EBADFD : -EINVAL;      /* the ring is interleaved */
	case SNDPCM_LINK:         return pcm_link(s, (int)uarg);
	case SNDPCM_UNLINK:       return pcm_unlink(s);
	case SNDPCM_PREPARE: case SNDPCM_DRAIN: case SNDPCM_DROP: case SNDPCM_START: case SNDPCM_PAUSE:
	case SNDPCM_HWSYNC: case SNDPCM_RESET: case SNDPCM_XRUN: case SNDPCM_RESUME:
		return pcm_control(f, s, cmd, uarg);
	}
	return -ENOTTY;
}

/* ---- mapping ---- */

/* Which page an offset names: the ring's, or one of the two shared ones. The
 * status page is read-only for programs. */
static uint64_t pcm_mmap_page(vfs_file_t *f, off_t off, int shared_write)
{
	snd_sub_t *s = ((pcm_file_t *)f->priv)->s;
	uint64_t at = (uint64_t)off, page = 0;
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (at == SND_MMAP_STATUS || at == SND_MMAP_STATUS_OLD) page = shared_write ? 0 : s->status_phys;
	else if (at == SND_MMAP_CONTROL || at == SND_MMAP_CONTROL_OLD) page = s->hw.info & SND_INFO_SYNC_APPL ? 0 : s->control_phys;
	else if (s->area && at < s->area_bytes) page = s->area_phys + at;
	if (page) pmm_hold((void *)page);
	spin_unlock_irq(&snd_lock, fl);
	return page;
}

/* One of the two pages is mapped alone and whole, the status page only to read
 * whatever was asked for; the ring as far as its buffer goes, by the access it
 * was set up for. */
static int pcm_mmap_check(vfs_file_t *f, uint64_t off, uint64_t len, int rd, int wr)
{
	snd_sub_t *s = ((pcm_file_t *)f->priv)->s;
	int status = off == SND_MMAP_STATUS || off == SND_MMAP_STATUS_OLD;
	if (s->state == SND_ST_DISCONNECTED) return -ENODEV;
	if (status || off == SND_MMAP_CONTROL || off == SND_MMAP_CONTROL_OLD) {
		if (s->hw.info & SND_INFO_SYNC_APPL && !status) return -ENXIO;
		return !rd || len > PAGE_SIZE ? -EINVAL : status ? VFS_MAP_NOWRITE : 0;
	}
	if (!rd && !(wr && s->dir == SND_PLAYBACK)) return -EINVAL;
	if (s->state == SND_ST_OPEN) return -EBADFD;
	if (!(s->hw.info & SND_INFO_MMAP)) return -ENXIO;
	if (s->access != SND_ACCESS_MMAP_I) return -EINVAL;
	uint64_t ring = ((uint64_t)s->buffer * s->frame_bytes + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1);
	return len > ring || off > ring - len ? -EINVAL : 0;
}

vfs_fops_t snd_pcm_fops = {
	.open = pcm_open, .close = pcm_close, .read = pcm_read, .write = pcm_write, .ioctl = pcm_ioctl,
	.poll = pcm_poll, .poll_src = pcm_poll_src, .mmap_page = pcm_mmap_page, .mmap_check = pcm_mmap_check,
};
