/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * A High Definition Audio codec: a graph of widgets, which the board's maker
 * wired to jacks, speakers and microphones and described in each pin's
 * configuration. From that the driver works out what there is to listen to and
 * to record from, and the way from each to a converter:
 *
 *   - the connected line outputs, or without them the speakers, or without
 *     those the headphones, are the main outputs; several line outputs are the
 *     channel pairs of one surround set, in the order the board gives them;
 *   - each output gets a converter of its own while there are some, so its
 *     volume is its own; after that they share;
 *   - for recording, the converters that hear the most inputs, as many as have
 *     ways of their own: what one listens to never changes with another.
 *
 * No table of machines: what a board says about itself is what is used.
 */
#include <kernel/hal.h>
#include <kernel/kprintf.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include <kernel/time.h>
#include "hda.h"

hda_widget_t *hda_widget(hda_codec_t *c, int nid)
{
	return nid >= c->first && nid < c->first + c->count ? &c->w[nid - c->first] : NULL;
}

/* ---- reading it ---- */

static void read_conns(hda_codec_t *c, int nid, hda_widget_t *w)
{
	uint32_t len = hda_param(c, nid, P_CONN_LEN);
	int n = len & 0x7F, wide = len >> 7 & 1, per = wide ? 2 : 4, last = 0;
	if (len == HDA_NO_ANSWER) return;
	for (int i = 0; i < n; i += per) {
		uint32_t r = hda_verb(c, nid, V_GET_CONN, (uint32_t)i);
		for (int j = 0; j < per && i + j < n; j++) {
			int e = wide ? r >> (16 * j) & 0xFFFF : r >> (8 * j) & 0xFF, top = wide ? 0x8000 : 0x80;
			int to = e & (top - 1), from = e & top && w->nconn ? last + 1 : to;   /* a range from the one before */
			for (int k = from; k <= to && w->nconn < HDA_CONNS; k++)
				if (k < 256) w->conn[w->nconn++] = (uint8_t)k;
			last = to;
		}
	}
	if (w->nconn > 1 && w->type != W_MIX) {
		uint32_t s = hda_verb(c, nid, V_GET_CONN_SEL, 0);
		w->sel = s < (uint32_t)w->nconn ? (uint8_t)s : 0;
	}
}

static uint8_t read_amp(hda_codec_t *c, int nid, int out, int ch, int idx)
{
	uint32_t r = hda_verb16(c, nid, V4_GET_AMP, (out ? 0x8000u : 0) | (ch ? 0 : 0x2000u) | (uint32_t)idx);
	return r == HDA_NO_ANSWER ? 0 : (uint8_t)r;
}

static int in_amps(const hda_widget_t *w)
{
	return !(w->caps & WC_AMP_IN) ? 0 : w->type == W_PIN || !w->nconn ? 1 : w->nconn;
}

static void read_widget(hda_codec_t *c, int nid, hda_widget_t *w)
{
	w->caps = hda_param(c, nid, P_WCAPS);
	if (w->caps == HDA_NO_ANSWER) w->caps = (uint32_t)W_VENDOR << 20;
	w->type = w->caps >> 20 & 0xF;
	if (w->caps & WC_CONN) read_conns(c, nid, w);
	if (w->caps & WC_AMP_IN) w->amp[HDA_IN] = w->caps & WC_OWN_AMP ? hda_param(c, nid, P_AMP_IN) : 0;
	if (w->caps & WC_AMP_OUT) w->amp[HDA_OUT] = w->caps & WC_OWN_AMP ? hda_param(c, nid, P_AMP_OUT) : 0;
	for (int d = 0; d < 2; d++)
		if ((w->caps & (d ? WC_AMP_OUT : WC_AMP_IN)) && (!w->amp[d] || w->amp[d] == HDA_NO_ANSWER)) w->amp[d] = c->amp_caps[d];
	for (int ch = 0; ch < 2; ch++) {
		if (w->caps & WC_AMP_OUT) w->out[ch] = read_amp(c, nid, 1, ch, 0);
		for (int i = 0; i < in_amps(w); i++) w->in[i][ch] = read_amp(c, nid, 0, ch, i);
	}
	if (w->type != W_PIN) return;
	w->pin_caps = hda_param(c, nid, P_PIN_CAPS);
	w->cfg = hda_verb(c, nid, V_GET_CONFIG, 0);
	w->pin_ctl = (uint8_t)hda_verb(c, nid, V_GET_PIN_CTL, 0);
}

