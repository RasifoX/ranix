/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * /proc/asound/cardN/codec#M: everything a codec says of itself and how its
 * widgets stand now, in the layout alsa-info and the tools around it read. It is
 * what a report about a silent speaker needs.
 */
#include "hda.h"

static const char *name_in(const char *const *list, int n, unsigned i)
{
	return i < (unsigned)n && list[i] ? list[i] : "UNKNOWN";
}
#define NAME_IN(list, i) name_in(list, (int)(sizeof list / sizeof list[0]), i)

static const char *const types[16] = {
	"Audio Output", "Audio Input", "Audio Mixer", "Audio Selector", "Pin Complex", "Power Widget",
	"Volume Knob Widget", "Beep Generator Widget", [15] = "Vendor Defined Widget",
};
static const char *const plugs[4] = { "Jack", "N/A", "Fixed", "Both" };
static const char *const devices[16] = {
	"Line Out", "Speaker", "HP Out", "CD", "SPDIF Out", "Digital Out", "Modem Line", "Modem Hand", "Line In", "Aux",
	"Mic", "Telephony", "SPDIF In", "Digital In", "Reserved", "Other",
};
static const char *const connectors[16] = {
	"Unknown", "1/8", "1/4", "ATAPI", "RCA", "Optical", "Digital", "Analog", "DIN", "XLR", "RJ11", "Comb", [15] = "Other",
};
static const char *const colors[16] = {
	"Unknown", "Black", "Grey", "Blue", "Green", "Red", "Orange", "Yellow", "Purple", "Pink", [14] = "White", [15] = "Other",
};

static void pcm_caps(kout_t *o, uint32_t pcm, uint32_t fmt)
{
	static const uint32_t rates[] = { 8000, 11025, 16000, 22050, 32000, 44100, 48000, 88200, 96000, 176400, 192000, 384000 };
	static const uint8_t bits[] = { 8, 16, 20, 24, 32 };
	static const char *const formats[] = { "PCM", "FLOAT", "AC3" };
	kout_f(o, "    rates [0x%x]:", pcm & 0xFFFF);
	for (int i = 0; i < 12; i++) if (pcm >> i & 1) kout_f(o, " %u", rates[i]);
	kout_f(o, "\n    bits [0x%x]:", pcm >> 16 & 0xFF);
	for (int i = 0; i < 5; i++) if (pcm >> (16 + i) & 1) kout_f(o, " %u", bits[i]);
	kout_f(o, "\n    formats [0x%x]:", fmt & 0xF);
	for (int i = 0; i < 3; i++) if (fmt >> i & 1) kout_f(o, " %s", formats[i]);
	kout_s(o, "\n");
}

static void amp_caps(kout_t *o, uint32_t c)
{
	if (!c || c == HDA_NO_ANSWER) { kout_s(o, "N/A\n"); return; }
	kout_f(o, "ofs=0x%02x, nsteps=0x%02x, stepsize=0x%02x, mute=%u\n", AMP_OFFSET(c), AMP_STEPS(c), c >> 16 & 0x7F, AMP_CAN_MUTE(c));
}

static void amp_vals(kout_t *o, hda_codec_t *c, int nid, const hda_widget_t *w, int dir)
{
	int n = dir == HDA_OUT || w->type == W_PIN || !w->nconn ? 1 : w->nconn, sides = w->caps & WC_STEREO ? 2 : 1;
	for (int i = 0; i < n; i++) {
		kout_s(o, " [");
		for (int ch = 0; ch < sides; ch++)
			kout_f(o, "%s0x%02x", ch ? " " : "", hda_verb16(c, nid, V4_GET_AMP, (dir == HDA_OUT ? 0x8000u : 0) |
			       (ch ? 0 : 0x2000u) | (uint32_t)i) & 0xFF);
		kout_s(o, "]");
	}
	kout_s(o, "\n");
}

