/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * A sound card made of arithmetic. Device 0 reads and writes the ring by itself, a
 * little ahead of what is heard, and interrupts at the end of each period, as HD Audio
 * does. Device 1 is fed by its driver every millisecond, as USB audio is. Both keep
 * what they played; what they record is a count of frames, so nothing can be lost or
 * come twice unseen. The driver half is written as a real one would be.
 */
#include "world.h"
#include "card.h"
#include "../../drivers/sound/snd.h"

#define NSEC       1000000000ull
#define NEVER      (~0ull)
#define FIFO       16                    /* frames read ahead of what is heard */
#define LOG_BYTES  (64u << 20)
#define TICK_NS    1000000ull            /* device 1: a packet a millisecond */
#define ON_WAY     6                     /* so many of them on their way */

typedef struct {
	snd_sub_t *sub;
	int       dev, dir, running;
	uint64_t  from, before;          /* running since; frames before that */
	uint64_t  done;                  /* frames moved between ring and hardware */
	uint64_t  next;                  /* the next interrupt, or packet */
	uint64_t  part;                  /* device 1: thousandths of a frame carried over */
	uint32_t  count;                 /* recorded so far: the next frame's number */
	uint32_t  way[ON_WAY], inway;    /* device 1: the packets on their way */
	uint8_t  *log;
	size_t    logged;
} hw_t;

static hw_t hw[2][2];
static snd_card_t *card;
static uint32_t late;
static uint64_t more_ns;
static int levels[3][2] = { { 60, 60 }, { 1, 1 }, { 40, 40 } };

static hw_t *hw_of(const snd_sub_t *s) { return &hw[s->pcm->device][s->dir]; }

/* ---- what is played, what is recorded ---- */

static void log_add(hw_t *h, const uint8_t *data, size_t n)
{
	if (h->logged + n > LOG_BYTES) return;
	if (data) memcpy(h->log + h->logged, data, n);
	else memset(h->log + h->logged, 0, n);
	h->logged += n;
}

static void frame_made(hw_t *h, uint8_t *to)
{
	uint32_t v = ++h->count;
	memset(to, 0, h->sub->frame_bytes);
	memcpy(to, &v, h->sub->frame_bytes < 4 ? h->sub->frame_bytes : 4);
}

size_t card_played(int dev, const uint8_t **data)
{
	*data = hw[dev][SND_PLAYBACK].log;
	return hw[dev][SND_PLAYBACK].logged;
}
void card_forget(int dev) { hw[dev][SND_PLAYBACK].logged = 0; }
void card_quirks(uint32_t l, uint64_t m) { late = l; more_ns = m; }

/* ---- device 0: the ring is the hardware's own ---- */

static uint64_t heard(const hw_t *h, uint64_t at)
{
	return h->before + (h->running && at > h->from ? (uint64_t)((unsigned __int128)(at - h->from) * h->sub->rate / NSEC) : 0);
}

static void dma(hw_t *h, uint64_t upto)
{
	snd_sub_t *s = h->sub;
	for (; h->done < upto; h->done++) {
		uint8_t *at = s->area + (h->done % s->buffer) * s->frame_bytes;
		if (h->dir == SND_PLAYBACK) log_add(h, at, s->frame_bytes);
		else frame_made(h, at);
	}
}

static uint64_t period_end(const hw_t *h, uint64_t at)
{
	uint64_t frames = heard(h, at), end = (frames / h->sub->period + 1) * h->sub->period;
	return h->from + ((end - h->before) * NSEC + h->sub->rate - 1) / h->sub->rate + more_ns;
}

static uint32_t ring_pointer(snd_sub_t *s)
{
	hw_t *h = hw_of(s);
	uint64_t n = heard(h, mono_ns());
	dma(h, n + (h->dir == SND_PLAYBACK ? FIFO : 0));
	if (late && n % s->period < late && n >= late) n -= n % s->period + 1;     /* it shows the place just before the end */
	return (uint32_t)(n % s->buffer);
}