static void power_up(hda_codec_t *c, int nid)
{
	hda_verb(c, nid, V_SET_POWER, 0);
	uint64_t end = mono_ns() + 100000000ull;
	while ((hda_verb(c, nid, V_GET_POWER, 0) >> 4 & 0xF) != 0 && c->deaf < HDA_DEAF && mono_ns() < end) ksleep_ms(1);
}

static const struct { uint16_t id; const char *name; } makers[] = {
	{ 0x1002, "ATI" }, { 0x1013, "Cirrus Logic" }, { 0x1022, "AMD" }, { 0x1057, "Motorola" },
	{ 0x1095, "Silicon Image" }, { 0x10de, "Nvidia" }, { 0x10ec, "Realtek" }, { 0x1102, "Creative" },
	{ 0x1106, "VIA" }, { 0x111d, "IDT" }, { 0x11c1, "LSI" }, { 0x11d4, "Analog Devices" }, { 0x13f6, "C-Media" },
	{ 0x14f1, "Conexant" }, { 0x17e8, "Chrontel" }, { 0x1854, "LG" }, { 0x1af4, "QEMU" }, { 0x434d, "C-Media" },
	{ 0x8086, "Intel" }, { 0x8384, "SigmaTel" },
};

static void read_names(hda_codec_t *c)
{
	unsigned maker = c->vendor >> 16, id = c->vendor & 0xFFFF;
	ksnprintf(c->maker, sizeof c->maker, "Generic");
	for (size_t i = 0; i < sizeof makers / sizeof makers[0]; i++)
		if (makers[i].id == maker) ksnprintf(c->maker, sizeof c->maker, "%s", makers[i].name);
	if (maker == 0x10ec) ksnprintf(c->chip, sizeof c->chip, "ALC%x", id);      /* how Realtek numbers them */
	else if (maker == 0x14f1 && id >= 0x2000) ksnprintf(c->chip, sizeof c->chip, "CX%x", id);
	else ksnprintf(c->chip, sizeof c->chip, "Generic");
}

int hda_codec_read(hda_codec_t *c)
{
	c->vendor = hda_param(c, 0, P_VENDOR);
	if (!c->vendor || c->vendor == HDA_NO_ANSWER) return -1;
	c->revision = hda_param(c, 0, P_REVISION);
	read_names(c);
	uint32_t n = hda_param(c, 0, P_NODES);
	for (int i = n >> 16 & 0xFF, end = i + (n & 0xFF); i < end && !c->afg; i++)
		if ((hda_param(c, i, P_FN_TYPE) & 0xFF) == 1) c->afg = i;
	if (!c->afg) return -1;
	power_up(c, c->afg);
	c->subsys = hda_verb(c, c->afg, V_GET_SUBSYS, 0);
	if (!c->subsys || c->subsys == HDA_NO_ANSWER) c->subsys = c->vendor;
	c->pcm_caps = hda_param(c, c->afg, P_PCM);
	c->fmt_caps = hda_param(c, c->afg, P_FORMATS);
	c->amp_caps[HDA_IN] = hda_param(c, c->afg, P_AMP_IN);
	c->amp_caps[HDA_OUT] = hda_param(c, c->afg, P_AMP_OUT);
	c->power_caps = hda_param(c, c->afg, P_POWER);
	c->gpio_caps = hda_param(c, c->afg, P_GPIO);
	n = hda_param(c, c->afg, P_NODES);
	c->first = n >> 16 & 0xFF;
	c->count = n & 0xFF;
	if (n == HDA_NO_ANSWER || !c->count) return -1;
	c->w = kmalloc((size_t)c->count * sizeof *c->w);
	if (!c->w) return -1;
	for (int i = 0; i < c->count; i++) read_widget(c, c->first + i, &c->w[i]);
	return c->deaf >= HDA_DEAF ? -1 : 0;
}

