/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /dev/dsp: a card's first PCM device through the older sound interface, OSS.
 *
 * A program sets a format, channels and a rate and writes samples. What the
 * hardware cannot run as asked is converted here: sample formats, mono and
 * stereo, and the rate (by straight lines between samples). The stream below is
 * an ordinary substream of the sound core, so while a program has it, ALSA
 * programs find the device busy, and the other way round.
 *
 * Counts are in the program's bytes. The stream starts once a fragment is
 * written; when the program falls behind it stops, and the next write starts
 * it again.
 *
 * GETOPTR's ptr is a place in the buffer, and ALSA's oss plugin looks at nothing
 * else: a whole buffer heard between two looks would be the same place again and
 * the plugin would wait for good for room it has. So one look never shows a
 * whole buffer, and the next one shows the rest.
 */
#include <kernel/hal.h>
#include <kernel/ioctl.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/proc.h>
#include "snd.h"

#define OSS_MAJOR    14
#define OSS_DSP(n)   (16 * (n) + 3)

#define DSP_RESET        _IO('P', 0)
#define DSP_SYNC         _IO('P', 1)
#define DSP_SPEED        _IOWR('P', 2, int)
#define DSP_STEREO       _IOWR('P', 3, int)
#define DSP_GETBLKSIZE   _IOWR('P', 4, int)
#define DSP_SETFMT       _IOWR('P', 5, int)
#define DSP_CHANNELS     _IOWR('P', 6, int)
#define DSP_POST         _IO('P', 8)
#define DSP_SUBDIVIDE    _IOWR('P', 9, int)
#define DSP_SETFRAGMENT  _IOWR('P', 10, int)
#define DSP_GETFMTS      _IOR('P', 11, int)
#define DSP_GETOSPACE    _IOR('P', 12, oss_space_t)
#define DSP_GETISPACE    _IOR('P', 13, oss_space_t)
#define DSP_NONBLOCK     _IO('P', 14)
#define DSP_GETCAPS      _IOR('P', 15, int)
#define DSP_GETTRIGGER   _IOR('P', 16, int)
#define DSP_SETTRIGGER   _IOW('P', 16, int)
#define DSP_GETIPTR      _IOR('P', 17, oss_count_t)
#define DSP_GETOPTR      _IOR('P', 18, oss_count_t)
#define DSP_SETDUPLEX    _IO('P', 22)
#define DSP_GETODELAY    _IOR('P', 23, int)
#define OSS_GETVERSION   _IOR('M', 118, int)
#define OSS_VERSION      0x030802
#define CAP_REVISION     1
#define CAP_DUPLEX       0x0100
#define CAP_TRIGGER      0x1000
#define TRIG_INPUT       1
#define TRIG_OUTPUT      2

typedef struct { int fragments, fragstotal, fragsize, bytes; } oss_space_t;
typedef struct { int bytes, blocks, ptr; } oss_count_t;

#define FRAG_LOG2_MIN 4
#define FRAG_LOG2_MAX 17
#define FRAG_LOG2     12                 /* 4 KB when nobody asked */
#define BUFFER_BYTES  65536u             /* and a buffer of so much */
#define CHANNELS_MAX  8
#define CHUNK         4096u              /* converted at a time */

/* A program's sample formats: the OSS bit, and what the core calls it */
static const struct { int oss; uint8_t fmt, bytes; } oss_formats[] = {
	{ 0x0010, SND_FMT_S16_LE, 2 }, { 0x0008, SND_FMT_U8, 1 }, { 0x0040, SND_FMT_S8, 1 }, { 0x0020, SND_FMT_S16_BE, 2 },
	{ 0x0080, SND_FMT_U16_LE, 2 }, { 0x0100, SND_FMT_U16_BE, 2 }, { 0x0001, SND_FMT_MU_LAW, 1 }, { 0x1000, SND_FMT_S32_LE, 4 },
};
#define NFORMATS ((int)(sizeof oss_formats / sizeof oss_formats[0]))

typedef struct {
	snd_sub_t *s;                    /* NULL: this file does not go this way */
	int      ready, held;            /* the stream is set up as asked; SETTRIGGER keeps it still */
	uint32_t frag, frags;            /* the program's fragment in bytes, and how many */
	uint32_t frame;                  /* its frame in bytes */
	uint64_t moved;                  /* bytes it wrote or read */
	uint64_t told;                   /* how many of them GETOPTR's ptr has shown as done */
	uint64_t blocks;                 /* fragments GETOPTR has reported */
	/* between the program's frames and the stream's */
	int      convert;
	uint64_t phase;                  /* 32.32: how far past the frame in last the next one is */
	int32_t  last[CHANNELS_MAX], next[CHANNELS_MAX];
	uint8_t  part[CHANNELS_MAX * 4]; /* of a frame written in pieces */
	uint32_t nparts;
} oss_stream_t;

