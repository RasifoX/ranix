/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * What a program and a sound device agree on. A program sends a set of
 * possibilities: masks of access types and formats, and an interval for each of
 * rate, channels, period and buffer in frames, bytes and microseconds. The
 * answer is the part of it the hardware can do, with everything that follows
 * from the relations between the parameters narrowed too (HW_REFINE), or one
 * value of each (HW_PARAMS).
 *
 * An interval's ends may be open: a period of 1024 frames at 48000 Hz is
 * (21333, 21334) microseconds, neither end reached. All relations have the form
 * k * X = Y * Z, so one function narrows each of the three by the other two,
 * and the whole set is gone over until nothing moves; from the second time on
 * only the relations one side of which did.
 */
#include <kernel/lib/string.h>
#include "snd.h"

typedef struct { uint32_t k; uint8_t x, y, z; } relation_t;

#define USEC 1000000u
static const relation_t relations[] = {
	{ 1,    SND_P_FRAME_BITS,   SND_P_SAMPLE_BITS, SND_P_CHANNELS },
	{ 8,    SND_P_PERIOD_BYTES, SND_P_PERIOD_SIZE, SND_P_FRAME_BITS },
	{ 8,    SND_P_BUFFER_BYTES, SND_P_BUFFER_SIZE, SND_P_FRAME_BITS },
	{ 1,    SND_P_BUFFER_SIZE,  SND_P_PERIOD_SIZE, SND_P_PERIODS },
	{ USEC, SND_P_PERIOD_SIZE,  SND_P_PERIOD_TIME, SND_P_RATE },
	{ USEC, SND_P_BUFFER_SIZE,  SND_P_BUFFER_TIME, SND_P_RATE },
};
#define NREL ((int)(sizeof relations / sizeof relations[0]))
#define ROUNDS_MAX 1000              /* each round narrows something; far more than any set needs */
#define IV_MAX 0xFFFFFFFFu

/* ---- formats ---- */

typedef struct { const char *name; uint8_t width, bits, zero[4]; } format_t;

/* zero: the bytes of silence, repeated through a sample; bits: in memory */
#define F(n, w, b, ...) { n, w, b, { __VA_ARGS__ } }
static const format_t formats[SND_FMT_COUNT] = {
	[0]  = F("S8", 8, 8, 0),                     [1]  = F("U8", 8, 8, 0x80),
	[2]  = F("S16_LE", 16, 16, 0),               [3]  = F("S16_BE", 16, 16, 0),
	[4]  = F("U16_LE", 16, 16, 0, 0x80),         [5]  = F("U16_BE", 16, 16, 0x80, 0),
	[6]  = F("S24_LE", 24, 32, 0),               [7]  = F("S24_BE", 24, 32, 0),
	[8]  = F("U24_LE", 24, 32, 0, 0, 0x80, 0),   [9]  = F("U24_BE", 24, 32, 0, 0x80, 0, 0),
	[10] = F("S32_LE", 32, 32, 0),               [11] = F("S32_BE", 32, 32, 0),
	[12] = F("U32_LE", 32, 32, 0, 0, 0, 0x80),   [13] = F("U32_BE", 32, 32, 0x80, 0, 0, 0),
	[14] = F("FLOAT_LE", 32, 32, 0),             [15] = F("FLOAT_BE", 32, 32, 0),
	[16] = F("FLOAT64_LE", 64, 64, 0),           [17] = F("FLOAT64_BE", 64, 64, 0),
	[18] = F("IEC958_SUBFRAME_LE", 32, 32, 0),   [19] = F("IEC958_SUBFRAME_BE", 32, 32, 0),
	[20] = F("MU_LAW", 8, 8, 0x7f),              [21] = F("A_LAW", 8, 8, 0x55),
	[32] = F("S24_3LE", 24, 24, 0),              [33] = F("S24_3BE", 24, 24, 0),
	[36] = F("S20_3LE", 20, 24, 0),              [40] = F("S18_3LE", 18, 24, 0),
	[48] = F("DSD_U8", 8, 8, 0x69),              [49] = F("DSD_U16_LE", 16, 16, 0x69, 0x69),
	[50] = F("DSD_U32_LE", 32, 32, 0x69, 0x69, 0x69, 0x69),
	[52] = F("DSD_U32_BE", 32, 32, 0x69, 0x69, 0x69, 0x69),
};