/* ---- amplifiers and pins ---- */

uint32_t hda_amp_caps(hda_codec_t *c, hda_amp_t a)
{
	hda_widget_t *w = a.nid ? hda_widget(c, a.nid) : NULL;
	return w && w->caps & (a.dir == HDA_OUT ? WC_AMP_OUT : WC_AMP_IN) ? w->amp[a.dir] : 0;
}

static uint8_t *amp_at(hda_codec_t *c, hda_amp_t a, int ch)
{
	hda_widget_t *w = hda_widget(c, a.nid);
	return a.dir == HDA_OUT ? &w->out[ch] : &w->in[a.idx][ch];
}

int hda_amp_read(hda_codec_t *c, hda_amp_t a, int ch) { return *amp_at(c, a, ch); }

static void amp_send(hda_codec_t *c, hda_amp_t a, int ch, uint8_t val)
{
	hda_verb16(c, a.nid, V4_SET_AMP, (a.dir == HDA_OUT ? 0x8000u : 0x4000u) | (ch ? 0x1000u : 0x2000u) |
	           (uint32_t)a.idx << 8 | val);
}

void hda_amp_write(hda_codec_t *c, hda_amp_t a, int ch, int mask, int val)
{
	uint8_t *now = amp_at(c, a, ch), to = (uint8_t)((*now & ~mask) | (val & mask));
	if (to == *now) return;
	*now = to;
	amp_send(c, a, ch, to);
}

/* 0 dB and open, or silent */
static void amp_open(hda_codec_t *c, hda_amp_t a, int open)
{
	uint32_t caps = hda_amp_caps(c, a);
	int val = (int)AMP_OFFSET(caps) | (!open && AMP_CAN_MUTE(caps) ? AMP_MUTED : 0);
	if (!open && !AMP_CAN_MUTE(caps)) val = 0;
	for (int ch = 0; caps && ch < 2; ch++) hda_amp_write(c, a, ch, 0xFF, val);
}

void hda_pin_write(hda_codec_t *c, int nid, int ctl)
{
	hda_widget_t *w = hda_widget(c, nid);
	if (w->pin_ctl == ctl) return;
	w->pin_ctl = (uint8_t)ctl;
	hda_verb(c, nid, V_SET_PIN_CTL, (uint32_t)ctl);
}

/* ---- ways through the graph ---- */

static int is_analog(const hda_widget_t *w) { return !(w->caps & WC_DIGITAL); }

/* From at to a widget the test says yes to, no longer than depth steps. The way is in p
 * from step n on. Only mixers and selectors lie between. */
static int way(hda_codec_t *c, int at, int n, int depth, int (*yes)(hda_codec_t *, int, void *), void *arg, hda_path_t *p)
{
	hda_widget_t *w = hda_widget(c, at);
	if (!w || n >= HDA_PATH) return 0;
	p->nid[n] = (uint8_t)at;
	if (n && yes(c, at, arg)) { p->n = (uint8_t)(n + 1); return n == depth; }
	if (n >= depth || (n && w->type != W_MIX && w->type != W_SEL)) return 0;
	if (n && c->taken[at >> 3] & 1u << (at & 7)) return 0;
	for (int i = 0; i < w->nconn; i++) {
		p->from[n] = (uint8_t)i;
		if (way(c, w->conn[i], n + 1, depth, yes, arg, p)) return 1;
	}
	return 0;
}