typedef struct {
	snd_pcm_t *pcm;
	mutex_t  lock;
	int      fmt, channels, nonblock;     /* fmt: a place in oss_formats */
	uint32_t rate;
	int      frag_log2, frag_count, subdivide;   /* as asked, 0: not */
	oss_stream_t st[2];
	wait_queue_t polled;                  /* who polls either stream */
	uint8_t *in, *out;                    /* a chunk before and after conversion */
} oss_file_t;

/* ---- samples ---- */

static int32_t sample_get(int fmt, const uint8_t *p)
{
	switch (fmt) {
	case SND_FMT_S8:     return (int32_t)((uint32_t)p[0] << 24);
	case SND_FMT_U8:     return (int32_t)((uint32_t)(p[0] ^ 0x80) << 24);
	case SND_FMT_S16_LE: return (int32_t)((uint32_t)p[1] << 24 | (uint32_t)p[0] << 16);
	case SND_FMT_S16_BE: return (int32_t)((uint32_t)p[0] << 24 | (uint32_t)p[1] << 16);
	case SND_FMT_U16_LE: return (int32_t)((uint32_t)(p[1] ^ 0x80) << 24 | (uint32_t)p[0] << 16);
	case SND_FMT_U16_BE: return (int32_t)((uint32_t)(p[0] ^ 0x80) << 24 | (uint32_t)p[1] << 16);
	case SND_FMT_S24_3LE: return (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8);
	case SND_FMT_S24_LE: return (int32_t)((uint32_t)p[2] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[0] << 8);
	case SND_FMT_S32_LE: return (int32_t)((uint32_t)p[3] << 24 | (uint32_t)p[2] << 16 | (uint32_t)p[1] << 8 | p[0]);
	case SND_FMT_MU_LAW: {               /* G.711: sign, exponent, mantissa, all inverted */
		int v = ~p[0] & 0xFF, mag = (((v & 0xF) << 3) + 0x84) << (v >> 4 & 7);
		return (v & 0x80 ? 0x84 - mag : mag - 0x84) * 65536;
	}
	}
	return 0;
}

static void sample_put(int fmt, uint8_t *p, int32_t v)
{
	uint32_t u = (uint32_t)v;
	switch (fmt) {
	case SND_FMT_S8:     p[0] = (uint8_t)(u >> 24); break;
	case SND_FMT_U8:     p[0] = (uint8_t)(u >> 24) ^ 0x80; break;
	case SND_FMT_S16_LE: p[0] = (uint8_t)(u >> 16); p[1] = (uint8_t)(u >> 24); break;
	case SND_FMT_S16_BE: p[1] = (uint8_t)(u >> 16); p[0] = (uint8_t)(u >> 24); break;
	case SND_FMT_U16_LE: p[0] = (uint8_t)(u >> 16); p[1] = (uint8_t)(u >> 24) ^ 0x80; break;
	case SND_FMT_U16_BE: p[1] = (uint8_t)(u >> 16); p[0] = (uint8_t)(u >> 24) ^ 0x80; break;
	case SND_FMT_S24_3LE: case SND_FMT_S24_LE:
		p[0] = (uint8_t)(u >> 8); p[1] = (uint8_t)(u >> 16); p[2] = (uint8_t)(u >> 24);
		if (fmt == SND_FMT_S24_LE) p[3] = v < 0 ? 0xFF : 0;
		break;
	case SND_FMT_S32_LE: p[0] = (uint8_t)u; p[1] = (uint8_t)(u >> 8); p[2] = (uint8_t)(u >> 16); p[3] = (uint8_t)(u >> 24); break;
	case SND_FMT_MU_LAW: {
		int32_t s = v >> 16, mag = s < 0 ? -s : s, e = 7;
		if (mag > 32635) mag = 32635;
		mag += 0x84;
		while (e > 0 && !(mag & 0x80 << e)) e--;
		p[0] = (uint8_t)~((s < 0 ? 0x80 : 0) | e << 4 | (mag >> (e + 3) & 0xF));
		break;
	}
	}
}

typedef struct { int fmt; uint32_t channels, bytes, rate; } shape_t;    /* bytes: of a frame */

/* A frame of a into to[], in b's number of channels: one is on every one, more
 * than b has are left out, two into one is their middle */
static void frame_get(const shape_t *a, const shape_t *b, const uint8_t *p, int32_t *to)
{
	uint32_t one = a->bytes / a->channels;
	int32_t v[CHANNELS_MAX];
	for (uint32_t i = 0; i < a->channels; i++) v[i] = sample_get(a->fmt, p + i * one);
	if (a->channels == 2 && b->channels == 1) { to[0] = v[0] / 2 + v[1] / 2; return; }
	for (uint32_t i = 0; i < b->channels; i++) to[i] = i < a->channels ? v[i] : a->channels == 1 ? v[0] : 0;
}

/* Frames of shape a at in to frames of shape b at out. Uses up to *nin, makes up to
 * nout; how many it made, and in *nin how many it used. */
