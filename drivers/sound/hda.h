/*
 * SPDX-FileCopyrightText: 2026 RasifoX
 * SPDX-License-Identifier: EUPL-1.2
 */
/*
 * Intel High Definition Audio, from the Intel HD Audio specification 1.0a.
 *
 *   hda_ctl.c    the controller: reset, the command rings, stream descriptors,
 *                interrupts, and the PCM side of the sound core
 *   hda_codec.c  a codec: its widgets, and which converter plays on which pin
 *   hda_mixer.c  its controls: volumes, switches, inputs, jacks
 *   hda_proc.c   /proc/asound/cardN/codec#M, the text alsa-info collects
 *
 * Only hda_ctl.c touches the controller's registers, so the other three run
 * against a codec modelled in a test (tests/hda_codec_host).
 */
#ifndef DRIVERS_SOUND_HDA_H
#define DRIVERS_SOUND_HDA_H

#include <kernel/work.h>
#include "snd.h"

#define HDA_CODECS    15
#define HDA_STREAMS   30         /* as many as INTCTL has bits for */
#define HDA_CONNS     32         /* inputs of a widget looked at */
#define HDA_PAIRS     8          /* converters of one stream: 16 channels */
#define HDA_OUTS      12
#define HDA_INS       12
#define HDA_NO_ANSWER 0xFFFFFFFFu
#define HDA_DEAF      3          /* so many answers missed in a row: the codec is dead */

/* verbs with 8 bits of payload; the ones with 16 are V4_* */
#define V_GET_PARAM     0xF00
#define V_GET_CONN_SEL  0xF01
#define V_GET_CONN      0xF02
#define V_GET_SDI       0xF04
#define V_GET_POWER     0xF05
#define V_GET_STREAM    0xF06
#define V_GET_PIN_CTL   0xF07
#define V_GET_UNSOL     0xF08
#define V_GET_SENSE     0xF09
#define V_GET_EAPD      0xF0C
#define V_GET_DIGITAL   0xF0D
#define V_GET_KNOB      0xF0F
#define V_GET_GPIO      0xF15      /* data, enable, direction, wake, unsolicited, sticky: 0xF15..0xF1A */
#define V_GET_CONFIG    0xF1C
#define V_GET_SUBSYS    0xF20
#define V_SET_CONN_SEL  0x701
#define V_SET_POWER     0x705
#define V_SET_STREAM    0x706
#define V_SET_PIN_CTL   0x707
#define V_SET_UNSOL     0x708
#define V_EXEC_SENSE    0x709
#define V_SET_EAPD      0x70C
#define V_SET_DIGITAL   0x70D
#define V4_SET_FORMAT   0x2
#define V4_SET_AMP      0x3
#define V4_GET_FORMAT   0xA
#define V4_GET_AMP      0xB

/* parameters */
#define P_VENDOR    0x00
#define P_REVISION  0x02
#define P_NODES     0x04
#define P_FN_TYPE   0x05
#define P_AFG_CAPS  0x08
#define P_WCAPS     0x09
#define P_PCM       0x0A
#define P_FORMATS   0x0B
#define P_PIN_CAPS  0x0C
#define P_AMP_IN    0x0D
#define P_CONN_LEN  0x0E
#define P_POWER     0x0F
#define P_PROC      0x10
#define P_GPIO      0x11
#define P_AMP_OUT   0x12
#define P_KNOB      0x13

/* widget capabilities */
#define WC_STEREO    0x0001
#define WC_AMP_IN    0x0002
#define WC_AMP_OUT   0x0004
#define WC_OWN_AMP   0x0008
#define WC_OWN_FMT   0x0010
#define WC_STRIPE    0x0020
#define WC_PROC      0x0040
#define WC_UNSOL     0x0080
#define WC_CONN      0x0100
#define WC_DIGITAL   0x0200
#define WC_POWER     0x0400
#define WC_SWAP      0x0800
enum { W_OUT, W_IN, W_MIX, W_SEL, W_PIN, W_PWR, W_KNOB, W_BEEP, W_VENDOR = 15 };

/* amplifier capabilities */
#define AMP_OFFSET(c)  ((c) & 0x7F)                  /* the 0 dB step */
#define AMP_STEPS(c)   (((c) >> 8) & 0x7F)
#define AMP_CDB(c)     ((int)(((c) >> 16 & 0x7F) + 1) * 25)   /* one step in 1/100 dB */
#define AMP_CAN_MUTE(c) ((c) >> 31)
#define AMP_MUTED      0x80