/* the shortest one */
static int find_way(hda_codec_t *c, int from, int (*yes)(hda_codec_t *, int, void *), void *arg, hda_path_t *p)
{
	for (int depth = 1; depth < HDA_PATH; depth++) {
		*p = (hda_path_t){ 0 };
		if (way(c, from, 0, depth, yes, arg, p)) return 1;
	}
	p->n = 0;
	return 0;
}

static int path_end(const hda_path_t *p) { return p->n ? p->nid[p->n - 1] : 0; }

static int dac_used(hda_codec_t *c, int nid)
{
	for (int i = 0; i < c->nouts; i++)
		if (path_end(&c->outs[i].path) == nid) return 1;
	return 0;
}

static int free_dac(hda_codec_t *c, int nid, void *arg)
{
	(void)arg;
	hda_widget_t *w = hda_widget(c, nid);
	return w->type == W_OUT && is_analog(w) && !dac_used(c, nid);
}

static int same_nid(hda_codec_t *c, int nid, void *arg) { (void)c; return nid == *(int *)arg; }

static int any_dac(hda_codec_t *c, int nid, void *arg)
{
	(void)arg;
	hda_widget_t *w = hda_widget(c, nid);
	return w->type == W_OUT && is_analog(w);
}

/* ---- the outputs ---- */

static int pin_used_for(const hda_widget_t *w, int dev)
{
	return w->type == W_PIN && is_analog(w) && CFG_PORT(w->cfg) != 1 && (int)CFG_DEV(w->cfg) == dev;
}

/* The connected outputs of one kind join the list in the board's order: by
 * association, then sequence. An association of 15 is "no order". */
static void collect_outs(hda_codec_t *c, int dev)
{
	hda_out_t *list = c->outs;
	int start = c->nouts;
	for (int i = 0; i < c->count && c->nouts < HDA_OUTS; i++) {
		hda_widget_t *w = &c->w[i];
		if (!pin_used_for(w, dev) || !(w->pin_caps & PC_OUT)) continue;
		uint32_t key = CFG_ASSOC(w->cfg) << 4 | CFG_SEQ(w->cfg);
		int at = c->nouts++;
		for (; at > start; at--) {
			hda_widget_t *b = hda_widget(c, list[at - 1].pin);
			if ((CFG_ASSOC(b->cfg) << 4 | CFG_SEQ(b->cfg)) <= key) break;
			list[at] = list[at - 1];
		}
		list[at] = (hda_out_t){ .pin = (uint8_t)(c->first + i), .kind = (uint8_t)dev };
	}
}

static void find_outs(hda_codec_t *c)
{
	static const uint8_t order[] = { DEV_LINE_OUT, DEV_SPEAKER, DEV_HP };
	for (int k = 0; k < 3; k++) {
		collect_outs(c, order[k]);
		if (!c->nmain) c->nmain = c->nouts;
	}
	int kept = 0, main_kept = 0;
	for (int i = 0; i < c->nouts; i++) {
		hda_out_t *o = &c->outs[i];
		int first = kept ? path_end(&c->outs[0].path) : 0;
		if (!find_way(c, o->pin, free_dac, NULL, &o->path)) {
			o->shared = 1;
			if (!(first && find_way(c, o->pin, same_nid, &first, &o->path)) &&
			    !find_way(c, o->pin, any_dac, NULL, &o->path)) continue;
		}
		c->outs[kept] = *o;
		if (i < c->nmain) main_kept++;
		if (kept++ != i) o->path.n = 0;          /* its converter counts once in dac_used */
	}
	c->nouts = kept;
	c->nmain = main_kept;
}

/* The converters in channel order. Only line outputs are a surround set; a
 * second pair of speakers (a woofer) plays the same as the first. */
static void pair_outs(hda_codec_t *c)
{
	hda_pcm_t *p = &c->pcm;
	for (int i = 0; i < c->nouts; i++) {
		hda_out_t *o = &c->outs[i];
		if (o->shared) continue;
		uint8_t dac = (uint8_t)path_end(&o->path);
		if (p->ndac && !(o->kind == DEV_LINE_OUT && i < c->nmain)) p->also[p->nalso++] = dac;
		else if (p->ndac < HDA_PAIRS) { o->pair = (uint8_t)p->ndac; p->dac[p->ndac++] = dac; }
	}
}