int snd_format_bits(int fmt)  { return fmt >= 0 && fmt < SND_FMT_COUNT ? formats[fmt].bits : 0; }
int snd_format_width(int fmt) { return fmt >= 0 && fmt < SND_FMT_COUNT ? formats[fmt].width : 0; }

const char *snd_format_name(int fmt)
{
	return fmt >= 0 && fmt < SND_FMT_COUNT && formats[fmt].name ? formats[fmt].name : "UNKNOWN";
}

const char *snd_access_name(int access)
{
	static const char *const names[] = {
		"MMAP_INTERLEAVED", "MMAP_NONINTERLEAVED", "MMAP_COMPLEX", "RW_INTERLEAVED", "RW_NONINTERLEAVED",
	};
	return access >= 0 && access < (int)(sizeof names / sizeof names[0]) ? names[access] : "UNKNOWN";
}

void snd_format_silence(int fmt, uint8_t *to, size_t bytes)
{
	const uint8_t *z = formats[fmt].zero;
	int same = z[0] == z[1] && z[1] == z[2] && z[2] == z[3];
	if (same || formats[fmt].bits == 8) {
		memset(to, z[0], bytes);
		return;
	}
	uint32_t n = formats[fmt].bits / 8u;
	for (size_t i = 0; i < bytes; i++) to[i] = z[i % n];
}

/* ---- intervals ---- */

static uint32_t clamp32(uint64_t v) { return v > IV_MAX ? IV_MAX : (uint32_t)v; }

static int iv_single(const snd_interval_t *i)
{
	return i->min == i->max || (i->min + 1 == i->max && (i->flags & (SND_IV_OPENMIN | SND_IV_OPENMAX)));
}

/* i narrowed to what is in v too: 1 when that changed it, -EINVAL when nothing is left */
static int iv_cut(snd_interval_t *i, const snd_interval_t *v)
{
	int moved = 0;
	if (i->flags & SND_IV_EMPTY) return -EINVAL;
	if (v->min > i->min || (v->min == i->min && (v->flags & ~i->flags & SND_IV_OPENMIN))) {
		i->min = v->min;
		i->flags = (i->flags & ~SND_IV_OPENMIN) | (v->flags & SND_IV_OPENMIN);
		moved = 1;
	}
	if (v->max < i->max || (v->max == i->max && (v->flags & ~i->flags & SND_IV_OPENMAX))) {
		i->max = v->max;
		i->flags = (i->flags & ~SND_IV_OPENMAX) | (v->flags & SND_IV_OPENMAX);
		moved = 1;
	}
	if (v->flags & ~i->flags & SND_IV_INTEGER) {
		i->flags |= SND_IV_INTEGER;
		moved = 1;
	}
	if (i->flags & SND_IV_INTEGER) {         /* an open end is then the next whole number */
		if (i->flags & SND_IV_OPENMIN) i->min++;
		if (i->flags & SND_IV_OPENMAX) i->max--;
		i->flags &= ~(SND_IV_OPENMIN | SND_IV_OPENMAX);
	} else if (!(i->flags & (SND_IV_OPENMIN | SND_IV_OPENMAX)) && i->min == i->max) {
		i->flags |= SND_IV_INTEGER;
	}
	if (i->min > i->max || (i->min == i->max && (i->flags & (SND_IV_OPENMIN | SND_IV_OPENMAX)))) {
		i->flags |= SND_IV_EMPTY;
		return -EINVAL;
	}
	return moved;
}