/* pin capabilities and control */
#define PC_IMPEDANCE 0x01
#define PC_TRIGGER   0x02
#define PC_DETECT    0x04
#define PC_HP        0x08
#define PC_OUT       0x10
#define PC_IN        0x20
#define PC_BALANCED  0x40
#define PC_HDMI      0x80
#define PC_VREF      0xFF00
#define PC_VREF_50   0x0200
#define PC_VREF_80   0x1000
#define PC_EAPD      0x10000
#define PC_DP        0x1000000
#define PIN_IN       0x20
#define PIN_OUT      0x40
#define PIN_HP       0x80
#define PIN_VREF_50  1
#define PIN_VREF_80  4

/* the board's description of a pin (configuration default) */
#define CFG_PORT(c)  ((c) >> 30)                     /* 0 jack, 1 nothing there, 2 fixed, 3 both */
#define CFG_LOC(c)   (((c) >> 24) & 0x3F)
#define CFG_DEV(c)   (((c) >> 20) & 0xF)
#define CFG_CONN(c)  (((c) >> 16) & 0xF)
#define CFG_COLOR(c) (((c) >> 12) & 0xF)
#define CFG_MISC(c)  (((c) >> 8) & 0xF)
#define CFG_ASSOC(c) (((c) >> 4) & 0xF)
#define CFG_SEQ(c)   ((c) & 0xF)
#define CFG_NO_DETECT 0x1                            /* in MISC */
enum { DEV_LINE_OUT, DEV_SPEAKER, DEV_HP, DEV_CD, DEV_SPDIF_OUT, DEV_DIGITAL_OUT, DEV_MODEM_LINE,
       DEV_MODEM_HAND, DEV_LINE_IN, DEV_AUX, DEV_MIC, DEV_PHONE, DEV_SPDIF_IN, DEV_DIGITAL_IN, DEV_OTHER = 15 };

enum { HDA_IN, HDA_OUT };                            /* which amplifier of a widget */

struct hda_ctl;
struct hda_codec;

typedef struct {
	uint8_t  type, nconn, sel;           /* sel: the input a selector, a pin or a converter listens to */
	uint8_t  pin_ctl;
	uint8_t  out[2], in[HDA_CONNS][2];   /* the amplifiers as they were set: the gain, and AMP_MUTED */
	uint8_t  conn[HDA_CONNS];
	uint32_t caps, amp[2], pin_caps, cfg;   /* amp: by HDA_IN, HDA_OUT */
} hda_widget_t;

/* From a pin to a converter: nid[0] is the pin (or, for recording, the converter),
 * and nid[i] hears nid[i + 1] on its input from[i]. */
#define HDA_PATH 8
typedef struct { uint8_t n, nid[HDA_PATH], from[HDA_PATH]; } hda_path_t;

/* One amplifier: of a widget, its output or one of its inputs. nid 0: none */
typedef struct { uint8_t nid, dir, idx; } hda_amp_t;

/* Something to listen to: the board's connected outputs, the main ones first */
typedef struct {
	uint8_t    pin, kind, pair;          /* DEV_LINE_OUT, DEV_SPEAKER or DEV_HP; which channel pair */
	uint8_t    shared;                   /* its converter is another output's too */
	hda_path_t path;
	hda_amp_t  vol, mute;
	char       label[20];                /* "Speaker", "Front" */
} hda_out_t;

typedef struct {
	uint8_t    pin, kind;                /* DEV_MIC, DEV_LINE_IN, DEV_AUX, DEV_CD */
	uint8_t    inside;                   /* a built-in microphone */
	hda_path_t path[HDA_PAIRS];          /* from each capture converter; n 0: it does not hear it */
	char       label[20];
} hda_in_t;

/* A volume or switch as programs see it. One of an output drives an amplifier,
 * and most have a master above them; the master itself has none (nid 0). */
typedef struct {
	struct hda_codec *codec;
	hda_amp_t amp;
	uint8_t   val[2];
	uint8_t   under_master, has_switch, has_volume, on[2];
	uint32_t  caps, tlv[4];              /* its steps as an amplifier has them, and in decibels */
	char      label[20];                 /* "Speaker"; without one: "Master" */
} hda_level_t;
#define HDA_LEVELS 16

typedef struct {
	uint8_t pin, kind, there, phantom;   /* phantom: something soldered, or a jack that cannot tell */
	snd_elem_t *elem;
	char    name[SND_ELEM_NAME];
} hda_jack_t;

/* A PCM device of a codec */
typedef struct hda_pcm {
	struct hda_codec *codec;
	uint8_t    dac[HDA_PAIRS], ndac;     /* a channel pair each */
	uint8_t    also[HDA_OUTS], nalso;    /* converters that play the front pair as well */
	uint8_t    adc[HDA_PAIRS], nadc;     /* one per capture substream */
	snd_conf_t conf[2];
	uint32_t   rates[2][16];
	uint32_t   msbits[2];
} hda_pcm_t;