/* ---- the inputs ---- */

/* How many inputs a capture converter hears; the ways go to place a */
static int hears(hda_codec_t *c, int adc, int a)
{
	hda_widget_t *w = hda_widget(c, adc);
	int n = 0;
	if (w->type != W_IN || !is_analog(w)) return 0;
	for (int k = 0; k < c->nins; k++) {
		int pin = c->ins[k].pin;
		n += find_way(c, adc, same_nid, &pin, &c->ins[k].path[a]);
	}
	return n;
}

static void find_ins(hda_codec_t *c)
{
	static const uint8_t order[] = { DEV_MIC, DEV_LINE_IN, DEV_CD, DEV_AUX };
	hda_pcm_t *p = &c->pcm;
	for (int k = 0; k < 4; k++)
		for (int i = 0; i < c->count && c->nins < HDA_INS; i++) {
			hda_widget_t *w = &c->w[i];
			if (!pin_used_for(w, order[k]) || !(w->pin_caps & PC_IN)) continue;
			c->ins[c->nins++] = (hda_in_t){ .pin = (uint8_t)(c->first + i), .kind = order[k],
			                                .inside = order[k] == DEV_MIC && (CFG_PORT(w->cfg) == 2 || (CFG_LOC(w->cfg) & 0x30) == 0x10) };
		}
	int best = 0;
	for (int i = 0; i < c->count; i++) {
		int n = hears(c, c->first + i, 0);
		if (n > best) best = n;
	}
	for (int i = 0; best && i < c->count && p->nadc < HDA_PAIRS; i++) {
		if (hears(c, c->first + i, p->nadc) < best) continue;
		for (int k = 0; k < c->nins; k++)
			for (int n = 1; n + 1 < c->ins[k].path[p->nadc].n; n++) {
				int nid = c->ins[k].path[p->nadc].nid[n];
				c->taken[nid >> 3] |= (uint8_t)(1u << (nid & 7));
			}
		p->adc[p->nadc++] = (uint8_t)(c->first + i);
	}
	memset(c->taken, 0, sizeof c->taken);
	int kept = 0;
	for (int k = 0; k < c->nins; k++) {
		int heard = 0;
		for (int a = 0; a < HDA_PAIRS; a++) {
			if (a >= p->nadc) c->ins[k].path[a].n = 0;
			heard |= c->ins[k].path[a].n;
		}
		if (heard) c->ins[kept++] = c->ins[k];
	}
	c->nins = kept;
}

/* ---- what the stream may be ---- */

static const struct { uint32_t hz; uint16_t word; } rates[] = {     /* by their bit in P_PCM */
	{ 8000, 0x0500 }, { 11025, 0x4300 }, { 16000, 0x0200 }, { 22050, 0x4100 }, { 32000, 0x0A00 }, { 44100, 0x4000 },
	{ 48000, 0x0000 }, { 88200, 0x4800 }, { 96000, 0x0800 }, { 176400, 0x5800 }, { 192000, 0x1800 },
};
#define NRATES ((int)(sizeof rates / sizeof rates[0]))

uint32_t hda_format_word(uint32_t rate, uint32_t channels, int bits, int digital)
{
	uint32_t f = channels - 1;
	(void)digital;
	for (int i = 0; i < NRATES; i++) if (rates[i].hz == rate) f |= rates[i].word;
	return f | (bits <= 8 ? 0 : bits <= 16 ? 0x10 : bits <= 20 ? 0x20 : bits <= 24 ? 0x30 : 0x40);
}