/* lo = a / b rounded down, hi = c / d rounded up, open where they are not exact */
static snd_interval_t iv_make(uint64_t a, uint64_t b, int open_lo, uint64_t c, uint64_t d, int open_hi)
{
	snd_interval_t v = { 0, IV_MAX, 0 };
	if (b) {
		v.min = clamp32(a / b);
		if (a / b < IV_MAX && (open_lo || a % b)) v.flags |= SND_IV_OPENMIN;
	}
	if (d && c / d < IV_MAX) {
		v.max = (uint32_t)(c / d) + (c % d ? 1 : 0);
		if (open_hi || c % d) v.flags |= SND_IV_OPENMAX;
	}
	return v;
}

static int is_open(const snd_interval_t *i, uint32_t end) { return (i->flags & end) != 0; }

/* r says how narrowing parameter which went: it joins the set when it moved */
static int note(uint32_t *moved, int which, int r)
{
	if (r > 0) *moved |= 1u << which;
	return r < 0 ? r : 0;
}

/* The three of k * X = Y * Z, each narrowed by the other two if one of them moved */
static int relation_cut(snd_interval_t *iv, const relation_t *r, uint32_t now, uint32_t *moved)
{
	snd_interval_t *x = &iv[r->x - SND_P_SAMPLE_BITS], *y = &iv[r->y - SND_P_SAMPLE_BITS];
	snd_interval_t *z = &iv[r->z - SND_P_SAMPLE_BITS];
	uint64_t k = r->k;
	if ((now | *moved) & (1u << r->y | 1u << r->z)) {
		snd_interval_t v = iv_make((uint64_t)y->min * z->min, k, is_open(y, SND_IV_OPENMIN) || is_open(z, SND_IV_OPENMIN),
		                           (uint64_t)y->max * z->max, k, is_open(y, SND_IV_OPENMAX) || is_open(z, SND_IV_OPENMAX));
		if (y->max == IV_MAX || z->max == IV_MAX) {     /* no upper end known: none follows */
			v.max = IV_MAX;
			v.flags &= ~SND_IV_OPENMAX;
		}
		if (note(moved, r->x, iv_cut(x, &v))) return -EINVAL;
	}
	for (int side = 0; side < 2; side++) {
		snd_interval_t *t = side ? z : y, *o = side ? y : z;
		if (!((now | *moved) & (1u << r->x | 1u << (side ? r->y : r->z)))) continue;
		snd_interval_t v = iv_make(k * x->min, o->max, is_open(x, SND_IV_OPENMIN) || is_open(o, SND_IV_OPENMAX),
		                           k * x->max, o->min, is_open(x, SND_IV_OPENMAX) || is_open(o, SND_IV_OPENMIN));
		if (o->max == IV_MAX) { v.min = 0; v.flags &= ~SND_IV_OPENMIN; }
		if (x->max == IV_MAX) { v.max = IV_MAX; v.flags &= ~SND_IV_OPENMAX; }
		if (note(moved, side ? r->z : r->y, iv_cut(t, &v))) return -EINVAL;
	}
	return 0;
}

static int iv_range(snd_interval_t *i, uint32_t min, uint32_t max, uint32_t flags)
{
	snd_interval_t v = { min, max, flags };
	return iv_cut(i, &v);
}

/* multiples of step only */
static int iv_step(snd_interval_t *i, uint32_t step)
{
	uint32_t lo = i->min, hi = i->max;
	if (lo % step) lo = clamp32((uint64_t)lo - lo % step + step);
	else if (i->flags & SND_IV_OPENMIN) lo = clamp32((uint64_t)lo + step);
	if (hi % step) hi -= hi % step;
	else if ((i->flags & SND_IV_OPENMAX) && hi) hi -= step;
	return iv_range(i, lo, hi, 0);
}

/* ---- masks ---- */