static uint32_t shape_convert(oss_stream_t *st, const shape_t *a, const shape_t *b, const uint8_t *in, uint32_t *nin,
                              uint8_t *out, uint32_t nout)
{
	uint64_t step = ((uint64_t)a->rate << 32) / b->rate;
	uint32_t used = 0, made = 0, one = b->bytes / b->channels;
	for (;;) {
		while (st->phase >> 32) {            /* the next input frame is due */
			if (used == *nin) return made;
			memcpy(st->last, st->next, sizeof st->last);
			frame_get(a, b, in + (size_t)used++ * a->bytes, st->next);
			st->phase -= 1ull << 32;
		}
		if (made == nout) break;
		for (uint32_t i = 0; i < b->channels; i++) {
			int64_t v = st->last[i] + (((int64_t)st->next[i] - st->last[i]) * (int64_t)(st->phase >> 1) >> 31);
			sample_put(b->fmt, out + (size_t)made * b->bytes + i * one, a->rate == b->rate ? st->next[i] : (int32_t)v);
		}
		made++;
		st->phase += step;
	}
	*nin = used;
	return made;
}

static shape_t program_shape(const oss_file_t *f)
{
	uint32_t ch = (uint32_t)f->channels;
	return (shape_t){ oss_formats[f->fmt].fmt, ch, ch * oss_formats[f->fmt].bytes, f->rate };
}

static shape_t stream_shape(const snd_sub_t *s) { return (shape_t){ s->format, s->channels, s->frame_bytes, s->rate }; }

/* ---- setting the stream up ---- */

/* The nearest the hardware has to what the program wants */
static void nearest(const snd_hw_t *hw, const oss_file_t *f, int *fmt, uint32_t *channels, uint32_t *rate)
{
	const snd_conf_t *best = NULL;
	uint32_t best_rate = 0, best_off = ~0u;
	for (int i = 0; i < hw->nconfs; i++) {
		const snd_conf_t *c = &hw->confs[i];
		uint32_t r = f->rate < c->rate_min ? c->rate_min : f->rate > c->rate_max ? c->rate_max : f->rate;
		if (c->rates) {
			r = c->rates[0];
			for (int k = 1; k < c->nrates; k++) {
				uint32_t a = c->rates[k] > f->rate ? c->rates[k] - f->rate : f->rate - c->rates[k];
				uint32_t b = r > f->rate ? r - f->rate : f->rate - r;
				if (a < b || (a == b && c->rates[k] > r)) r = c->rates[k];
			}
		}
		uint32_t off = (r > f->rate ? r - f->rate : f->rate - r) + 1000 * (c->ch_min > (uint32_t)f->channels || c->ch_max < (uint32_t)f->channels);
		if (off >= best_off) continue;
		best = c;
		best_off = off;
		best_rate = r;
	}
	*rate = best_rate;
	uint32_t ch = (uint32_t)f->channels;
	*channels = ch < best->ch_min ? best->ch_min : ch > best->ch_max ? best->ch_max : ch;
	static const uint8_t order[] = { SND_FMT_S16_LE, SND_FMT_S32_LE, SND_FMT_S24_3LE, SND_FMT_S24_LE, SND_FMT_U8 };
	*fmt = oss_formats[f->fmt].fmt;
	for (size_t i = 0; i < sizeof order && !(best->formats & SND_FMTBIT(*fmt)); i++) *fmt = order[i];
}

static void params_any(snd_hw_params_t *p)
{
	memset(p, 0, sizeof *p);
	memset(p->masks, 0xFF, sizeof p->masks);
	for (int i = 0; i < SND_P_INTERVALS; i++) p->intervals[i].max = ~0u;
	p->rmask = ~0u;
}

static void param_is(snd_hw_params_t *p, int which, uint32_t v)
{
	p->intervals[which - SND_P_SAMPLE_BITS] = (snd_interval_t){ v, v, SND_IV_INTEGER };
}

static void param_most(snd_hw_params_t *p, int which, uint32_t v)
{
	p->intervals[which - SND_P_SAMPLE_BITS] = (snd_interval_t){ 0, v, 0 };
}

static void mask_is(snd_mask_t *m, int v)
{
	memset(m, 0, sizeof *m);
	m->bits[v / 32] = 1u << (v % 32);
}

/* The fragment the program gets, in its own bytes, and how many of them */
static void pick_fragments(const oss_file_t *f, oss_stream_t *st)
{
	int log2 = f->frag_log2 ? f->frag_log2 : FRAG_LOG2;
	if (f->subdivide > 1) for (int d = f->subdivide; d > 1; d /= 2) log2--;
	if (log2 < FRAG_LOG2_MIN) log2 = FRAG_LOG2_MIN;
	st->frag = 1u << log2;
	st->frags = f->frag_count ? (uint32_t)f->frag_count : BUFFER_BYTES >> log2;
	if (st->frags < 2) st->frags = 2;
}