static int ring_trigger(snd_sub_t *s, int cmd)
{
	hw_t *h = hw_of(s);
	uint64_t at = mono_ns();
	if (cmd == SND_TRIG_START || cmd == SND_TRIG_RELEASE) {
		h->from = at;
		h->running = 1;
		h->next = period_end(h, at);
		if (h->dir == SND_PLAYBACK) dma(h, h->before + FIFO);
	} else {
		h->before = heard(h, at);
		dma(h, h->before);
		h->running = 0;
		h->next = NEVER;
	}
	return 0;
}

/* ---- device 1: the driver moves the frames ---- */

static void packet_make(hw_t *h)
{
	snd_sub_t *s = h->sub;
	static uint8_t buf[1024 * 32];
	h->part += s->rate;
	uint32_t n = (uint32_t)(h->part / 1000);
	h->part %= 1000;
	if (h->dir == SND_PLAYBACK) {
		uint64_t ready = snd_sub_ready(s);
		uint32_t real = ready < n ? (uint32_t)ready : n;
		snd_sub_take(s, buf, real);
		log_add(h, buf, (size_t)real * s->frame_bytes);
		n = real;
	} else {
		for (uint32_t i = 0; i < n; i++) frame_made(h, buf + (size_t)i * s->frame_bytes);
		snd_sub_give(s, buf, n);
	}
	h->way[h->inway++] = n;
	if (h->dir == SND_PLAYBACK) s->delay += n;
}

static void packet_done(hw_t *h)
{
	snd_sub_t *s = h->sub;
	uint64_t fl = spin_lock_irq(&snd_lock);
	uint32_t n = h->way[0];
	int dry = 0;
	memmove(h->way, h->way + 1, sizeof h->way - sizeof h->way[0]);
	h->inway--;
	if (h->dir == SND_PLAYBACK) s->delay -= n;
	if (h->running) packet_make(h);
	dry = h->running && h->dir == SND_PLAYBACK && s->delay <= 0 && s->state != SND_ST_DRAINING;
	h->next = h->running || h->inway ? h->next + TICK_NS : NEVER;
	spin_unlock_irq(&snd_lock, fl);
	snd_pcm_period(s);
	if (dry) snd_pcm_lost(s);
}

static int packet_trigger(snd_sub_t *s, int cmd)
{
	hw_t *h = hw_of(s);
	h->running = cmd == SND_TRIG_START || cmd == SND_TRIG_RELEASE;
	if (!h->running) return 0;                   /* what is on its way arrives */
	while (h->inway < ON_WAY) packet_make(h);
	h->next = mono_ns() + TICK_NS;
	return 0;
}

/* ---- both ---- */

static int hw_open(snd_sub_t *s)
{
	static const snd_conf_t conf = {
		.formats = SND_FMTBIT(SND_FMT_S16_LE) | SND_FMTBIT(SND_FMT_S32_LE), .ch_min = 2, .ch_max = 4, .rate_min = 8000, .rate_max = 192000,
	};
	hw_t *h = hw_of(s);
	h->sub = s;
	h->next = NEVER;
	s->hw = (snd_hw_t){
		.info = SND_INFO_MMAP | SND_INFO_MMAP_VALID | SND_INFO_INTERLEAVED | SND_INFO_BLOCK | SND_INFO_PAUSE | SND_INFO_SYNC_START,
		.confs = &conf, .nconfs = 1, .buffer_bytes_max = 1 << 20, .period_bytes_min = 128, .period_bytes_max = 1 << 19,
		.periods_min = 2, .periods_max = 64, .bytes_step = h->dev ? 0 : 4, .periods_integer = !h->dev,
		.period_us_min = h->dev ? 1000 : 0,
	};
	return 0;
}

static int hw_prepare(snd_sub_t *s)
{
	hw_t *h = hw_of(s);
	ksleep_ms(1);                                /* a codec, or a device on a bus, takes its time */
	uint64_t fl = spin_lock_irq(&snd_lock);
	h->running = 0;
	h->from = h->before = h->done = h->part = 0;
	h->inway = 0;
	h->next = NEVER;
	spin_unlock_irq(&snd_lock, fl);
	return 0;
}
static int  hw_params(snd_sub_t *s) { return s->area ? 0 : -EIO; }
static void hw_free(snd_sub_t *s) { hw_prepare(s); }
static void hw_close(snd_sub_t *s) { hw_of(s)->sub = NULL; }