typedef struct hda_codec {
	struct hda_ctl *ctl;
	snd_card_t *card;
	int       addr, afg, first, count;   /* the function group and its widgets first..first+count-1 */
	int       deaf;                      /* answers missed in a row; from HDA_DEAF on nothing is sent any more */
	uint32_t  vendor, subsys, revision;
	uint32_t  pcm_caps, fmt_caps, amp_caps[2], power_caps, gpio_caps;
	char      maker[24], chip[24];
	hda_widget_t *w;                     /* by nid - first */

	hda_out_t outs[HDA_OUTS];
	int       nouts, nmain;              /* the first nmain are of the main kind */
	hda_in_t  ins[HDA_INS];
	int       nins, source[HDA_PAIRS];   /* what each capture converter listens to */
	hda_pcm_t pcm;
	int       device;                    /* the PCM device's number */

	hda_level_t vols[HDA_LEVELS], switches[HDA_LEVELS], master;   /* outputs: volumes, mutes */
	int       nvols, nswitches;
	hda_level_t rec[HDA_PAIRS], boost[HDA_INS];                    /* inputs: each converter's, each pin's */
	hda_jack_t jacks[HDA_OUTS + HDA_INS];
	int       njacks, automute, quiet;   /* quiet: the speakers are off, something is plugged in */
	int       auto_mic, mic_in, mic_out; /* the built-in and the plugged microphone (inputs) */
	const char *source_names[HDA_INS];
	uint8_t   taken[32];                 /* while looking for ways: widgets another converter's lead through */
	work_t    jack_work;
	int       jack_poll;                 /* no codec word when one changes: look now and then */
} hda_codec_t;

/* ---- hda_ctl.c ---- */

/* One verb and its answer; HDA_NO_ANSWER when the codec is silent. Task context. */
uint32_t hda_cmd(hda_codec_t *c, int nid, uint32_t verb20);
static inline uint32_t hda_verb(hda_codec_t *c, int nid, uint32_t verb, uint32_t payload)
{ return hda_cmd(c, nid, verb << 8 | (payload & 0xFF)); }
static inline uint32_t hda_verb16(hda_codec_t *c, int nid, uint32_t verb, uint32_t payload)
{ return hda_cmd(c, nid, verb << 16 | (payload & 0xFFFF)); }
static inline uint32_t hda_param(hda_codec_t *c, int nid, uint32_t p) { return hda_verb(c, nid, V_GET_PARAM, p); }
extern const snd_pcm_ops_t hda_pcm_ops;
/* the codec's jacks may have changed; from any context */
void hda_jack_event(hda_codec_t *c);

/* ---- hda_codec.c ---- */

hda_widget_t *hda_widget(hda_codec_t *c, int nid);       /* NULL: no such */
int  hda_codec_read(hda_codec_t *c);                     /* 0, or -1: no audio function in it */
int  hda_codec_parse(hda_codec_t *c);                    /* how many PCM directions it can do */
void hda_codec_start(hda_codec_t *c);                    /* amplifiers, pins and selectors to work */
void hda_codec_again(hda_codec_t *c);                    /* as they are, to a codec that lost its power */
void hda_path_open(hda_codec_t *c, const hda_path_t *p); /* selects and unmutes the way */
void hda_input_close(hda_codec_t *c, int nid, int k, int depth);   /* a mixer's input, or what feeds it depth steps up */
void hda_amp_write(hda_codec_t *c, hda_amp_t a, int ch, int mask, int val);   /* bits of mask: gain, AMP_MUTED */
int  hda_amp_read(hda_codec_t *c, hda_amp_t a, int ch);  /* as it was last written */
uint32_t hda_amp_caps(hda_codec_t *c, hda_amp_t a);
void hda_pin_write(hda_codec_t *c, int nid, int ctl);
void hda_converter_set(hda_codec_t *c, int nid, int tag, int channel, uint32_t format);
uint32_t hda_format_word(uint32_t rate, uint32_t channels, int bits, int digital);

/* ---- hda_mixer.c ---- */

void hda_mixer_plan(hda_codec_t *c);                     /* which amplifiers its controls drive */
void hda_mixer_apply(hda_codec_t *c);                    /* their values to the codec */
int  hda_mixer_build(hda_codec_t *c);                    /* the control elements; 0 or -errno */
void hda_jacks_listen(hda_codec_t *c);                   /* the codec says when one changes */
void hda_jacks_check(hda_codec_t *c);                    /* what is plugged in now, and what follows from it */
/* 1 when e is about the widget nid: a holds the amplifier it drives there, or nid 0 (a jack) */
int  hda_mixer_amp(hda_codec_t *c, const snd_elem_t *e, int nid, hda_amp_t *a);

/* ---- hda_proc.c ---- */

void hda_proc_show(kout_t *o, void *codec);

#endif