/* The stream for the parameters as they are now. f->lock held. */
static int make_ready(oss_file_t *f, int dir)
{
	oss_stream_t *st = &f->st[dir];
	snd_sub_t *s = st->s;
	if (!s) return -EBADF;
	if (st->ready && s->state != SND_ST_DISCONNECTED) return 0;
	snd_hw_params_t *p = kmalloc(sizeof *p);
	if (!p) return -ENOMEM;
	int fmt;
	uint32_t channels, rate;
	shape_t a = program_shape(f);
	pick_fragments(f, st);
	nearest(&s->hw, f, &fmt, &channels, &rate);
	uint32_t frames = st->frag / a.bytes ? st->frag / a.bytes : 1;
	uint32_t period = (uint32_t)((uint64_t)frames * rate / f->rate), bytes = channels * (uint32_t)snd_format_bits(fmt) / 8;
	if (period * bytes < s->hw.period_bytes_min) period = (s->hw.period_bytes_min + bytes - 1) / bytes;
	int r = -EINVAL;
	for (int loose = 0; r == -EINVAL && loose < 3; loose++) {       /* exactly so, or near it, or as it comes */
		params_any(p);
		mask_is(&p->masks[SND_P_ACCESS], SND_ACCESS_RW_I);
		mask_is(&p->masks[SND_P_FORMAT], fmt);
		param_is(p, SND_P_CHANNELS, channels);
		param_is(p, SND_P_RATE, rate);
		if (!loose) param_is(p, SND_P_PERIOD_SIZE, period);
		if (!loose) param_is(p, SND_P_PERIODS, st->frags);
		if (loose == 1) param_most(p, SND_P_BUFFER_SIZE, period * st->frags);
		r = snd_sub_hw_params(s, p);
	}
	kfree(p);
	if (r) return r;
	st->frame = a.bytes;
	shape_t b = stream_shape(s);
	st->convert = a.fmt != b.fmt || a.channels != b.channels || a.rate != b.rate;
	st->frags = s->periods;
	st->frag = (uint32_t)((uint64_t)s->period * a.rate / b.rate) * a.bytes;
	uint64_t fl = spin_lock_irq(&snd_lock);
	s->sw.start_threshold = dir == SND_CAPTURE ? 1 : s->boundary;      /* playback starts when we say */
	s->sw.avail_min = s->period;
	*(volatile uint64_t *)&s->control->avail_min = s->period;
	spin_unlock_irq(&snd_lock, fl);
	r = snd_sub_prepare(s);
	st->ready = r == 0;
	st->moved = st->told = st->blocks = 0;
	st->nparts = 0;
	st->phase = 1ull << 32;
	return r;
}

/* The parameters change: what is there is dropped, the next use sets the stream up */
static void unready(oss_file_t *f)
{
	for (int d = 0; d < 2; d++) {
		oss_stream_t *st = &f->st[d];
		if (!st->s || !st->ready) continue;
		snd_sub_drop(st->s);
		snd_sub_hw_free(st->s);
		st->ready = 0;
	}
}

/* ---- counting, in the program's bytes ---- */

static uint64_t to_program(const oss_file_t *f, const oss_stream_t *st, uint64_t frames)
{
	return st->s->rate == f->rate ? frames * st->frame : frames * f->rate / st->s->rate * st->frame;
}

/* What is between the program and the hardware, and the room there is; snd_lock taken here */
static void stream_look(const oss_file_t *f, oss_stream_t *st, uint64_t *waiting, uint64_t *room)
{
	snd_sub_t *s = st->s;
	uint64_t fl = spin_lock_irq(&snd_lock);
	if (snd_sub_running(s)) snd_sub_sync(s);
	uint64_t avail = snd_sub_avail(s);
	if (s->state == SND_ST_XRUN || s->state == SND_ST_SETUP) avail = s->dir == SND_CAPTURE ? 0 : s->buffer;
	if (avail > s->buffer) avail = s->buffer;
	spin_unlock_irq(&snd_lock, fl);
	uint64_t all = to_program(f, st, s->buffer), a = to_program(f, st, avail);
	*room = s->dir == SND_CAPTURE ? all - a : a;
	*waiting = s->dir == SND_CAPTURE ? a : all - a;
}

/* ---- playing ---- */

static int start_now(oss_stream_t *st)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	int r = 0;
	if (!st->held && st->s->state == SND_ST_PREPARED && snd_sub_filled(st->s) > 0) r = snd_sub_start(st->s);
	spin_unlock_irq(&snd_lock, fl);
	return r;
}

static int kernel_copy(snd_sub_t *s, uint8_t *ring, uint64_t done, uint32_t n, void *buf)
{
	uint8_t *k = (uint8_t *)buf + done * s->frame_bytes;
	if (s->dir == SND_CAPTURE) memcpy(k, ring, (size_t)n * s->frame_bytes);
	else memcpy(ring, k, (size_t)n * s->frame_bytes);
	return 0;
}

/* It fell behind, or the machine slept: the stream begins again, and the program need not know */
static int fell(int64_t r) { return r == -EPIPE || r == -ESTRPIPE; }

