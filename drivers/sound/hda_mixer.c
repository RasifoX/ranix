/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The controls of a High Definition Audio codec, under the names programs know
 * them by (ALSA's: "Master Playback Volume", "Headphone Jack").
 *
 * Each output's volume is the first amplifier with steps on its way from the
 * converter, its switch the last one that can mute before the jack. When there
 * is one of each it is the master. When there are several each has its own name
 * and a master above them all: an amplifier's gain is its own value less what
 * the master is below its top, and it is open when both switches are.
 *
 * With something in the headphone jack the speakers are off ("Auto-Mute Mode"),
 * and where a built-in microphone and one jack are all there is, a microphone
 * plugged in there is the one that is heard.
 */
#include <kernel/cmdline.h>
#include <kernel/lib/kfmt.h>
#include <kernel/lib/string.h>
#include <kernel/mm/heap.h>
#include "hda.h"

#define START_CDB    (-600)              /* the master when nobody has set it: -6 dB */
#define JACK_POLL_NS 500000000ull

/* ---- which amplifiers ---- */

static int amp_same(hda_amp_t a, hda_amp_t b) { return a.nid == b.nid && a.dir == b.dir && a.idx == b.idx; }

/* The amplifiers a sound meets on p, the end of the way first: the k-th, or nid 0 after the last */
static hda_amp_t amp_on_way(hda_codec_t *c, const hda_path_t *p, int k)
{
	for (int i = p->n - 1; i >= 0; i--) {
		hda_widget_t *w = hda_widget(c, p->nid[i]);
		int in = i + 1 < p->n ? p->from[i] : 0;
		int into = w->type == W_PIN ? i == p->n - 1 : i + 1 < p->n;   /* a microphone pin's own; a mixer's input */
		if (into && w->caps & WC_AMP_IN && k-- == 0) return (hda_amp_t){ p->nid[i], HDA_IN, (uint8_t)in };
		if (w->caps & WC_AMP_OUT && w->type != W_IN && !(w->type == W_PIN && i) && k-- == 0)
			return (hda_amp_t){ p->nid[i], HDA_OUT, 0 };
	}
	return (hda_amp_t){ 0, 0, 0 };
}

static hda_amp_t pick_volume(hda_codec_t *c, const hda_path_t *p)
{
	hda_amp_t a;
	for (int k = 0; (a = amp_on_way(c, p, k)).nid; k++)
		if (AMP_STEPS(hda_amp_caps(c, a))) return a;
	return a;
}

static hda_amp_t pick_mute(hda_codec_t *c, const hda_path_t *p)
{
	hda_amp_t a, last = { 0, 0, 0 };
	for (int k = 0; (a = amp_on_way(c, p, k)).nid; k++)
		if (AMP_CAN_MUTE(hda_amp_caps(c, a))) last = a;
	return last;
}

static hda_level_t *level_for(hda_codec_t *c, hda_level_t *list, int *n, hda_amp_t a, const char *label)
{
	if (!a.nid) return NULL;
	for (int i = 0; i < *n; i++)
		if (amp_same(list[i].amp, a)) return &list[i];
	if (*n == HDA_LEVELS) return NULL;
	hda_level_t *l = &list[(*n)++];
	l->codec = c;
	l->amp = a;
	l->caps = hda_amp_caps(c, a);
	l->val[0] = l->val[1] = (uint8_t)AMP_OFFSET(l->caps);
	l->on[0] = l->on[1] = 1;
	ksnprintf(l->label, sizeof l->label, "%s", label);
	return l;
}

static void label_outs(hda_codec_t *c)
{
	static const char *const pairs[] = { "Front", "Surround", "CLFE", "Side" };
	int speakers = 0, hps = 0;
	for (int i = 0; i < c->nouts; i++) {
		hda_out_t *o = &c->outs[i];
		if (o->kind == DEV_SPEAKER) ksnprintf(o->label, sizeof o->label, speakers++ ? "Bass Speaker" : "Speaker");
		else if (o->kind == DEV_HP) {
			ksnprintf(o->label, sizeof o->label, hps ? "Headphone %d" : "Headphone", hps + 1);
			hps++;
		} else if (c->pcm.ndac > 1 && o->pair < 4) ksnprintf(o->label, sizeof o->label, "%s", pairs[o->pair]);
		else ksnprintf(o->label, sizeof o->label, "Line Out");
	}
}

/* Several microphones are told apart by where they are, one alone is just that */
static void label_ins(hda_codec_t *c)
{
	int plugs = 0;
	for (int i = 0; i < c->nins; i++) plugs += c->ins[i].kind == DEV_MIC && !c->ins[i].inside;
	for (int i = 0; i < c->nins; i++) {
		hda_in_t *in = &c->ins[i];
		uint32_t loc = CFG_LOC(hda_widget(c, in->pin)->cfg);
		const char *where = (loc & 0x30) == 0x20 ? "Dock " : (loc & 0xF) == 1 ? "Rear " : (loc & 0xF) == 2 ? "Front " : "";
		const char *what = in->kind == DEV_LINE_IN ? "Line" : in->kind == DEV_CD ? "CD" : in->kind == DEV_AUX ? "Aux" :
		                   in->inside ? "Internal Mic" : "Mic";
		int same = 0;
		ksnprintf(in->label, sizeof in->label, "%s%s", in->kind == DEV_MIC && !in->inside && plugs > 1 ? where : "", what);
		for (int k = 0; k < i; k++) same += strncmp(c->ins[k].label, in->label, strlen(in->label)) == 0;
		size_t n = strlen(in->label);
		if (same) ksnprintf(in->label + n, sizeof in->label - n, " %d", same);
		c->source_names[i] = in->label;
	}
}

static uint8_t master_start(uint32_t caps)
{
	int v = (int)AMP_OFFSET(caps) + START_CDB / AMP_CDB(caps);
	return (uint8_t)(v < 0 ? 0 : v);
}

static void plan_outs(hda_codec_t *c)
{
	for (int i = 0; i < c->nouts; i++) {
		hda_out_t *o = &c->outs[i];
		o->vol = pick_volume(c, &o->path);
		o->mute = pick_mute(c, &o->path);
		level_for(c, c->vols, &c->nvols, o->vol, o->label);
		level_for(c, c->switches, &c->nswitches, o->mute, o->label);
	}
	hda_level_t *m = &c->master;
	m->codec = c;
	m->on[0] = m->on[1] = 1;
	m->has_volume = c->nvols > 1;
	m->has_switch = c->nswitches > 1;
	if (c->nvols) m->caps = (c->vols[0].caps & ~0x7Fu) | AMP_STEPS(c->vols[0].caps);   /* its top is 0 dB: it only takes away */
	for (int i = 0; i < c->nvols; i++) c->vols[i].under_master = m->has_volume;
	for (int i = 0; i < c->nswitches; i++) c->switches[i].under_master = m->has_switch;
	hda_level_t *top = m->has_volume ? m : &c->vols[0];
	if (c->nvols) top->val[0] = top->val[1] = master_start(top->caps);
	if (!m->has_volume) c->vols[0].label[0] = 0;     /* the only one is the master */
	if (!m->has_switch) c->switches[0].label[0] = 0;
}

/* A capture converter's volume and switch move with what it listens to */
static void rec_amps(hda_codec_t *c, int a, hda_amp_t *vol, hda_amp_t *mute)
{
	const hda_path_t *p = &c->ins[c->source[a]].path[a];
	hda_path_t no_pin = *p;                      /* the pin's amplifier is the boost */
	if (no_pin.n > 1) no_pin.n--;
	*vol = *mute = (hda_amp_t){ 0, 0, 0 };
	for (int i = 0; i < no_pin.n; i++) {
		hda_widget_t *w = hda_widget(c, no_pin.nid[i]);
		hda_amp_t in = { no_pin.nid[i], HDA_IN, w->nconn > 1 || w->type != W_IN ? p->from[i] : 0 }, out = { no_pin.nid[i], HDA_OUT, 0 };
		uint32_t ic = hda_amp_caps(c, in), oc = w->type == W_IN ? 0 : hda_amp_caps(c, out);
		if (!vol->nid && AMP_STEPS(oc)) *vol = out;
		if (!mute->nid && AMP_CAN_MUTE(oc)) *mute = out;
		if (!vol->nid && AMP_STEPS(ic)) *vol = in;
		if (!mute->nid && AMP_CAN_MUTE(ic)) *mute = in;
	}
}

static void plan_ins(hda_codec_t *c)
{
	int plug = -1, inside = -1, others = 0;
	for (int i = 0; i < c->nins; i++) {
		hda_in_t *in = &c->ins[i];
		hda_widget_t *w = hda_widget(c, in->pin);
		hda_level_t *b = &c->boost[i];
		b->codec = c;
		b->amp = (hda_amp_t){ in->pin, HDA_IN, 0 };
		b->caps = hda_amp_caps(c, b->amp);
		b->has_volume = AMP_STEPS(b->caps) && in->kind == DEV_MIC;
		b->val[0] = b->val[1] = (uint8_t)AMP_OFFSET(b->caps);
		if (in->inside && inside < 0) inside = i;
		else if (in->kind == DEV_MIC && !in->inside && plug < 0 && w->pin_caps & PC_DETECT) plug = i;
		else others++;
	}
	c->auto_mic = plug >= 0 && inside >= 0 && !others;
	c->mic_in = inside;
	c->mic_out = plug;
	for (int a = 0; a < c->pcm.nadc; a++) {
		hda_level_t *l = &c->rec[a];
		hda_amp_t mute;
		int src = c->auto_mic ? inside : 0;
		for (int k = 0; !c->ins[src].path[a].n && k < c->nins; k++) src = k;
		c->source[a] = src;
		rec_amps(c, a, &l->amp, &mute);
		l->codec = c;
		l->caps = hda_amp_caps(c, l->amp);
		l->has_volume = l->amp.nid != 0;
		l->has_switch = mute.nid != 0;
		l->val[0] = l->val[1] = (uint8_t)AMP_OFFSET(l->caps);
		l->on[0] = l->on[1] = 1;
	}
}

void hda_mixer_plan(hda_codec_t *c)
{
	label_outs(c);
	label_ins(c);
	plan_outs(c);
	plan_ins(c);
}

/* ---- the values to the codec ---- */

static void vol_apply(hda_level_t *l)
{
	const hda_level_t *m = &l->codec->master;
	for (int ch = 0; ch < 2; ch++) {
		int v = l->val[ch];
		if (l->under_master)
			v += ((int)m->val[ch] - (int)AMP_STEPS(m->caps)) * AMP_CDB(m->caps) / AMP_CDB(l->caps);
		hda_amp_write(l->codec, l->amp, ch, 0x7F, v < 0 ? 0 : v);
	}
}

static void switch_apply(hda_level_t *l)
{
	for (int ch = 0; ch < 2; ch++) {
		int on = l->on[ch] && (!l->under_master || l->codec->master.on[ch]);
		hda_amp_write(l->codec, l->amp, ch, AMP_MUTED, on ? 0 : AMP_MUTED);
	}
}

static void rec_apply(hda_codec_t *c, int a)
{
	hda_level_t *l = &c->rec[a];
	hda_amp_t vol, mute;
	rec_amps(c, a, &vol, &mute);
	for (int ch = 0; ch < 2; ch++) {
		if (vol.nid) hda_amp_write(c, vol, ch, 0x7F, l->val[ch]);
		if (mute.nid) hda_amp_write(c, mute, ch, AMP_MUTED, l->on[ch] ? 0 : AMP_MUTED);
	}
}

static void speakers_apply(hda_codec_t *c)
{
	for (int i = 0; i < c->nouts; i++)
		if (c->outs[i].kind == DEV_SPEAKER) hda_pin_write(c, c->outs[i].pin, c->quiet ? 0 : PIN_OUT);
}

static void outs_apply(hda_codec_t *c)
{
	for (int i = 0; i < c->nvols; i++) vol_apply(&c->vols[i]);
	for (int i = 0; i < c->nswitches; i++) switch_apply(&c->switches[i]);
}

void hda_mixer_apply(hda_codec_t *c)
{
	outs_apply(c);
	speakers_apply(c);
	for (int a = 0; a < c->pcm.nadc; a++) rec_apply(c, a);
	for (int i = 0; i < c->nins; i++)
		for (int ch = 0; c->boost[i].has_volume && ch < 2; ch++)
			hda_amp_write(c, c->boost[i].amp, ch, 0x7F, c->boost[i].val[ch]);
}

/* What converter a listens to from now on */
static void source_set(hda_codec_t *c, int a, int src)
{
	const hda_path_t *was = &c->ins[c->source[a]].path[a], *p = &c->ins[src].path[a];
	if (src == c->source[a] || !p->n) return;
	for (int i = 0; i < was->n && i < p->n; i++) {
		hda_widget_t *w = hda_widget(c, was->nid[i]);
		if (was->nid[i] != p->nid[i]) break;
		if (w->type == W_MIX && was->from[i] != p->from[i])      /* one input closes, the other opens */
			hda_input_close(c, was->nid[i], was->from[i], HDA_PATH);
	}
	c->source[a] = src;
	hda_path_open(c, p);
	rec_apply(c, a);
}

/* ---- the elements ---- */

enum { L_VOLUME, L_SWITCH };             /* snd_elem_t.priv of a level's two elements */

static void level_changed(hda_level_t *l, int what)
{
	hda_codec_t *c = l->codec;
	if (l == &c->master) outs_apply(c);
	else if (l >= c->rec && l < c->rec + HDA_PAIRS) rec_apply(c, (int)(l - c->rec));
	else if (l >= c->boost && l < c->boost + HDA_INS) hda_mixer_apply(c);
	else if (what == L_VOLUME) vol_apply(l);
	else switch_apply(l);
}

static int level_get(snd_elem_t *e, uint32_t idx, snd_elem_value_t *v)
{
	hda_level_t *l = (hda_level_t *)e->ptr + idx;
	for (int ch = 0; ch < 2; ch++) v->v.integer[ch] = e->priv == L_VOLUME ? l->val[ch] : l->on[ch];
	return 0;
}

static int level_put(snd_elem_t *e, uint32_t idx, const snd_elem_value_t *v)
{
	hda_level_t *l = (hda_level_t *)e->ptr + idx;
	uint8_t *now = e->priv == L_VOLUME ? l->val : l->on;
	int changed = 0;
	for (int ch = 0; ch < 2; ch++) {
		uint8_t to = (uint8_t)v->v.integer[ch];
		changed |= now[ch] != to;
		now[ch] = to;
	}
	if (changed) level_changed(l, e->priv);
	return changed;
}

/* Two of one name (a second line output, a second codec) are told apart by their index */
static snd_elem_t *elem_add(hda_codec_t *c, snd_elem_t *e)
{
	uint32_t idx;
	e->id.index = 0;
	while (snd_ctl_find(c->card, &e->id, &idx)) e->id.index++;
	return snd_ctl_add(c->card, e);
}

/* The volume and the switch element of n levels alike, called NAME [kind] Volume and Switch */
static int level_build(hda_codec_t *c, hda_level_t *l, int n, const char *name, const char *kind)
{
	snd_elem_t e = { .id.iface = SND_IFACE_MIXER, .access = SND_ACC_RW, .values = 2, .count = (uint32_t)n,
	                 .get = level_get, .put = level_put, .ptr = l };
	if (l->has_volume) {
		int step = AMP_CDB(l->caps);
		l->tlv[0] = SND_TLV_DB_SCALE;
		l->tlv[1] = 8;
		l->tlv[2] = (uint32_t)(-(int)AMP_OFFSET(l->caps) * step);
		l->tlv[3] = (uint32_t)step;
		e.type = SND_ELEM_INTEGER;
		e.access |= SND_ACC_TLV_READ;
		e.max = AMP_STEPS(l->caps);
		e.tlv = l->tlv;
		e.priv = L_VOLUME;
		ksnprintf(e.id.name, sizeof e.id.name, "%s%s Volume", name, kind);
		if (!elem_add(c, &e)) return -ENOMEM;
	}
	if (l->has_switch) {
		e.type = SND_ELEM_BOOLEAN;
		e.access = SND_ACC_RW;
		e.max = 1;
		e.tlv = NULL;
		e.priv = L_SWITCH;
		ksnprintf(e.id.name, sizeof e.id.name, "%s%s Switch", name, kind);
		if (!elem_add(c, &e)) return -ENOMEM;
	}
	return 0;
}

static int source_get(snd_elem_t *e, uint32_t idx, snd_elem_value_t *v)
{
	v->v.item[0] = (uint32_t)((hda_codec_t *)e->ptr)->source[idx];
	return 0;
}

static int source_put(snd_elem_t *e, uint32_t idx, const snd_elem_value_t *v)
{
	hda_codec_t *c = e->ptr;
	int was = c->source[idx];
	source_set(c, (int)idx, (int)v->v.item[0]);
	return c->source[idx] != was;
}

static int automute_get(snd_elem_t *e, uint32_t idx, snd_elem_value_t *v)
{
	(void)idx;
	v->v.item[0] = (uint32_t)((hda_codec_t *)e->ptr)->automute;
	return 0;
}

static void quiet_check(hda_codec_t *c)
{
	int in = 0;
	for (int i = 0; i < c->njacks; i++)
		in |= c->jacks[i].there && !c->jacks[i].phantom && (c->jacks[i].kind == DEV_HP || c->jacks[i].kind == DEV_LINE_OUT);
	c->quiet = in && c->automute;
	speakers_apply(c);
}

static int automute_put(snd_elem_t *e, uint32_t idx, const snd_elem_value_t *v)
{
	(void)idx;
	hda_codec_t *c = e->ptr;
	int was = c->automute;
	c->automute = (int)v->v.item[0];
	quiet_check(c);
	return c->automute != was;
}

/* ---- jacks ---- */

/* 1: something is plugged in there, 0: nothing, -1: no answer */
static int jack_sense(hda_codec_t *c, int pin)
{
	if (hda_widget(c, pin)->pin_caps & PC_TRIGGER) hda_verb(c, pin, V_EXEC_SENSE, 0);
	uint32_t r = hda_verb(c, pin, V_GET_SENSE, 0);
	return r == HDA_NO_ANSWER ? -1 : (int)(r >> 31);
}

static int jack_get(snd_elem_t *e, uint32_t idx, snd_elem_value_t *v)
{
	(void)idx;
	v->v.integer[0] = ((hda_jack_t *)e->ptr)->there;
	return 0;
}

static void jack_add(hda_codec_t *c, int pin, int kind, const char *label, const char *more)
{
	hda_widget_t *w = hda_widget(c, pin);
	hda_jack_t *j = &c->jacks[c->njacks++];
	j->pin = (uint8_t)pin;
	j->kind = (uint8_t)kind;
	j->phantom = CFG_PORT(w->cfg) == 2 || !(w->pin_caps & PC_DETECT) || (CFG_MISC(w->cfg) & CFG_NO_DETECT);
	ksnprintf(j->name, sizeof j->name, "%s%s%s Jack", label, more, j->phantom ? " Phantom" : "");
	snd_elem_t e = { .id.iface = SND_IFACE_CARD, .type = SND_ELEM_BOOLEAN, .access = SND_ACC_READ, .values = 1, .count = 1,
	                 .max = 1, .get = jack_get, .ptr = j };
	memcpy(e.id.name, j->name, sizeof e.id.name);
	j->elem = elem_add(c, &e);
	j->there = j->phantom || jack_sense(c, pin) == 1;
	if (!j->phantom && !(w->caps & WC_UNSOL)) c->jack_poll = 1;
}

void hda_jacks_listen(hda_codec_t *c)
{
	for (int i = 0; i < c->njacks; i++) {
		const hda_jack_t *j = &c->jacks[i];
		if (!j->phantom && hda_widget(c, j->pin)->caps & WC_UNSOL) hda_verb(c, j->pin, V_SET_UNSOL, 0x81u + (uint32_t)i);
	}
}

static workq_t jack_q = WORKQ_INIT(jack_q);

void hda_jacks_check(hda_codec_t *c)
{
	mutex_lock(&c->card->ctl_lock);
	int changed = 0;
	for (int i = 0; i < c->njacks; i++) {
		hda_jack_t *j = &c->jacks[i];
		int now = j->phantom ? 1 : jack_sense(c, j->pin);
		if (now < 0 || now == j->there) continue;
		j->there = (uint8_t)now;
		changed = 1;
		if (j->elem) snd_ctl_notify(c->card, SND_EV_VALUE, j->elem, 0);
		if (c->auto_mic && j->pin == c->ins[c->mic_out].pin)
			for (int a = 0; a < c->pcm.nadc; a++) source_set(c, a, now ? c->mic_out : c->mic_in);
	}
	if (changed) quiet_check(c);
	mutex_unlock(&c->card->ctl_lock);
}

static void jack_run(work_t *w)
{
	hda_codec_t *c = holder_of(w, hda_codec_t, jack_work);
	hda_jacks_check(c);
	if (c->jack_poll && !c->card->gone) work_queue_after(&jack_q, w, JACK_POLL_NS);
}

void hda_jack_event(hda_codec_t *c)
{
	if (c->jack_work.fn) work_queue(&jack_q, &c->jack_work);
}

static void jacks_build(hda_codec_t *c)
{
	static const char *const pair_names[] = { " Front", " Surround", " CLFE", " Side" };
	for (int i = 0; i < c->nins; i++) jack_add(c, c->ins[i].pin, c->ins[i].kind, c->ins[i].label, "");
	for (int i = 0; i < c->nouts; i++) {
		hda_out_t *o = &c->outs[i];
		int line = o->kind == DEV_LINE_OUT, set = line && c->pcm.ndac > 1;
		jack_add(c, o->pin, o->kind, line ? "Line Out" : o->label, set ? pair_names[o->pair & 3] : "");
	}
	hda_jacks_listen(c);
}

int hda_mixer_amp(hda_codec_t *c, const snd_elem_t *e, int nid, hda_amp_t *a)
{
	if (e->get == jack_get) {
		const hda_jack_t *j = e->ptr;
		return j >= c->jacks && j < c->jacks + c->njacks && j->pin == nid && !j->phantom;
	}
	const hda_level_t *l = e->ptr;
	if (e->get != level_get || l->codec != c || l == &c->master) return 0;
	if (l >= c->rec && l < c->rec + HDA_PAIRS) {
		hda_amp_t vol, mute;
		rec_amps(c, (int)(l - c->rec), &vol, &mute);
		*a = e->priv == L_VOLUME ? vol : mute;
	} else {
		*a = l->amp;
	}
	return a->nid == nid;
}

/* ---- all of it ---- */

static int build_outs(hda_codec_t *c)
{
	int r = 0;
	for (int i = 0; i < c->nvols && !r; i++) {
		hda_level_t *l = &c->vols[i];
		l->has_volume = 1;
		r = level_build(c, l, 1, l->label[0] ? l->label : "Master", " Playback");
	}
	for (int i = 0; i < c->nswitches && !r; i++) {
		hda_level_t *l = &c->switches[i];
		l->has_switch = 1;
		r = level_build(c, l, 1, l->label[0] ? l->label : "Master", " Playback");
	}
	return r ? r : level_build(c, &c->master, 1, "Master", " Playback");
}

static int build_ins(hda_codec_t *c)
{
	int r = c->pcm.nadc ? level_build(c, c->rec, c->pcm.nadc, "Capture", "") : 0;
	for (int i = 0; i < c->nins && !r; i++) r = level_build(c, &c->boost[i], 1, c->ins[i].label, " Boost");
	if (r || c->nins < 2 || c->auto_mic) return r;
	snd_elem_t e = { .id.iface = SND_IFACE_MIXER, .type = SND_ELEM_ENUMERATED, .access = SND_ACC_RW, .values = 1,
	                 .count = (uint32_t)c->pcm.nadc, .max = c->nins, .items = c->source_names,
	                 .get = source_get, .put = source_put, .ptr = c };
	strcpy(e.id.name, c->pcm.nadc > 1 ? "Input Source" : "Capture Source");
	return elem_add(c, &e) ? 0 : -ENOMEM;
}

static int build_automute(hda_codec_t *c)
{
	static const char *const modes[] = { "Disabled", "Enabled" };
	int speakers = 0, plugs = 0;
	for (int i = 0; i < c->nouts; i++) speakers += c->outs[i].kind == DEV_SPEAKER;
	for (int i = 0; i < c->njacks; i++) plugs += !c->jacks[i].phantom && (c->jacks[i].kind == DEV_HP || c->jacks[i].kind == DEV_LINE_OUT);
	if (!speakers || !plugs) return 0;
	char off[4];
	c->automute = !(cmdline_get("ranix.hda_automute", off, sizeof off) && !strcmp(off, "0"));
	snd_elem_t e = { .id = { .iface = SND_IFACE_MIXER, .name = "Auto-Mute Mode" }, .type = SND_ELEM_ENUMERATED,
	                 .access = SND_ACC_RW, .values = 1, .count = 1, .max = 2, .items = modes,
	                 .get = automute_get, .put = automute_put, .ptr = c };
	return elem_add(c, &e) ? 0 : -ENOMEM;
}

int hda_mixer_build(hda_codec_t *c)
{
	int r = build_outs(c);
	if (!r) r = build_ins(c);
	if (r) return r;
	jacks_build(c);
	r = build_automute(c);
	int real = 0;
	for (int i = 0; i < c->njacks; i++) {
		hda_jack_t *j = &c->jacks[i];
		real |= !j->phantom;
		if (c->auto_mic && j->pin == c->ins[c->mic_out].pin && j->there)
			for (int a = 0; a < c->pcm.nadc; a++) source_set(c, a, c->mic_out);
	}
	quiet_check(c);
	if (real) {
		workq_start(&jack_q, "hda_jack", 1);
		work_init(&c->jack_work, jack_run);
		if (c->jack_poll) work_queue_after(&jack_q, &c->jack_work, JACK_POLL_NS);
	}
	return r;
}