static int mask_cut(snd_mask_t *m, uint64_t low)
{
	uint32_t was0 = m->bits[0], was1 = m->bits[1], high = 0;
	m->bits[0] &= (uint32_t)low;
	m->bits[1] &= (uint32_t)(low >> 32);
	for (int i = 2; i < 8; i++) { high |= m->bits[i]; m->bits[i] = 0; }
	if (!m->bits[0] && !m->bits[1]) return -EINVAL;
	return was0 != m->bits[0] || was1 != m->bits[1] || high;
}

static uint64_t mask_low(const snd_mask_t *m) { return m->bits[0] | (uint64_t)m->bits[1] << 32; }

/* ---- what the hardware can do ---- */

/* The rates of c inside i: the least and the greatest; 0 when there is none */
static int conf_rates(const snd_conf_t *c, const snd_interval_t *i, uint32_t *lo, uint32_t *hi)
{
	uint32_t min = i->min + ((i->flags & SND_IV_OPENMIN) ? 1 : 0), max = i->max - ((i->flags & SND_IV_OPENMAX) ? 1 : 0);
	if (!c->rates) {
		*lo = min > c->rate_min ? min : c->rate_min;
		*hi = max < c->rate_max ? max : c->rate_max;
		return *lo <= *hi;
	}
	int any = 0;
	for (int k = 0; k < c->nrates; k++) {
		uint32_t r = c->rates[k];
		if (r < min || r > max) continue;
		if (!any || r < *lo) *lo = r;
		if (!any || r > *hi) *hi = r;
		any = 1;
	}
	return any;
}

/* Formats, channels and rate, by every configuration still possible */
static int confs_cut(const snd_hw_t *hw, snd_hw_params_t *p, uint32_t now, uint32_t *moved)
{
	snd_interval_t *ch = &p->intervals[SND_P_CHANNELS - SND_P_SAMPLE_BITS];
	snd_interval_t *rate = &p->intervals[SND_P_RATE - SND_P_SAMPLE_BITS];
	uint64_t have = mask_low(&p->masks[SND_P_FORMAT]), fmts = 0;
	uint32_t c0 = IV_MAX, c1 = 0, r0 = IV_MAX, r1 = 0;
	if (!(now & (1u << SND_P_FORMAT | 1u << SND_P_CHANNELS | 1u << SND_P_RATE))) return 0;
	for (int i = 0; i < hw->nconfs; i++) {
		const snd_conf_t *c = &hw->confs[i];
		uint32_t a = ch->min > c->ch_min ? ch->min : c->ch_min, b = ch->max < c->ch_max ? ch->max : c->ch_max;
		uint32_t lo, hi;
		if (!(have & c->formats) || a > b || !conf_rates(c, rate, &lo, &hi)) continue;
		fmts |= c->formats;
		if (a < c0) c0 = a;
		if (b > c1) c1 = b;
		if (lo < r0) r0 = lo;
		if (hi > r1) r1 = hi;
	}
	if (!fmts) return -EINVAL;
	if (note(moved, SND_P_FORMAT, mask_cut(&p->masks[SND_P_FORMAT], fmts))) return -EINVAL;
	if (note(moved, SND_P_CHANNELS, iv_range(ch, c0, c1, SND_IV_INTEGER))) return -EINVAL;
	return note(moved, SND_P_RATE, iv_range(rate, r0, r1, 0));
}

/* A format has one sample size: each limits the other */
static int sample_bits_cut(snd_hw_params_t *p, uint32_t now, uint32_t *moved)
{
	snd_interval_t *bits = &p->intervals[0];
	uint64_t have = mask_low(&p->masks[SND_P_FORMAT]), ok = 0;
	uint32_t lo = IV_MAX, hi = 0;
	if (!((now | *moved) & (1u << SND_P_FORMAT | 1u << SND_P_SAMPLE_BITS))) return 0;
	for (int f = 0; f < SND_FMT_COUNT; f++) {
		uint32_t b = (uint32_t)snd_format_bits(f);
		if (!(have & SND_FMTBIT(f)) || !b || b < bits->min || b > bits->max) continue;
		ok |= SND_FMTBIT(f);
		if (b < lo) lo = b;
		if (b > hi) hi = b;
	}
	if (!ok || note(moved, SND_P_FORMAT, mask_cut(&p->masks[SND_P_FORMAT], ok))) return -EINVAL;
	return note(moved, SND_P_SAMPLE_BITS, iv_range(bits, lo, hi, SND_IV_INTEGER));
}