/* Room for one more frame of the stream at least: its count, 0 with r set otherwise */
static uint32_t wait_room(oss_file_t *f, oss_stream_t *st, int nonblock, int *r)
{
	snd_sub_t *s = st->s;
	(void)f;
	for (;;) {
		uint64_t fl = spin_lock_irq(&snd_lock);
		if (snd_sub_running(s)) snd_sub_sync(s);
		int state = s->state;
		uint64_t avail = snd_sub_avail(s);
		spin_unlock_irq(&snd_lock, fl);
		if (state == SND_ST_XRUN || state == SND_ST_SUSPENDED || state == SND_ST_SETUP) {   /* from the start again */
			if ((*r = snd_sub_prepare(s))) return 0;
			continue;
		}
		if (state == SND_ST_DISCONNECTED) { *r = -ENODEV; return 0; }
		if (avail) return avail > s->buffer ? s->buffer : (uint32_t)avail;
		if (nonblock) { *r = -EAGAIN; return 0; }
		if (!st->held) start_now(st);
		*r = snd_sub_wait(s, s->period < s->buffer ? s->period : 1);
		if (fell(*r)) { *r = 0; continue; }
		if (*r) return 0;
	}
}

/* Whole frames at f->in to the stream. How many of n went, or an errno. */
static int64_t play_frames(oss_file_t *f, oss_stream_t *st, uint32_t n, int nonblock)
{
	snd_sub_t *s = st->s;
	shape_t a = program_shape(f), b = stream_shape(s);
	uint32_t done = 0;
	int r = 0;
	while (done < n) {
		uint32_t room = wait_room(f, st, nonblock, &r), used = n - done;
		if (!room) break;
		uint32_t most = CHUNK * 4 / b.bytes, made;
		if (room > most) room = most;
		made = shape_convert(st, &a, &b, f->in + (size_t)done * a.bytes, &used, f->out, room);
		int64_t went = made ? snd_sub_transfer(s, made, 1, kernel_copy, f->out) : 0;
		if (went < 0 && !fell(went)) { r = (int)went; break; }
		done += used;
	}
	return done ? (int64_t)done : r;
}

static ssize_t dsp_write(vfs_file_t *file, const void *buf, size_t len)
{
	oss_file_t *f = file->priv;
	oss_stream_t *st = &f->st[SND_PLAYBACK];
	const uint8_t *u = buf;
	size_t done = 0;
	mutex_lock(&f->lock);
	int nonblock = f->nonblock || (file->flags & O_NONBLOCK), r = make_ready(f, SND_PLAYBACK);
	while (!r && done < len) {
		uint32_t have = st->nparts, n = CHUNK - have;            /* the start of a frame from the last write */
		memcpy(f->in, st->part, have);
		if (n > len - done) n = (uint32_t)(len - done);
		if (fop_copy_from(f->in + have, u + done, n)) { r = -EFAULT; break; }
		uint32_t frames = (have + n) / st->frame, rest = (have + n) % st->frame;
		int64_t went = frames ? play_frames(f, st, frames, nonblock) : 0;
		if (went < 0) { r = (int)went; break; }
		uint32_t took = (uint32_t)went * st->frame;
		if ((uint32_t)went == frames) {
			memcpy(st->part, f->in + took, rest);
			st->nparts = rest;
			took += rest;
		} else {
			st->nparts = 0;
		}
		done += took - have;
		st->moved += took - have;
		uint64_t fl = spin_lock_irq(&snd_lock);
		int full = snd_sub_filled(st->s) >= (int64_t)st->s->period;
		spin_unlock_irq(&snd_lock, fl);
		if (full) r = start_now(st);
		if ((uint32_t)went < frames) break;
	}
	mutex_unlock(&f->lock);
	return done ? (ssize_t)done : r;
}

/* ---- recording ---- */

static ssize_t dsp_read(vfs_file_t *file, void *buf, size_t len)
{
	oss_file_t *f = file->priv;
	oss_stream_t *st = &f->st[SND_CAPTURE];
	size_t done = 0;
	mutex_lock(&f->lock);
	int nonblock = f->nonblock || (file->flags & O_NONBLOCK), r = make_ready(f, SND_CAPTURE);
	shape_t a = { 0 }, b = { 0 };
	if (!r) { a = stream_shape(st->s); b = program_shape(f); }
	while (!r && len - done >= b.bytes) {
		snd_sub_t *s = st->s;
		uint32_t want = (uint32_t)((len - done) / b.bytes < CHUNK / b.bytes ? (len - done) / b.bytes : CHUNK / b.bytes);
		uint64_t take = ((uint64_t)want * a.rate + b.rate - 1) / b.rate, most = CHUNK * 4 / a.bytes;
		if (s->state == SND_ST_XRUN || s->state == SND_ST_SUSPENDED) r = snd_sub_prepare(s);
		if (r) break;
		if (take > most) take = most;
		int64_t n = snd_sub_transfer(s, take ? take : 1, nonblock || done, kernel_copy, f->out);
		if (fell(n)) continue;
		if (n <= 0) { r = done ? 0 : (int)n; break; }
		uint32_t used = (uint32_t)n, made = shape_convert(st, &a, &b, f->out, &used, f->in, CHUNK / b.bytes);
		if (made * b.bytes > len - done) made = (uint32_t)((len - done) / b.bytes);
		if (fop_copy_to((uint8_t *)buf + done, f->in, (size_t)made * b.bytes)) { r = -EFAULT; break; }
		done += (size_t)made * b.bytes;
		st->moved += (uint64_t)made * b.bytes;
	}
	mutex_unlock(&f->lock);
	return done ? (ssize_t)done : r;
}