static void find_conf(hda_codec_t *c, int dir, const uint8_t *nids, int n, const uint8_t *more, int nmore)
{
	hda_pcm_t *p = &c->pcm;
	snd_conf_t *f = &p->conf[dir];
	uint32_t caps = ~0u;
	for (int i = 0; i < n + nmore; i++) {
		int nid = i < n ? nids[i] : more[i - n];
		uint32_t own = hda_widget(c, nid)->caps & WC_OWN_FMT ? hda_param(c, nid, P_PCM) : 0;
		caps &= own && own != HDA_NO_ANSWER ? own : c->pcm_caps;
	}
	f->rates = p->rates[dir];
	for (int i = 0; i < NRATES; i++)
		if (caps >> i & 1) p->rates[dir][f->nrates++] = rates[i].hz;
	if (caps >> 16 & 1) f->formats |= SND_FMTBIT(SND_FMT_U8);
	if (caps >> 17 & 1) f->formats |= SND_FMTBIT(SND_FMT_S16_LE);
	if (caps >> 18 & 7) f->formats |= SND_FMTBIT(SND_FMT_S32_LE);
	p->msbits[dir] = caps >> 20 & 1 ? 32 : caps >> 19 & 1 ? 24 : 20;
	f->rate_min = f->nrates ? f->rates[0] : 0;
	f->rate_max = f->nrates ? f->rates[f->nrates - 1] : 0;
	f->ch_min = 2;
	f->ch_max = dir == SND_PLAYBACK ? 2u * (uint32_t)n : 2;
}

int hda_codec_parse(hda_codec_t *c)
{
	hda_pcm_t *p = &c->pcm;
	p->codec = c;
	find_outs(c);
	pair_outs(c);
	find_ins(c);
	if (p->ndac) find_conf(c, SND_PLAYBACK, p->dac, p->ndac, p->also, p->nalso);
	if (p->nadc) find_conf(c, SND_CAPTURE, p->adc, p->nadc, NULL, 0);
	if (!p->conf[SND_PLAYBACK].nrates) p->ndac = 0;
	if (!p->conf[SND_CAPTURE].nrates) p->nadc = 0;
	hda_mixer_plan(c);
	return (p->ndac > 0) + (p->nadc > 0);
}

/* ---- to work ---- */

/* Selects the way at every step and opens the amplifiers on it. The mixers' other
 * inputs were closed by hda_codec_start; what is open on another output's way stays. */
void hda_path_open(hda_codec_t *c, const hda_path_t *p)
{
	for (int i = 0; i < p->n; i++) {
		hda_widget_t *w = hda_widget(c, p->nid[i]);
		int more = i + 1 < p->n, idx = more ? p->from[i] : 0;
		if (more && w->nconn > 1 && w->type != W_MIX && w->sel != idx) {
			w->sel = (uint8_t)idx;
			hda_verb(c, p->nid[i], V_SET_CONN_SEL, (uint32_t)idx);
		}
		if (more && w->type != W_PIN) amp_open(c, (hda_amp_t){ p->nid[i], HDA_IN, (uint8_t)idx }, 1);
		if (w->type != W_IN) amp_open(c, (hda_amp_t){ p->nid[i], HDA_OUT, 0 }, 1);
	}
}

/* Nothing comes through input k of nid any more: its own amplifier is shut, or,
 * where it has none that can, those of the mixers and selectors that feed it */
void hda_input_close(hda_codec_t *c, int nid, int k, int depth)
{
	hda_amp_t in = { (uint8_t)nid, HDA_IN, (uint8_t)k }, out = { hda_widget(c, nid)->conn[k], HDA_OUT, 0 };
	hda_widget_t *up = hda_widget(c, out.nid);
	if (AMP_CAN_MUTE(hda_amp_caps(c, in)) || !up || (up->type != W_MIX && up->type != W_SEL) || !depth) {
		amp_open(c, in, 0);
		return;
	}
	if (AMP_CAN_MUTE(hda_amp_caps(c, out))) amp_open(c, out, 0);
	else for (int i = 0; i < up->nconn; i++) hda_input_close(c, out.nid, i, depth - 1);
}