/* The limits that depend on nothing else; once is enough, the rest only narrows */
static int fixed_cut(const snd_hw_t *hw, snd_hw_params_t *p, uint32_t *moved)
{
	const struct { int which; uint32_t min, max, flags; } limits[] = {
		{ SND_P_FRAME_BITS,   0, IV_MAX, SND_IV_INTEGER },
		{ SND_P_PERIOD_TIME,  hw->period_us_min, IV_MAX, 0 },
		{ SND_P_PERIOD_SIZE,  0, IV_MAX, SND_IV_INTEGER },
		{ SND_P_PERIOD_BYTES, hw->period_bytes_min, hw->period_bytes_max, 0 },
		{ SND_P_PERIODS,      hw->periods_min, hw->periods_max, hw->periods_integer ? SND_IV_INTEGER : 0 },
		{ SND_P_BUFFER_TIME,  0, hw->buffer_us_max ? hw->buffer_us_max : IV_MAX, 0 },
		{ SND_P_BUFFER_SIZE,  0, IV_MAX, SND_IV_INTEGER },
		{ SND_P_BUFFER_BYTES, hw->period_bytes_min, hw->buffer_bytes_max, SND_IV_INTEGER },
		{ SND_P_TICK_TIME,    0, IV_MAX, 0 },
	};
	uint64_t access = 0;
	if (hw->info & SND_INFO_INTERLEAVED) access |= 1u << SND_ACCESS_RW_I;
	if ((hw->info & SND_INFO_INTERLEAVED) && (hw->info & SND_INFO_MMAP)) access |= 1u << SND_ACCESS_MMAP_I;
	if ((p->rmask & 1u << SND_P_ACCESS) && note(moved, SND_P_ACCESS, mask_cut(&p->masks[SND_P_ACCESS], access))) return -EINVAL;
	if ((p->rmask & 1u << SND_P_SUBFORMAT) && note(moved, SND_P_SUBFORMAT, mask_cut(&p->masks[SND_P_SUBFORMAT], 1))) return -EINVAL;
	for (unsigned i = 0; i < sizeof limits / sizeof limits[0]; i++) {
		int w = limits[i].which;
		if (!(p->rmask & 1u << w)) continue;
		if (note(moved, w, iv_range(&p->intervals[w - SND_P_SAMPLE_BITS], limits[i].min, limits[i].max, limits[i].flags))) return -EINVAL;
	}
	return 0;
}

static int round_cut(const snd_hw_t *hw, snd_hw_params_t *p, uint32_t now, uint32_t *moved)
{
	static const uint8_t in_bytes[] = { SND_P_PERIOD_BYTES, SND_P_BUFFER_BYTES };
	if (confs_cut(hw, p, now, moved) || sample_bits_cut(p, now, moved)) return -EINVAL;
	for (int i = 0; i < NREL; i++)
		if (relation_cut(p->intervals, &relations[i], now, moved)) return -EINVAL;
	for (int i = 0; i < 2 && hw->bytes_step; i++)
		if (((now | *moved) & 1u << in_bytes[i]) &&
		    note(moved, in_bytes[i], iv_step(&p->intervals[in_bytes[i] - SND_P_SAMPLE_BITS], hw->bytes_step))) return -EINVAL;
	return 0;
}

/* p narrowed to what is possible, starting from the parameters in rmask. What
 * moved joins cmask. */