/* ---- the calls ---- */

static int dsp_sync(oss_file_t *f, int nonblock)
{
	oss_stream_t *st = &f->st[SND_PLAYBACK];
	if (!st->s || !st->ready || st->held) return 0;
	if (st->nparts) {                        /* a frame begun is finished with silence */
		snd_format_silence(oss_formats[f->fmt].fmt, st->part + st->nparts, st->frame - st->nparts);
		memcpy(f->in, st->part, st->frame);
		st->nparts = 0;
		play_frames(f, st, 1, 0);
	}
	int r = snd_sub_drain(st->s, nonblock);
	return fell(r) || r == -EAGAIN ? 0 : r;
}

static void dsp_reset(oss_file_t *f)
{
	for (int d = 0; d < 2; d++) {
		oss_stream_t *st = &f->st[d];
		if (!st->s || !st->ready) continue;
		snd_sub_drop(st->s);
		snd_sub_prepare(st->s);
		st->moved = st->told = st->blocks = 0;
		st->nparts = 0;
		st->phase = 1ull << 32;
		st->held = 0;
	}
}

static int dsp_trigger(oss_file_t *f, int bits)
{
	int r = 0;
	for (int d = 0; d < 2 && !r; d++) {
		oss_stream_t *st = &f->st[d];
		int on = bits & (d == SND_PLAYBACK ? TRIG_OUTPUT : TRIG_INPUT);
		if (!st->s) continue;
		r = make_ready(f, d);
		if (r) break;
		uint64_t fl = spin_lock_irq(&snd_lock);
		snd_sub_t *s = st->s;
		st->held = !on;
		if (!on && s->state == SND_ST_RUNNING) snd_sub_pause(s, 1);
		else if (on && s->state == SND_ST_PAUSED) r = snd_sub_pause(s, 0);
		else if (on && s->state == SND_ST_PREPARED && (d == SND_CAPTURE || snd_sub_filled(s) > 0)) r = snd_sub_start(s);
		spin_unlock_irq(&snd_lock, fl);
	}
	return r;
}

static int dsp_space(oss_file_t *f, int dir, void *arg)
{
	oss_stream_t *st = &f->st[dir];
	int r = make_ready(f, dir);
	if (r) return r == -EBADF ? -EINVAL : r;
	uint64_t waiting, room, n;
	stream_look(f, st, &waiting, &room);
	n = dir == SND_CAPTURE ? waiting : room;
	oss_space_t o = { (int)(n / st->frag), (int)st->frags, (int)st->frag, (int)n };
	return copy_to_user(arg, &o, sizeof o) ? -EFAULT : 0;
}

static int dsp_ptr(oss_file_t *f, int dir, void *arg)
{
	oss_stream_t *st = &f->st[dir];
	int r = make_ready(f, dir);
	if (r) return r == -EBADF ? -EINVAL : r;
	uint64_t waiting, room, limit = (uint64_t)st->frag * st->frags;
	stream_look(f, st, &waiting, &room);
	uint64_t done = dir == SND_CAPTURE ? st->moved + waiting : st->moved > waiting ? st->moved - waiting : 0;
	done -= done % st->frame;
	uint64_t most = st->told + limit - st->frame;
	st->told = done < most ? done : most;
	oss_count_t o = { (int)(done & 0x7FFFFFFF), (int)(done / st->frag - st->blocks), (int)(st->told % limit) };
	st->blocks = done / st->frag;
	return copy_to_user(arg, &o, sizeof o) ? -EFAULT : 0;
}