static void close_mixers(hda_codec_t *c, const hda_path_t *p)
{
	for (int i = 0; i < p->n; i++) {
		hda_widget_t *w = hda_widget(c, p->nid[i]);
		for (int k = 0; w->type == W_MIX && k < w->nconn; k++) hda_input_close(c, p->nid[i], k, HDA_PATH);
	}
}

void hda_converter_set(hda_codec_t *c, int nid, int tag, int channel, uint32_t format)
{
	if (tag) hda_verb16(c, nid, V4_SET_FORMAT, format);
	hda_verb(c, nid, V_SET_STREAM, (uint32_t)(tag << 4 | channel));
}

static int in_pin_ctl(const hda_widget_t *w, int kind)
{
	int vref = w->pin_caps & PC_VREF_80 ? PIN_VREF_80 : w->pin_caps & PC_VREF_50 ? PIN_VREF_50 : 0;
	return PIN_IN | (kind == DEV_MIC ? vref : 0);    /* the voltage an electret microphone lives on */
}

/* The power amplifier behind a pin, where the board has one there */
static void board_amp_on(hda_codec_t *c, int pin)
{
	if (hda_widget(c, pin)->pin_caps & PC_EAPD) hda_verb(c, pin, V_SET_EAPD, 2);
}

void hda_codec_start(hda_codec_t *c)
{
	hda_pcm_t *p = &c->pcm;
	for (int i = 0; i < c->count; i++)
		if (c->w[i].caps & WC_POWER) hda_verb(c, c->first + i, V_SET_POWER, 0);
	for (int i = 0; i < c->nouts; i++) close_mixers(c, &c->outs[i].path);
	for (int k = 0; k < c->nins; k++)
		for (int a = 0; a < p->nadc; a++) close_mixers(c, &c->ins[k].path[a]);
	for (int i = 0; i < c->nouts; i++) {
		hda_out_t *o = &c->outs[i];
		hda_widget_t *w = hda_widget(c, o->pin);
		hda_path_open(c, &o->path);
		hda_pin_write(c, o->pin, PIN_OUT | (o->kind == DEV_HP && w->pin_caps & PC_HP ? PIN_HP : 0));
		board_amp_on(c, o->pin);
	}
	for (int k = 0; k < c->nins; k++) {
		hda_in_t *in = &c->ins[k];
		hda_pin_write(c, in->pin, in_pin_ctl(hda_widget(c, in->pin), in->kind));
		amp_open(c, (hda_amp_t){ in->pin, HDA_IN, 0 }, 1);
	}
	for (int a = 0; a < p->nadc; a++)
		if (c->nins) hda_path_open(c, &c->ins[c->source[a]].path[a]);
	hda_mixer_apply(c);
}

/* What is remembered of a widget is what it was told last, or had from the start */
static void widget_again(hda_codec_t *c, int nid, const hda_widget_t *w)
{
	if (w->caps & WC_POWER) hda_verb(c, nid, V_SET_POWER, 0);
	for (int ch = 0; ch < 2; ch++) {
		if (w->caps & WC_AMP_OUT) amp_send(c, (hda_amp_t){ (uint8_t)nid, HDA_OUT, 0 }, ch, w->out[ch]);
		for (int i = 0; i < in_amps(w); i++) amp_send(c, (hda_amp_t){ (uint8_t)nid, HDA_IN, (uint8_t)i }, ch, w->in[i][ch]);
	}
	if (w->nconn > 1 && w->type != W_MIX) hda_verb(c, nid, V_SET_CONN_SEL, w->sel);
	if (w->type == W_PIN) hda_verb(c, nid, V_SET_PIN_CTL, w->pin_ctl);
}

void hda_codec_again(hda_codec_t *c)
{
	power_up(c, c->afg);
	for (int i = 0; i < c->count; i++) widget_again(c, c->first + i, &c->w[i]);
	for (int i = 0; i < c->nouts; i++) board_amp_on(c, c->outs[i].pin);
	hda_jacks_listen(c);
}