static int narrow(const snd_hw_t *hw, snd_hw_params_t *p)
{
	uint32_t now = p->rmask, moved = 0;
	if (fixed_cut(hw, p, &moved)) return -EINVAL;
	p->cmask |= moved;
	for (int i = 0; i < ROUNDS_MAX && now; i++) {
		moved = 0;
		if (round_cut(hw, p, now, &moved)) return -EINVAL;
		p->cmask |= moved;
		now = moved;
	}
	return 0;
}

/* What follows once a parameter has one value left */
static void fill_results(const snd_hw_t *hw, snd_hw_params_t *p)
{
	const snd_interval_t *bits = &p->intervals[0], *rate = &p->intervals[SND_P_RATE - SND_P_SAMPLE_BITS];
	p->msbits = 0;
	p->rate_num = p->rate_den = 0;
	if (iv_single(bits)) p->msbits = bits->min == 32 && hw->msbits32 ? hw->msbits32 : bits->min;
	if (iv_single(rate)) { p->rate_num = rate->min; p->rate_den = 1; }
	p->fifo_size = hw->fifo_size;
	p->info = hw->info;
}

int snd_params_refine(snd_sub_t *s, snd_hw_params_t *p)
{
	p->cmask = 0;
	p->rmask = ~0u;                          /* what a program says it touched is not relied on */
	int r = narrow(&s->hw, p);
	if (r) return r;
	p->rmask = 0;
	fill_results(&s->hw, p);
	return 0;
}

/* One value left of an interval: its least, or its greatest. 1 when there were more. */
static int iv_pick(snd_interval_t *i, int last)
{
	if (iv_single(i)) return 0;
	if (last) {
		int open = is_open(i, SND_IV_OPENMAX), was = is_open(i, SND_IV_OPENMIN);
		uint32_t min = i->min;
		i->min = i->max - (open ? 1 : 0);
		i->flags &= ~SND_IV_OPENMIN;
		if (was && i->min <= min) i->flags |= SND_IV_OPENMIN;
	} else {
		int open = is_open(i, SND_IV_OPENMIN), was = is_open(i, SND_IV_OPENMAX);
		uint32_t max = i->max;
		i->max = i->min + (open ? 1 : 0);
		i->flags &= ~SND_IV_OPENMAX;
		if (was && i->max >= max) i->flags |= SND_IV_OPENMAX;
	}
	return 1;
}

static int mask_pick(snd_mask_t *m)
{
	uint64_t v = mask_low(m), one = v & (~v + 1);    /* the lowest bit */
	m->bits[0] = (uint32_t)one;
	m->bits[1] = (uint32_t)(one >> 32);
	return one != v;
}

/* One value of each: the first format, the fewest channels, the lowest rate, the
 * shortest period and the largest buffer of what is possible, in this order.
 * Programs that care have left only their own choice. */
int snd_params_choose(snd_sub_t *s, snd_hw_params_t *p)
{
	static const struct { uint8_t which, last; } order[] = {
		{ SND_P_ACCESS, 0 }, { SND_P_FORMAT, 0 }, { SND_P_SUBFORMAT, 0 }, { SND_P_CHANNELS, 0 }, { SND_P_RATE, 0 },
		{ SND_P_PERIOD_TIME, 0 }, { SND_P_BUFFER_SIZE, 1 }, { SND_P_TICK_TIME, 0 },
	};
	p->cmask = 0;
	p->rmask = ~0u;
	int r = narrow(&s->hw, p);
	for (unsigned i = 0; i < sizeof order / sizeof order[0] && r == 0; i++) {
		int w = order[i].which;
		snd_interval_t *v = &p->intervals[w < SND_P_MASKS ? 0 : w - SND_P_SAMPLE_BITS];
		if (!(w < SND_P_MASKS ? mask_pick(&p->masks[w]) : iv_pick(v, order[i].last))) continue;
		p->rmask = 1u << w;
		p->cmask |= p->rmask;
		r = narrow(&s->hw, p);
	}
	if (r) return r;
	p->rmask = 0;
	fill_results(&s->hw, p);
	return 0;
}