static void power(kout_t *o, hda_codec_t *c, int nid, uint32_t caps)
{
	static const struct { uint8_t bit; const char *name; } states[] = {
		{ 0, "D0" }, { 1, "D1" }, { 2, "D2" }, { 3, "D3" }, { 4, "D3cold" }, { 29, "S3D3cold" }, { 30, "CLKSTOP" }, { 31, "EPSS" },
	};
	if (caps != HDA_NO_ANSWER) {
		kout_s(o, "  Power states: ");
		for (size_t i = 0; i < sizeof states / sizeof states[0]; i++) if (caps >> states[i].bit & 1) kout_f(o, " %s", states[i].name);
		kout_s(o, "\n");
	}
	uint32_t p = hda_verb(c, nid, V_GET_POWER, 0);
	kout_f(o, "  Power: setting=D%u, actual=D%u%s%s%s\n", p & 0xF, p >> 4 & 0xF, p & 0x100 ? ", Error" : "",
	       p & 0x200 ? ", Clock-stop-OK" : "", p & 0x400 ? ", Setting-reset" : "");
}

static void gpio(kout_t *o, hda_codec_t *c)
{
	uint32_t g = c->gpio_caps == HDA_NO_ANSWER ? 0 : c->gpio_caps, v[6];
	kout_f(o, "GPIO: io=%u, o=%u, i=%u, unsolicited=%u, wake=%u\n", g & 0xFF, g >> 8 & 0xFF, g >> 16 & 0xFF, g >> 30 & 1, g >> 31);
	if (!(g & 0xFF)) return;
	for (uint32_t i = 0; i < 6; i++) v[i] = hda_verb(c, c->afg, V_GET_GPIO + i, 0);   /* data, enable, dir, wake, unsol, sticky */
	for (uint32_t i = 0; i < (g & 0xFF) && i < 8; i++)
		kout_f(o, "  IO[%u]: enable=%u, dir=%u, wake=%u, sticky=%u, data=%u, unsol=%u\n", i, v[1] >> i & 1, v[2] >> i & 1,
		       v[3] >> i & 1, v[5] >> i & 1, v[0] >> i & 1, v[4] >> i & 1);
}

/* The control elements that drive an amplifier of this widget, or its jack */
static void controls(kout_t *o, hda_codec_t *c, int nid)
{
	for (snd_elem_t *e = c->card->elems; e; e = e->next) {
		hda_amp_t a = { 0, 0, 0 };
		if (e->id.iface != SND_IFACE_MIXER && e->id.iface != SND_IFACE_CARD) continue;
		if (!hda_mixer_amp(c, e, nid, &a)) continue;
		kout_f(o, "  Control: name=\"%s\", index=%u, device=%u\n", e->id.name, e->id.index, e->id.device);
		if (a.nid) kout_f(o, "    ControlAmp: chs=3, dir=%s, idx=%u, ofs=0\n", a.dir == HDA_OUT ? "Out" : "In", a.idx);
	}
}

static void device(kout_t *o, hda_codec_t *c, int nid)
{
	const hda_pcm_t *p = &c->pcm;
	int mine = 0;
	for (int i = 0; i < p->ndac; i++) mine |= i == 0 && p->dac[i] == nid;
	for (int i = 0; i < p->nadc; i++) mine |= i == 0 && p->adc[i] == nid;
	if (mine) kout_f(o, "  Device: name=\"%s Analog\", type=\"Audio\", device=%d\n", c->chip, c->device);
}

static void pin_place(kout_t *o, uint32_t cfg)
{
	static const char *const gross[4] = { "Ext", "Int", "Sep", "Oth" };
	static const char *const fine[7] = { "N/A", "Rear", "Front", "Left", "Right", "Top", "Bottom" };
	static const struct { uint8_t loc; const char *name; } own[] = {
		{ 0x07, "Rear Panel" }, { 0x08, "Drive Bar" }, { 0x17, "Riser" }, { 0x18, "HDMI" }, { 0x19, "ATAPI" },
		{ 0x37, "Mobile-In" }, { 0x38, "Mobile-Out" },
	};
	uint32_t loc = CFG_LOC(cfg);
	for (size_t i = 0; i < sizeof own / sizeof own[0]; i++)
		if (own[i].loc == loc) { kout_f(o, "%s %s", gross[loc >> 4 & 3], own[i].name); return; }
	kout_f(o, "%s %s", gross[loc >> 4 & 3], NAME_IN(fine, loc & 0xF));
}