static const snd_pcm_ops_t ring_ops = {
	.open = hw_open, .close = hw_close, .hw_params = hw_params, .hw_free = hw_free, .prepare = hw_prepare,
	.trigger = ring_trigger, .pointer = ring_pointer,
};
static const snd_pcm_ops_t packet_ops = {
	.open = hw_open, .close = hw_close, .hw_params = hw_params, .hw_free = hw_free, .prepare = hw_prepare, .trigger = packet_trigger,
};

uint64_t card_next(void)
{
	uint64_t at = NEVER;
	for (int i = 0; i < 4; i++) {
		hw_t *h = &hw[i / 2][i % 2];
		if (h->sub && h->next < at) at = h->next;
	}
	return at;
}

void card_fire(uint64_t at)
{
	for (int i = 0; i < 4; i++) {
		hw_t *h = &hw[i / 2][i % 2];
		if (!h->sub || h->next != at) continue;
		if (h->dev) { packet_done(h); continue; }
		h->next = period_end(h, mono_ns() > at + more_ns ? mono_ns() - more_ns : at);
		snd_pcm_period(h->sub);
	}
}

/* ---- controls ---- */

static int level_get(snd_elem_t *e, uint32_t idx, snd_elem_value_t *v)
{
	(void)idx;
	for (int i = 0; i < 2; i++) v->v.integer[i] = levels[e->priv][i];
	return 0;
}

static int level_put(snd_elem_t *e, uint32_t idx, const snd_elem_value_t *v)
{
	int moved = 0;
	(void)idx;
	for (int i = 0; i < 2; i++) {
		if (v->v.integer[i] < e->min || v->v.integer[i] > e->max) return -EINVAL;
		moved |= levels[e->priv][i] != v->v.integer[i];
		levels[e->priv][i] = (int)v->v.integer[i];
	}
	return moved;
}

static void controls(void)
{
	static const uint32_t scale[4] = { SND_TLV_DB_SCALE, 8, (uint32_t)-7400, 100 };
	static const struct { const char *name; int type, max; const uint32_t *tlv; } list[] = {
		{ "Master Playback Volume", SND_ELEM_INTEGER, 74, scale }, { "Master Playback Switch", SND_ELEM_BOOLEAN, 1, NULL },
		{ "Capture Volume", SND_ELEM_INTEGER, 74, scale },
	};
	for (int i = 0; i < 3; i++) {
		snd_elem_t e = { .type = (uint32_t)list[i].type, .values = 2, .count = 1, .max = list[i].max, .tlv = list[i].tlv, .priv = i,
		                 .access = SND_ACC_READ | SND_ACC_WRITE | (list[i].tlv ? SND_ACC_TLV_READ : 0), .get = level_get, .put = level_put };
		e.id.iface = SND_IFACE_MIXER;
		strcpy(e.id.name, list[i].name);
		snd_ctl_add(card, &e);
	}
}

/* ---- it comes and goes ---- */

void card_make(void)
{
	card = snd_card_new("Sim", "Simulated", NULL, NULL);
	strcpy(card->shortname, "Simulated Card");
	strcpy(card->longname, "Simulated Card made of arithmetic");
	for (int d = 0; d < 2; d++) {
		snd_pcm_t *p = snd_pcm_new(card, d, d ? "Packets" : "Ring", 1, 1, d ? &packet_ops : &ring_ops, NULL);
		p->ring_max = 1 << 20;
		for (int dir = 0; dir < 2; dir++) {
			hw[d][dir] = (hw_t){ .dev = d, .dir = dir, .next = NEVER, .log = malloc(LOG_BYTES) };
			snd_pcm_usual_chmaps(p, dir, 2);
		}
	}
	controls();
	if (snd_card_register(card)) { puts("the card does not register"); exit(2); }
}

void card_unplug(void)
{
	if (card) snd_card_gone(card);
	card = NULL;
}
