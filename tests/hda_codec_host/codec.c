/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * The codec half of the HD Audio driver against codecs it has never met. A codec
 * is read from the text /proc/asound/cardN/codec#M shows on any system (Linux's
 * or Ranix's), its widgets are modelled, and the driver sets it up. Then sound is
 * followed through the graph as the amplifiers, selectors and pins now stand,
 * without asking the driver what it meant to do:
 *
 *   - every connected speaker, headphone and line output is reached by a
 *     converter of the playback stream, and by nothing else;
 *   - the master at 0 dB and then lower is lower at every output, and its switch
 *     silences all of them;
 *   - each capture converter hears the input it is set to, and only that one;
 *   - something in the headphone jack silences the speakers, and out of it they
 *     are back.
 *
 * usage: codec FILE...   (-v: what was found; -p: the codec's text afterwards)
 * The files in codecs/ are run by tests/hda_codec_host/run.sh; each stands for one kind
 * of codec, and its line "Expect:" says how much there is to find.
 */
#include <stdarg.h>
#include <stdio.h>
#include "../../kernel/lib/kfmt.c"
#include "../../kernel/lib/kout.c"
#include "../../drivers/sound/hda_codec.c"
#undef NRATES
#include "../../drivers/sound/hda_mixer.c"
#include "../../drivers/sound/hda_proc.c"

static int verbose, fails;
static const char *file;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s: ", file); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- the codec ---- */

typedef struct {
	int there;
	uint32_t wcaps, amp[2], cfg, pincap, pcm, power, digital;
	int conn[HDA_CONNS], nconn, sel, pinctl, eapd, unsol, plugged;
	uint32_t stream;
	uint8_t out[2], in[HDA_CONNS][2];
} node_t;
static node_t W[256];
static int first_node, last_node, afg_nid, verbs;
static uint32_t vendor, subsys, revision, def_pcm, def_amp[2], gpio_caps;
static int expect[4];                /* playback channels, capture converters, outputs, inputs; -1: not said */

static uint32_t amp_word(const char *p)
{
	unsigned ofs, steps, size, mute;
	if (sscanf(p, " ofs=0x%x, nsteps=0x%x, stepsize=0x%x, mute=%x", &ofs, &steps, &size, &mute) != 4) return 0;
	return mute << 31 | size << 16 | steps << 8 | ofs;
}

static void amp_values(const char *p, uint8_t (*to)[2], int max)
{
	for (int i = 0; i < max && (p = strchr(p, '[')); i++, p++) {
		unsigned a = 0, b = 0;
		int n = sscanf(p, "[0x%x 0x%x]", &a, &b);
		to[i][0] = (uint8_t)a;
		to[i][1] = (uint8_t)(n == 2 ? b : a);
	}
}

/* 0 when f is one codec's text */
static int load(FILE *f)
{
	char line[1024];
	node_t *n = NULL;
	int nid = 0, conns = 0, in_pcm = 0;
	unsigned u;
	memset(W, 0, sizeof W);
	first_node = 256;
	last_node = afg_nid = 0;
	vendor = subsys = def_pcm = def_amp[0] = def_amp[1] = gpio_caps = 0;
	revision = 0x100100;
	expect[0] = -1;
	while (fgets(line, sizeof line, f)) {
		char *p = line + strspn(line, " \t"), *t;
		if (sscanf(line, "Node 0x%x", &u) == 1 && u < 256) {
			nid = (int)u;
			n = &W[nid];
			n->there = 1;
			n->pinctl = 0;
			sscanf(strstr(line, "wcaps ") ? strstr(line, "wcaps ") : "", "wcaps 0x%x", &n->wcaps);
			if (nid < first_node) first_node = nid;
			if (nid > last_node) last_node = nid;
			conns = in_pcm = 0;
			continue;
		}
		if (!strncmp(line, "Vendor Id:", 10)) sscanf(line, "Vendor Id: 0x%x", &vendor);
		else if (!strncmp(line, "Subsystem Id:", 13)) sscanf(line, "Subsystem Id: 0x%x", &subsys);
		else if (!strncmp(line, "Expect:", 7))
			sscanf(line, "Expect: channels=%d capture=%d outs=%d ins=%d", &expect[0], &expect[1], &expect[2], &expect[3]);
		else if (!strncmp(line, "Revision Id:", 12)) sscanf(line, "Revision Id: 0x%x", &revision);
		else if (!strncmp(line, "Default Amp-In caps:", 20)) def_amp[0] = amp_word(line + 20);
		else if (!strncmp(line, "Default Amp-Out caps:", 21)) def_amp[1] = amp_word(line + 21);
		else if (!strncmp(line, "Default PCM:", 12)) in_pcm = 1;
		else if (!strncmp(line, "State of AFG node", 17)) sscanf(line, "State of AFG node 0x%x", (unsigned *)&afg_nid);
		else if (!strncmp(line, "Codec:", 6) && vendor) break;            /* the next codec of the same file */
		if (!strncmp(p, "PCM:", 4)) in_pcm = 1;
		if (in_pcm && (t = strstr(p, "rates ")) && sscanf(t + strcspn(t, "0"), "0x%x", &u) == 1) *(n ? &n->pcm : &def_pcm) |= u & 0xFFFF;
		if (in_pcm && (t = strstr(p, "bits ")) && sscanf(t + strcspn(t, "0"), "0x%x", &u) == 1) *(n ? &n->pcm : &def_pcm) |= u << 16;
		if (!n) continue;
		if (conns > 0 && !strncmp(p, "0x", 2)) {
			for (t = strtok(p, " \n"); t; t = strtok(NULL, " \n")) {
				if (sscanf(t, "0x%x", &u) != 1 || n->nconn >= HDA_CONNS) continue;
				if (strchr(t, '*')) n->sel = n->nconn;
				n->conn[n->nconn++] = (int)u;
			}
			conns = 0;
		}
		if (!strncmp(p, "Amp-In caps:", 12)) n->amp[0] = amp_word(p + 12);
		else if (!strncmp(p, "Amp-Out caps:", 13)) n->amp[1] = amp_word(p + 13);
		else if (!strncmp(p, "Amp-In vals:", 12)) amp_values(p, n->in, HDA_CONNS);
		else if (!strncmp(p, "Amp-Out vals:", 13)) amp_values(p, &n->out, 1);
		else if (!strncmp(p, "Pincap", 6)) { if (sscanf(p, "Pincap 0x%x", &u) == 1) n->pincap = u; }
		else if (sscanf(p, "Pin Default 0x%x", &u) == 1) n->cfg = u;
		else if (sscanf(p, "Pin-ctls: 0x%x", &u) == 1) n->pinctl = (int)u;
		else if (sscanf(p, "Connection: %u", &u) == 1) conns = (int)u;
	}
	if (!afg_nid) afg_nid = 1;
	return vendor && last_node ? 0 : -1;
}

uint64_t mono_ns(void) { static uint64_t t; return t += 1000; }
void kprintf(const char *fmt, ...) { (void)fmt; }

/* What the codec answers, from the specification's verb list */
uint32_t hda_cmd(hda_codec_t *c, int nid, uint32_t v)
{
	node_t *n = &W[nid & 0xFF];
	(void)c;
	verbs++;
	if (nid != afg_nid && nid && !n->there) return 0;
	if (v >> 16 == V4_SET_AMP) {
		int idx = v >> 8 & 0xF, val = v & 0xFF;
		for (int ch = 0; ch < 2; ch++) {
			if (!(v & (ch ? 0x1000 : 0x2000))) continue;
			if (v & 0x8000) n->out[ch] = (uint8_t)val;
			if (v & 0x4000) n->in[idx][ch] = (uint8_t)val;
		}
		return 0;
	}
	if (v >> 16 == V4_GET_AMP) return v & 0x8000 ? n->out[!(v & 0x2000)] : n->in[v & 0xF][!(v & 0x2000)];
	if (v >> 16 == V4_SET_FORMAT || v >> 16 == V4_GET_FORMAT) return 0;
	uint32_t pay = v & 0xFF;
	switch (v >> 8) {
	case V_GET_PARAM:
		if (nid == 0) return pay == P_VENDOR ? vendor : pay == P_REVISION ? revision : pay == P_NODES ? (uint32_t)afg_nid << 16 | 1 : 0;
		if (nid == afg_nid && !n->there)
			return pay == P_FN_TYPE ? 1 : pay == P_NODES ? (uint32_t)first_node << 16 | (uint32_t)(last_node - first_node + 1) :
			       pay == P_PCM ? def_pcm : pay == P_FORMATS ? 1 : pay == P_AMP_IN ? def_amp[0] : pay == P_AMP_OUT ? def_amp[1] :
			       pay == P_GPIO ? gpio_caps : 0;
		return pay == P_WCAPS ? n->wcaps : pay == P_PCM ? n->pcm : pay == P_FORMATS ? 1 : pay == P_PIN_CAPS ? n->pincap :
		       pay == P_AMP_IN ? n->amp[0] : pay == P_AMP_OUT ? n->amp[1] : pay == P_CONN_LEN ? (uint32_t)n->nconn : 0;
	case V_GET_CONN: {
		uint32_t r = 0;
		for (int j = 0; j < 4 && (int)pay + j < n->nconn; j++) r |= (uint32_t)n->conn[pay + (uint32_t)j] << (8 * j);
		return r;
	}
	case V_GET_CONN_SEL: return (uint32_t)n->sel;
	case V_SET_CONN_SEL: n->sel = (int)pay; return 0;
	case V_GET_CONFIG:   return n->cfg;
	case V_GET_PIN_CTL:  return (uint32_t)n->pinctl;
	case V_SET_PIN_CTL:  n->pinctl = (int)pay; return 0;
	case V_SET_EAPD:     n->eapd = (int)pay; return 0;
	case V_GET_EAPD:     return (uint32_t)n->eapd;
	case V_SET_STREAM:   n->stream = pay; return 0;
	case V_GET_STREAM:   return n->stream;
	case V_SET_UNSOL:    n->unsol = (int)pay; return 0;
	case V_GET_SENSE:    return n->plugged ? 0x80000000u : 0;
	case V_GET_SUBSYS:   return subsys;
	}
	return 0;
}

/* ---- the sound core's controls, as a list ---- */

static snd_card_t card;

snd_elem_t *snd_ctl_find(snd_card_t *c, const snd_elem_id_t *id, uint32_t *idx)
{
	for (snd_elem_t *e = c->elems; e; e = e->next)
		if (e->id.iface == id->iface && !strcmp(e->id.name, id->name) && id->index - e->id.index < e->count) {
			*idx = id->index - e->id.index;
			return e;
		}
	return NULL;
}

snd_elem_t *snd_ctl_add(snd_card_t *c, const snd_elem_t *from)
{
	uint32_t idx;
	if (snd_ctl_find(c, &from->id, &idx)) { CHECK(0, "two controls called %s", from->id.name); return NULL; }
	snd_elem_t *e = calloc(1, sizeof *e), **at = &c->elems;
	*e = *from;
	e->card = c;
	while (*at) at = &(*at)->next;
	*at = e;
	return e;
}

void snd_ctl_notify(snd_card_t *c, uint32_t mask, const snd_elem_t *e, uint32_t idx) { (void)c; (void)mask; (void)e; (void)idx; }

static snd_elem_t *control(const char *name)
{
	snd_elem_id_t id = { .iface = SND_IFACE_MIXER };
	uint32_t idx;
	strncpy(id.name, name, sizeof id.name - 1);
	return snd_ctl_find(&card, &id, &idx);
}

static void set(const char *name, int64_t v)
{
	snd_elem_t *e = control(name);
	snd_elem_value_t val;
	if (!e) return;
	memset(&val, 0, sizeof val);
	for (int i = 0; i < 2; i++) val.v.integer[i] = v;
	if (e->type == SND_ELEM_ENUMERATED) val.v.item[0] = (uint32_t)v;
	e->put(e, 0, &val);
}

/* ---- following the sound ---- */

#define SILENT (-1000000)

static int amp_db(const node_t *n, int dir, int idx)        /* 1/100 dB of one amplifier, left side */
{
	if (!(n->wcaps & (dir ? WC_AMP_OUT : WC_AMP_IN))) return 0;
	uint32_t caps = n->amp[dir] ? n->amp[dir] : def_amp[dir];
	uint8_t v = dir ? n->out[0] : n->in[idx][0];
	if (v & 0x80 && caps >> 31) return SILENT;
	return ((int)(v & 0x7F) - (int)AMP_OFFSET(caps)) * AMP_CDB(caps);
}

/* The loudest way from any source the test names to nid's output, in 1/100 dB; from[] gets the sources heard */
static int hear(int nid, int depth, int (*source)(int nid), int *from, int *nfrom)
{
	node_t *n = &W[nid];
	int type = n->wcaps >> 20 & 0xF, best = SILENT;
	if (!n->there || depth > 12) return SILENT;
	int own = type == W_IN ? 0 : amp_db(n, 1, 0);
	if (own == SILENT) return SILENT;
	if (depth && source(nid)) {
		int known = 0, in = type == W_PIN ? amp_db(n, 0, 0) : 0;
		if (in == SILENT) return SILENT;
		for (int i = 0; i < *nfrom; i++) known |= from[i] == nid;
		if (!known && *nfrom < 16) from[(*nfrom)++] = nid;
		return own + in;
	}
	if (depth && (type == W_PIN || type == W_OUT || type == W_IN)) return SILENT;
	for (int i = 0; i < n->nconn; i++) {
		if (type != W_MIX && n->nconn > 1 && i != n->sel) continue;
		int in = type == W_PIN ? 0 : amp_db(n, 0, i);
		if (in == SILENT) continue;
		int d = hear(n->conn[i], depth + 1, source, from, nfrom);
		if (d == SILENT) continue;
		if (d + in + own > best) best = d + in + own;
	}
	return best;
}

static hda_codec_t *C;
static int playing(int nid)          /* a converter that has the stream */
{
	return (W[nid].wcaps >> 20 & 0xF) == W_OUT && W[nid].stream >> 4;
}
static int any_sound(int nid)        /* also what should not be heard: the inputs' loopback */
{
	int type = W[nid].wcaps >> 20 & 0xF;
	return playing(nid) || (type == W_PIN && W[nid].pinctl & PIN_IN) || type == W_BEEP;
}
static int input_pin(int nid) { return (W[nid].wcaps >> 20 & 0xF) == W_PIN && W[nid].pinctl & PIN_IN; }

static int out_level(int pin, int *others)
{
	int from[16], n = 0, d = hear(pin, 0, any_sound, from, &n);
	if (!(W[pin].pinctl & PIN_OUT)) return SILENT;
	*others = 0;
	for (int i = 0; i < n; i++) *others += !playing(from[i]);
	return d;
}

static int is_out(int i, int kind)
{
	const node_t *n = &W[i];
	return n->there && (n->wcaps >> 20 & 0xF) == W_PIN && !(n->wcaps & WC_DIGITAL) && CFG_PORT(n->cfg) != 1 &&
	       CFG_DEV(n->cfg) == (uint32_t)kind && n->pincap & PC_OUT;
}

/* a converter can be reached at all, whatever is set */
static int has_dac(int nid, int depth)
{
	node_t *n = &W[nid];
	int type = n->wcaps >> 20 & 0xF;
	if (!n->there || depth > 7) return 0;
	if (depth && type == W_OUT) return !(n->wcaps & WC_DIGITAL);
	if (depth && type != W_MIX && type != W_SEL) return 0;
	for (int i = 0; i < n->nconn; i++) if (has_dac(n->conn[i], depth + 1)) return 1;
	return 0;
}

/* As it comes up: everything open, a little under full */
static void test_start(void)
{
	for (int pin = 0; pin < 256; pin++) {
		int others, d;
		if ((!is_out(pin, DEV_LINE_OUT) && !is_out(pin, DEV_SPEAKER) && !is_out(pin, DEV_HP)) || !has_dac(pin, 0)) continue;
		d = out_level(pin, &others);
		CHECK(d >= -1200 && d <= 0, "pin 0x%02x starts at %d.%02d dB", pin, d / 100, abs(d % 100));
	}
}

static void test_outs(void)
{
	snd_elem_t *mv = control("Master Playback Volume"), *ms = control("Master Playback Switch");
	int outs = 0;
	for (int pin = 0; pin < 256; pin++) {
		int kind = is_out(pin, DEV_LINE_OUT) ? DEV_LINE_OUT : is_out(pin, DEV_SPEAKER) ? DEV_SPEAKER : is_out(pin, DEV_HP) ? DEV_HP : -1;
		int others, top, low, off;
		if (kind < 0 || !has_dac(pin, 0)) continue;
		outs++;
		W[pin].plugged = 0;
		if (mv) set("Master Playback Volume", mv->max);
		set("Master Playback Switch", 1);
		top = out_level(pin, &others);
		CHECK(top > SILENT, "pin 0x%02x (%s): no sound", pin, devices[kind]);
		CHECK(!others, "pin 0x%02x (%s): %d other sources in it", pin, devices[kind], others);
		if (mv) {
			set("Master Playback Volume", mv->max / 2);
			low = out_level(pin, &others);
			CHECK(low < top, "pin 0x%02x (%s): the master does not lower it (%d, %d)", pin, devices[kind], top, low);
			CHECK(low > SILENT, "pin 0x%02x (%s): silent at half the master", pin, devices[kind]);
			set("Master Playback Volume", mv->max);
		}
		if (ms) {
			set("Master Playback Switch", 0);
			off = out_level(pin, &others);
			CHECK(off == SILENT, "pin 0x%02x (%s): heard with the master off", pin, devices[kind]);
			set("Master Playback Switch", 1);
		}
		if (verbose) printf("  out 0x%02x %-8s %7.2f dB\n", pin, devices[kind], top / 100.0);
	}
	CHECK(!outs || C->pcm.ndac, "outputs and no playback");
}

static void test_ins(void)
{
	for (int a = 0; a < C->pcm.nadc; a++)
		for (int i = 0; i < C->nins; i++) {
			int from[16], n = 0, want = C->ins[i].pin;
			if (C->nins > 1 && C->auto_mic && i != C->mic_in && i != C->mic_out) continue;
			if (!C->ins[i].path[a].n) continue;
			source_set(C, a, i);
			int d = hear(C->pcm.adc[a], 0, input_pin, from, &n);
			CHECK(d > SILENT, "converter 0x%02x does not hear %s (0x%02x)", C->pcm.adc[a], C->ins[i].label, want);
			CHECK(n == 1 && from[0] == want, "converter 0x%02x set to %s hears %d, first 0x%02x", C->pcm.adc[a], C->ins[i].label, n, from[0]);
			if (verbose) printf("  in  0x%02x <- 0x%02x %-14s %7.2f dB\n", C->pcm.adc[a], want, C->ins[i].label, d / 100.0);
		}
}

static void test_jack(void)
{
	int hp = -1, speaker = -1, others;
	for (int i = 0; i < C->njacks; i++) if (C->jacks[i].kind == DEV_HP && !C->jacks[i].phantom) hp = C->jacks[i].pin;
	for (int i = 0; i < C->nouts; i++) if (C->outs[i].kind == DEV_SPEAKER) speaker = C->outs[i].pin;
	if (hp < 0 || speaker < 0) return;
	W[hp].plugged = 1;
	hda_jacks_check(C);
	CHECK(out_level(speaker, &others) == SILENT, "headphones in, and the speaker 0x%02x plays", speaker);
	CHECK(out_level(hp, &others) > SILENT, "headphones in, and silent");
	set("Auto-Mute Mode", 0);
	CHECK(out_level(speaker, &others) > SILENT, "Auto-Mute off, and the speaker is silent");
	set("Auto-Mute Mode", 1);
	W[hp].plugged = 0;
	hda_jacks_check(C);
	CHECK(out_level(speaker, &others) > SILENT, "headphones out, and the speaker stays silent");
}

/* After a sleep without power: nothing is as it was, until the driver has said it all again */
static void test_sleep(void)
{
	static node_t was[256];
	memcpy(was, W, sizeof was);
	for (int i = 0; i < 256; i++) {
		W[i].sel = W[i].pinctl = W[i].eapd = W[i].unsol = 0;
		memset(W[i].out, AMP_MUTED, sizeof W[i].out);
		memset(W[i].in, AMP_MUTED, sizeof W[i].in);
	}
	hda_codec_again(C);
	for (int i = first_node; i <= last_node; i++) {
		const node_t *a = &was[i], *b = &W[i];
		int type = a->wcaps >> 20 & 0xF, n = type == W_PIN || !a->nconn ? 1 : a->nconn;
		if (!a->there) continue;
		CHECK(!(a->wcaps & WC_AMP_OUT) || !memcmp(a->out, b->out, sizeof a->out), "after a sleep: output amplifier of 0x%02x", i);
		CHECK(!(a->wcaps & WC_AMP_IN) || !memcmp(a->in, b->in, (size_t)n * 2), "after a sleep: input amplifiers of 0x%02x", i);
		CHECK(a->nconn < 2 || type == W_MIX || a->sel == b->sel, "after a sleep: 0x%02x listens to input %d, not %d", i, b->sel, a->sel);
		CHECK(type != W_PIN || (a->pinctl == b->pinctl && a->unsol == b->unsol), "after a sleep: pin 0x%02x", i);
	}
	for (int i = 0; i < C->nouts; i++) CHECK(was[C->outs[i].pin].eapd == W[C->outs[i].pin].eapd, "after a sleep: the board's amplifier");
}

static int run(const char *name, int text)
{
	FILE *f = fopen(name, "r");
	int before = fails;
	file = strrchr(name, '/') ? strrchr(name, '/') + 1 : name;
	if (!f) { printf("FAIL %s: cannot open\n", name); fails++; return 0; }
	int bad = load(f);
	fclose(f);
	if (bad) { if (verbose) printf("%s: not a codec's text\n", file); return 0; }
	memset(&card, 0, sizeof card);
	C = calloc(1, sizeof *C);
	C->card = &card;
	C->ctl = NULL;
	verbs = 0;
	int read = hda_codec_read(C), dirs = read ? 0 : hda_codec_parse(C);
	if (verbose) printf("%s: %s %s, %d widgets, playback %d channels, %d capture\n", file, C->maker, C->chip, C->count,
	                    2 * C->pcm.ndac, C->pcm.nadc);
	int analog = 0;
	for (int i = 0; i < 256; i++) analog |= (is_out(i, DEV_LINE_OUT) || is_out(i, DEV_SPEAKER) || is_out(i, DEV_HP)) && has_dac(i, 0);
	CHECK(dirs || !analog, "it has outputs and the driver finds nothing to do");
	if (expect[0] >= 0) {
		CHECK(2 * C->pcm.ndac == expect[0] && C->pcm.nadc == expect[1], "%d channels and %d capture converters", 2 * C->pcm.ndac, C->pcm.nadc);
		CHECK(C->nouts == expect[2] && C->nins == expect[3], "%d outputs and %d inputs", C->nouts, C->nins);
	}
	if (dirs) {
		hda_codec_start(C);
		CHECK(hda_mixer_build(C) == 0, "its controls cannot be built");
		for (int i = 0; i < C->pcm.ndac; i++) hda_converter_set(C, C->pcm.dac[i], 5, 2 * i, 0x11);
		for (int i = 0; i < C->pcm.nalso; i++) hda_converter_set(C, C->pcm.also[i], 5, 0, 0x11);
		if (verbose) for (snd_elem_t *e = card.elems; e; e = e->next) printf("  %s%s\n", e->id.name, e->count > 1 ? " (several)" : "");
		test_start();
		test_outs();
		test_jack();
		test_ins();
		test_sleep();
		CHECK(card.ctl_lock.x == 0, "the control lock is still held");
	}
	if (text) {
		static char buf[1 << 18];
		kout_t o;
		kout_init(&o, buf, sizeof buf);
		hda_proc_show(&o, C);
		fputs(buf, stdout);
	}
	while (card.elems) { snd_elem_t *e = card.elems; card.elems = e->next; free(e); }
	free(C->w);
	free(C);
	return fails == before && dirs ? 1 : 0;
}

int main(int argc, char **argv)
{
	int text = 0, good = 0, n = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-v")) { verbose = 1; continue; }
		if (!strcmp(argv[i], "-p")) { text = 1; continue; }
		good += run(argv[i], text);
		n++;
	}
	printf("%d codecs, %d with sound as it should be, %d failures\n", n, good, fails);
	puts(fails ? "FAIL" : "OK");
	return fails != 0;
}