static void pin(kout_t *o, hda_codec_t *c, int nid, const hda_widget_t *w)
{
	static const struct { uint32_t bit; const char *name; } caps[] = {
		{ PC_IN, "IN" }, { PC_OUT, "OUT" }, { PC_HP, "HP" }, { PC_EAPD, "EAPD" }, { PC_DETECT, "Detect" },
		{ PC_BALANCED, "Balanced" }, { PC_HDMI, "HDMI" }, { PC_DP, "DP" }, { PC_TRIGGER, "Trigger" }, { PC_IMPEDANCE, "ImpSense" },
	};
	static const struct { uint32_t bit; const char *name; } volts[] = {
		{ 0x0100, "HIZ" }, { 0x0200, "50" }, { 0x0400, "GRD" }, { 0x1000, "80" }, { 0x2000, "100" },
	};
	static const char *const vref[8] = { "HIZ", "50", "GRD", "?", "80", "100", "?", "?" };
	kout_f(o, "  Pincap 0x%08x:", w->pin_caps);
	for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++) if (w->pin_caps & caps[i].bit) kout_f(o, " %s", caps[i].name);
	kout_s(o, "\n");
	if (w->pin_caps & PC_VREF) {
		kout_s(o, "    Vref caps:");
		for (size_t i = 0; i < sizeof volts / sizeof volts[0]; i++) if (w->pin_caps & volts[i].bit) kout_f(o, " %s", volts[i].name);
		kout_s(o, "\n");
	}
	if (w->pin_caps & PC_EAPD) {
		uint32_t e = hda_verb(c, nid, V_GET_EAPD, 0);
		kout_f(o, "  EAPD 0x%x:%s%s%s\n", e, e & 1 ? " BALANCED" : "", e & 2 ? " EAPD" : "", e & 4 ? " R/L SWAP" : "");
	}
	kout_f(o, "  Pin Default 0x%08x: [%s] %s at ", w->cfg, plugs[CFG_PORT(w->cfg)], devices[CFG_DEV(w->cfg)]);
	pin_place(o, w->cfg);
	kout_f(o, "\n    Conn = %s, Color = %s\n    DefAssociation = 0x%x, Sequence = 0x%x\n", NAME_IN(connectors, CFG_CONN(w->cfg)),
	       NAME_IN(colors, CFG_COLOR(w->cfg)), CFG_ASSOC(w->cfg), CFG_SEQ(w->cfg));
	if (CFG_MISC(w->cfg) & CFG_NO_DETECT) kout_s(o, "    Misc = NO_PRESENCE\n");
	uint32_t ctl = hda_verb(c, nid, V_GET_PIN_CTL, 0);
	kout_f(o, "  Pin-ctls: 0x%02x:%s%s%s", ctl, ctl & PIN_IN ? " IN" : "", ctl & PIN_OUT ? " OUT" : "", ctl & PIN_HP ? " HP" : "");
	if (ctl & PIN_IN && w->pin_caps & PC_VREF) kout_f(o, " VREF_%s", vref[ctl & 7]);
	kout_s(o, "\n");
}

static void converter(kout_t *o, hda_codec_t *c, int nid, const hda_widget_t *w)
{
	uint32_t s = hda_verb(c, nid, V_GET_STREAM, 0);
	kout_f(o, "  Converter: stream=%u, channel=%u\n", s >> 4 & 0xF, s & 0xF);
	if (w->type == W_IN) kout_f(o, "  SDI-Select: %u\n", hda_verb(c, nid, V_GET_SDI, 0) & 0xF);
	if (w->caps & WC_DIGITAL) {
		static const char *const bits[] = { "Enabled", "Validity", "ValidityCfg", "Preemphasis", "Non-Copyright", "Non-Audio", "Pro", "GenLevel" };
		uint32_t d = hda_verb(c, nid, V_GET_DIGITAL, 0);
		kout_s(o, "  Digital:");
		for (int i = 0; i < 8; i++) if (d >> i & 1) kout_f(o, " %s", bits[i]);
		kout_f(o, "\n  Digital category: 0x%x\n  IEC Coding Type: 0x%x\n", d >> 8 & 0x7F, d >> 16 & 0xF);
	}
	if (w->caps & WC_OWN_FMT) {
		kout_s(o, "  PCM:\n");
		pcm_caps(o, hda_param(c, nid, P_PCM), hda_param(c, nid, P_FORMATS));
	}
}