/* The calls that take an int and give one back; 1: *v goes to the program */
static int dsp_set(oss_file_t *f, uint32_t cmd, int *v)
{
	switch (cmd) {
	case DSP_SPEED:
		if (*v <= 0) { *v = (int)f->rate; return 1; }
		*v = *v < 4000 ? 4000 : *v > 192000 ? 192000 : *v;
		if ((uint32_t)*v != f->rate) unready(f);
		f->rate = (uint32_t)*v;
		return 1;
	case DSP_STEREO: case DSP_CHANNELS: {
		int n = cmd == DSP_STEREO ? (*v ? 2 : 1) : *v;
		if (n <= 0) { *v = f->channels; return 1; }
		if (n > CHANNELS_MAX) n = CHANNELS_MAX;
		if (n != f->channels) unready(f);
		f->channels = n;
		*v = cmd == DSP_STEREO ? n - 1 : n;
		return 1;
	}
	case DSP_SETFMT:
		for (int i = 0; *v && i < NFORMATS; i++) {
			if (oss_formats[i].oss != *v) continue;
			if (i != f->fmt) unready(f);
			f->fmt = i;
		}
		*v = oss_formats[f->fmt].oss;        /* 0 asks, an unknown one gets what is there */
		return 1;
	case DSP_SUBDIVIDE:
		if (*v == 0) { *v = f->subdivide ? f->subdivide : 1; return 1; }
		if (f->subdivide || f->frag_log2 || (*v != 1 && *v != 2 && *v != 4)) return -EINVAL;
		f->subdivide = *v;
		unready(f);
		return 1;
	case DSP_SETFRAGMENT: {                      /* the size in the low half as log2, the count above */
		int log2 = *v & 0xFFFF, n = (int)((uint32_t)*v >> 16);
		log2 = log2 < FRAG_LOG2_MIN ? FRAG_LOG2_MIN : log2 > FRAG_LOG2_MAX ? FRAG_LOG2_MAX : log2;
		n = n < 2 ? 2 : n;
		while (n > 2 && (uint64_t)n << log2 > 4u << 20) n /= 2;
		if (f->frag_log2 != log2 || f->frag_count != n) unready(f);
		f->frag_log2 = log2;
		f->frag_count = n;
		*v = n << 16 | log2;
		return 1;
	}
	}
	return -ENOTTY;
}

static int dsp_get(oss_file_t *f, uint32_t cmd, int *v)
{
	int r = 0;
	uint64_t waiting = 0, room;
	oss_stream_t *play = &f->st[SND_PLAYBACK], *st = play->s ? play : &f->st[SND_CAPTURE];
	switch (cmd) {
	case OSS_GETVERSION: *v = OSS_VERSION; break;
	case DSP_GETFMTS:
		*v = 0;
		for (int i = 0; i < NFORMATS; i++) *v |= oss_formats[i].oss;
		break;
	case DSP_GETCAPS:
		*v = CAP_REVISION | CAP_TRIGGER | (f->pcm->nsubs[0] && f->pcm->nsubs[1] ? CAP_DUPLEX : 0);
		break;
	case DSP_GETBLKSIZE:
		r = make_ready(f, st == play ? SND_PLAYBACK : SND_CAPTURE);
		*v = (int)st->frag;
		break;
	case DSP_GETTRIGGER:
		*v = (play->s && !play->held ? TRIG_OUTPUT : 0) | (f->st[SND_CAPTURE].s && !f->st[SND_CAPTURE].held ? TRIG_INPUT : 0);
		break;
	case DSP_GETODELAY:
		if (!play->s) return -EINVAL;
		r = make_ready(f, SND_PLAYBACK);
		if (!r) stream_look(f, play, &waiting, &room);
		*v = (int)waiting;
		break;
	default: return -ENOTTY;
	}
	return r ? r : 1;
}

static int dsp_ioctl(vfs_file_t *file, uint32_t cmd, uint64_t uarg)
{
	oss_file_t *f = file->priv;
	void *arg = (void *)(uintptr_t)uarg;
	int v = 0, r;
	if ((cmd >> 30 & 1) && (cmd >> 16 & 0x3FFF) == sizeof v && copy_from_user(&v, arg, sizeof v)) return -EFAULT;
	mutex_lock(&f->lock);
	switch (cmd) {
	case DSP_RESET:      dsp_reset(f); r = 0; break;
	case DSP_SYNC:       r = dsp_sync(f, (file->flags & O_NONBLOCK) != 0); break;
	case DSP_POST:       r = f->st[SND_PLAYBACK].s && f->st[SND_PLAYBACK].ready ? start_now(&f->st[SND_PLAYBACK]) : 0; break;
	case DSP_NONBLOCK:   f->nonblock = 1; r = 0; break;
	case DSP_SETDUPLEX:  r = f->st[0].s && f->st[1].s ? 0 : -EIO; break;
	case DSP_SETTRIGGER: r = dsp_trigger(f, v); break;
	case DSP_GETOSPACE:  r = dsp_space(f, SND_PLAYBACK, arg); break;
	case DSP_GETISPACE:  r = dsp_space(f, SND_CAPTURE, arg); break;
	case DSP_GETOPTR:    r = dsp_ptr(f, SND_PLAYBACK, arg); break;
	case DSP_GETIPTR:    r = dsp_ptr(f, SND_CAPTURE, arg); break;
	default:
		r = dsp_set(f, cmd, &v);
		if (r == -ENOTTY) r = dsp_get(f, cmd, &v);
	}
	mutex_unlock(&f->lock);
	if (r == 1) r = copy_to_user(arg, &v, sizeof v) ? -EFAULT : 0;
	return r;
}

static int dsp_poll(vfs_file_t *file)
{
	oss_file_t *f = file->priv;
	int bits = 0;
	for (int d = 0; d < 2; d++) {
		oss_stream_t *st = &f->st[d];
		uint64_t waiting, room;
		if (!st->s) continue;
		if (st->s->state == SND_ST_DISCONNECTED) { bits |= SND_POLL_ERR; continue; }
		if (!st->ready) { bits |= d == SND_PLAYBACK ? SND_POLL_OUT : 0; continue; }
		stream_look(f, st, &waiting, &room);
		if ((d == SND_PLAYBACK ? room : waiting) >= st->frag) bits |= d == SND_PLAYBACK ? SND_POLL_OUT : SND_POLL_IN;
	}
	return bits;
}

static wait_queue_t *dsp_poll_src(vfs_file_t *file) { return &((oss_file_t *)file->priv)->polled; }

/* ---- open and close ---- */

static void tells(snd_sub_t *s, wait_queue_t *q)
{
	uint64_t fl = spin_lock_irq(&snd_lock);
	s->also = q;
	spin_unlock_irq(&snd_lock, fl);
}

static void file_free(oss_file_t *f)
{
	for (int d = 0; d < 2; d++)
		if (f->st[d].s) { tells(f->st[d].s, NULL); snd_sub_close(f->st[d].s); }
	kfree(f->in);
	kfree(f->out);
	kfree(f);
}

static int dsp_open(vfs_inode_t *in, vfs_file_t *file, int flags)
{
	int mode = flags & 3, want[2] = { mode != O_RDONLY, mode != O_WRONLY };
	oss_file_t *f = kmalloc(sizeof *f);
	if (!f) return -ENOMEM;
	f->in = kmalloc(CHUNK + sizeof f->st[0].part);
	f->out = kmalloc(CHUNK * 4);
	wait_queue_init(&f->polled);
	f->channels = 1;                             /* as the interface starts: 8 kHz, mono, 8 bits */
	f->rate = 8000;
	for (int i = 0; i < NFORMATS; i++) if (oss_formats[i].fmt == SND_FMT_U8) f->fmt = i;
	mutex_lock(&snd_reg_lock);
	snd_card_t *c = snd_card_at((device_minor((uint32_t)in->rdev)) / 16);
	int r = !f->in || !f->out ? -ENOMEM : c && c->pcms ? snd_card_get(c) : -ENODEV;
	mutex_unlock(&snd_reg_lock);
	if (r) { file_free(f); return r; }
	f->pcm = c->pcms;
	if (mode == O_RDWR) want[!f->pcm->nsubs[SND_PLAYBACK] ? 0 : 1] &= f->pcm->nsubs[!f->pcm->nsubs[SND_PLAYBACK] ? 0 : 1];
	for (int d = 0; d < 2 && !r; d++)
		if (want[d]) r = f->pcm->nsubs[d] ? snd_sub_open(f->pcm, d, O_NONBLOCK, &f->st[d].s) : -ENODEV;
	snd_card_put(c);
	if (r) { file_free(f); return r; }
	for (int d = 0; d < 2; d++)
		if (f->st[d].s) tells(f->st[d].s, &f->polled);
	file->priv = f;
	return 0;
}

static int dsp_close(vfs_file_t *file)
{
	oss_file_t *f = file->priv;
	mutex_lock(&f->lock);
	dsp_sync(f, 0);
	mutex_unlock(&f->lock);
	file_free(f);
	return 0;
}

static vfs_fops_t dsp_fops = {
	.open = dsp_open, .close = dsp_close, .read = dsp_read, .write = dsp_write, .ioctl = dsp_ioctl,
	.poll = dsp_poll, .poll_src = dsp_poll_src,
};

/* ---- the nodes ---- */

static void oss_node_release(device_t *d) { kfree(d); }

/* /dev/NAME, NAME1... of card c, a device of class sound like the ALSA ones; minor on the first card */
device_t *snd_oss_node(snd_card_t *c, const char *name, int minor, vfs_fops_t *fops)
{
	device_t *d = kmalloc(sizeof *d);
	if (!d) return NULL;
	device_init(d);
	ksnprintf(d->name, sizeof d->name, c->number ? "%s%d" : "%s", name, c->number);
	d->parent = &c->dev;
	d->cls = "sound";
	d->devt = device_mkdev(OSS_MAJOR, (unsigned)(16 * c->number + minor));
	d->devt_valid = 1;
	d->devname = d->name;
	snd_node_owner(d);
	d->fops = fops;
	d->release = oss_node_release;
	if (device_add(d) == 0) return d;
	device_put(d);
	return NULL;
}

void snd_oss_register(snd_card_t *c)
{
	if (c->pcms) c->oss[0] = snd_oss_node(c, "dsp", OSS_DSP(0), &dsp_fops);
	c->oss[1] = snd_oss_node(c, "mixer", 0, &snd_mixer_fops);
}

void snd_oss_gone(snd_card_t *c)
{
	for (int i = 0; i < 2; i++) {
		if (!c->oss[i]) continue;
		device_del(c->oss[i]);
		device_put(c->oss[i]);
		c->oss[i] = NULL;
	}
}