static void widget(kout_t *o, hda_codec_t *c, int nid)
{
	hda_widget_t *w = hda_widget(c, nid);
	kout_f(o, "Node 0x%02x [%s] wcaps 0x%x: %s%s%s%s%s%s\n", nid, NAME_IN(types, w->type), w->caps,
	       w->caps & WC_STEREO ? "Stereo" : "Mono", w->caps & WC_DIGITAL ? " Digital" : "", w->caps & WC_AMP_IN ? " Amp-In" : "",
	       w->caps & WC_AMP_OUT ? " Amp-Out" : "", w->caps & WC_STRIPE ? " Stripe" : "", w->caps & WC_SWAP ? " R/L" : "");
	controls(o, c, nid);
	if (w->type == W_OUT || w->type == W_IN) device(o, c, nid);
	for (int d = HDA_IN; d <= HDA_OUT; d++) {
		if (!(w->caps & (d == HDA_IN ? WC_AMP_IN : WC_AMP_OUT))) continue;
		kout_f(o, "  Amp-%s caps: ", d == HDA_IN ? "In" : "Out");
		amp_caps(o, w->amp[d]);
		kout_f(o, "  Amp-%s vals: ", d == HDA_IN ? "In" : "Out");
		amp_vals(o, c, nid, w, d);
	}
	if (w->type == W_PIN) pin(o, c, nid, w);
	if (w->type == W_OUT || w->type == W_IN) converter(o, c, nid, w);
	if (w->type == W_KNOB) {
		uint32_t k = hda_param(c, nid, P_KNOB), v = hda_verb(c, nid, V_GET_KNOB, 0);
		kout_f(o, "  Volume-Knob: delta=%u, steps=%u, direct=%u, val=%u\n", k >> 7 & 1, k & 0x7F, v >> 7 & 1, v & 0x7F);
	}
	if (w->caps & WC_UNSOL) {
		uint32_t u = hda_verb(c, nid, V_GET_UNSOL, 0);
		kout_f(o, "  Unsolicited: tag=%02x, enabled=%u\n", u & 0x3F, u >> 7 & 1);
	}
	if (w->caps & WC_POWER) power(o, c, nid, hda_param(c, nid, P_POWER));
	if (w->caps >> 16 & 0xF) kout_f(o, "  Delay: %u samples\n", w->caps >> 16 & 0xF);
	if (w->caps & WC_CONN) {
		kout_f(o, "  Connection: %d\n    ", w->nconn);
		for (int i = 0; i < w->nconn; i++) kout_f(o, " 0x%02x%s", w->conn[i], w->nconn > 1 && w->type != W_MIX && i == w->sel ? "*" : "");
		kout_s(o, "\n");
	}
	if (w->caps & WC_PROC) {
		uint32_t p = hda_param(c, nid, P_PROC);
		kout_f(o, "  Processing caps: benign=%u, ncoeff=%u\n", p & 1, p >> 8 & 0xFF);
	}
}

void hda_proc_show(kout_t *o, void *codec)
{
	hda_codec_t *c = codec;
	kout_f(o, "Codec: %s %s\nAddress: %d\nAFG Function Id: 0x1 (unsol %u)\nVendor Id: 0x%08x\nSubsystem Id: 0x%08x\n"
	       "Revision Id: 0x%x\nNo Modem Function Group found\nDefault PCM:\n", c->maker, c->chip, c->addr,
	       hda_param(c, c->afg, P_FN_TYPE) >> 8 & 1, c->vendor, c->subsys, c->revision);
	pcm_caps(o, c->pcm_caps, c->fmt_caps);
	kout_s(o, "Default Amp-In caps: ");
	amp_caps(o, c->amp_caps[HDA_IN]);
	kout_s(o, "Default Amp-Out caps: ");
	amp_caps(o, c->amp_caps[HDA_OUT]);
	kout_f(o, "State of AFG node 0x%02x:\n", c->afg);
	power(o, c, c->afg, c->power_caps);
	gpio(o, c);
	for (int i = 0; i < c->count; i++) widget(o, c, c->first + i);
}
